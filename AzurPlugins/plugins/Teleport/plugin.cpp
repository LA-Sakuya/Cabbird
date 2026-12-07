// Azur Teleport: Kibo's teleport features as a Cabbird plugin.
//   * coordinate teleport with optional NavMesh ground snapping (Kibo movement.cpp)
//   * saved teleport points (Kibo teleport_points), stored through cabbird.config
//   * ground teleport that holds above the target until terrain streams in (Kibo world_map.cpp)
//   * big-map cursor teleport on a hotkey (Kibo world_map.cpp MapAction, default key T)
// Kibo's PlayerToOutStuck hook has no JP profile; Cabbird's player-motion HOLD_POSITION
// replaces it while a ground transfer is pending.
//   * teleport patrol for the radar: visits coverage centres of the map's enemy groups so the
//     server streams their special kibo data (the JP server ignores spoofed position reports)
#include "patrol_geometry.hpp"

#include "azur/kibo_points.hpp"
#include "azur/lua_modules.hpp"
#include "azur/teleport.hpp"
#include "cabbird/plugin_support/spatial.hpp"
#include "cabbird/sdk/profile.hpp"
#include "cabbird/sdk/services/game_lifecycle.h"
#include "cabbird/sdk/services/il2cpp.h"
#include "cabbird/sdk/services/player_motion.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <charconv>
#include <chrono>
#include <system_error>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#include <vector>

namespace {
using namespace cabbird::sdk;
using namespace cabbird::plugins;
using Clock = std::chrono::steady_clock;

constexpr std::string_view kContract = "azur.teleport.v1";
constexpr std::size_t kMaximumPoints = 200;
constexpr std::size_t kNameCapacity = 64;
constexpr double kCoordinateLimit = 1000000.0;

// ---------------------------------------------------------------------------------------------
// Settings

struct Point {
    std::string name;
    double x{}, y{}, z{};
    std::int32_t scene{};
    bool operator==(const Point&) const = default;
};
NLOHMANN_DEFINE_TYPE_NON_INTRUSIVE(Point, name, x, y, z, scene)

// One coordinate of the user's teleport loop.
struct LoopPoint {
    double x{}, y{}, z{};
    bool operator==(const LoopPoint&) const = default;
};
NLOHMANN_DEFINE_TYPE_NON_INTRUSIVE(LoopPoint, x, y, z)

// Kibo lua_catalog.json exploration.* defaults; the Lua side clamps the step delay to 0.35..2.5 s.
constexpr float kMinimumStepDelay = 0.8f, kMaximumStepDelay = 2.5f;

struct Settings {
    double x{}, y{}, z{};
    int snap{1};
    int mapEnabled{1};
    int mapClose{1};
    std::uint32_t mapKey{'T'};
    std::uint32_t taskKey{0};  // Teleport to the traced task; unbound until the user picks a key.
    std::vector<Point> points;
    int expWaypoints{1}, expOculus{1}, expChests{1}, expPuzzles{1}, expBooks{1}, expClaim{1};
    float expDelay{2.0f};
    int radarCategory{2};  // Kibo radar.category: 1 eggs, 2 special kibo, 3 both
    int radarAutoTp{0};
    int collectGroup{0};      // Kibo movement.collectGroup: 0 all, 1..7 a single group
    int collectAvailable{1};  // Kibo movement.collectAvailable: active, unfinished targets only
    std::string collectKeyword;
    int routeMode{0};          // 0 by family, 1 by element, 2 every point on the map
    int routeFamily{-1};       // codex number; -1 none chosen
    int routeElement{1};       // element_type id 0..9
    int routeKinds{0xF};       // azur::KiboKind bits
    float routeInterval{5.0f}; // seconds between automatic steps
    float collectInterval{5.0f};
    std::vector<LoopPoint> loopPoints;
    float loopInterval{5.0f};
    int loopRepeat{1};
    float patrolDwell{2.0f};  // seconds hovering at each patrol stop
    int routeLine{0};          // by family: the whole evolution line, without leader forms and bosses
    int routeRepeat{0};        // automatic traversal starts the route again every routeRepeatMinutes
    float routeRepeatMinutes{10.0f};
    bool operator==(const Settings&) const = default;
};
// Missing keys keep their defaults, so settings saved before a field existed still load.
NLOHMANN_DEFINE_TYPE_NON_INTRUSIVE_WITH_DEFAULT(Settings, x, y, z, snap, mapEnabled, mapClose, mapKey, taskKey, points,
                                                expWaypoints, expOculus, expChests, expPuzzles, expBooks, expClaim,
                                                expDelay, radarCategory, radarAutoTp, collectGroup, collectAvailable,
                                                collectKeyword, routeMode, routeFamily, routeElement, routeKinds,
                                                routeInterval, collectInterval, loopPoints, loopInterval, loopRepeat,
                                                patrolDwell, routeLine, routeRepeat, routeRepeatMinutes)

constexpr float kMinimumRouteInterval = 1.5f, kMaximumRouteInterval = 30.0f;
constexpr float kMinimumLoopInterval = 1.0f, kMaximumLoopInterval = 300.0f;
constexpr float kMinimumPatrolDwell = 0.5f, kMaximumPatrolDwell = 10.0f;
constexpr float kMinimumRepeatMinutes = 1.0f, kMaximumRepeatMinutes = 1440.0f;

Json Schema() {
    const auto coordinate = NumberSchema(-kCoordinateLimit, kCoordinateLimit);
    const Json point = ObjectSchema({{"name", {{"type", "string"}, {"minLength", 1}, {"maxLength", kNameCapacity - 1}}},
                                     {"x", coordinate}, {"y", coordinate}, {"z", coordinate},
                                     {"scene", {{"type", "integer"}, {"minimum", 0}, {"maximum", 2147483647}}}});
    return ObjectSchema({{"x", coordinate}, {"y", coordinate}, {"z", coordinate},
                         {"snap", ToggleSchema()}, {"mapEnabled", ToggleSchema()}, {"mapClose", ToggleSchema()},
                         {"mapKey", {{"type", "integer"}, {"minimum", 0}, {"maximum", 255}}},
                         {"taskKey", {{"type", "integer"}, {"minimum", 0}, {"maximum", 255}}},
                         {"points", {{"type", "array"}, {"maxItems", kMaximumPoints}, {"items", point}}},
                         {"expWaypoints", ToggleSchema()}, {"expOculus", ToggleSchema()}, {"expChests", ToggleSchema()},
                         {"expPuzzles", ToggleSchema()}, {"expBooks", ToggleSchema()}, {"expClaim", ToggleSchema()},
                         {"expDelay", NumberSchema(kMinimumStepDelay, kMaximumStepDelay)},
                         {"radarCategory", {{"type", "integer"}, {"minimum", 1}, {"maximum", 3}}},
                         {"radarAutoTp", ToggleSchema()},
                         {"collectGroup", {{"type", "integer"}, {"minimum", 0}, {"maximum", 7}}},
                         {"collectAvailable", ToggleSchema()},
                         {"collectKeyword", {{"type", "string"}, {"maxLength", kNameCapacity - 1}}},
                         {"routeMode", {{"type", "integer"}, {"minimum", 0}, {"maximum", 2}}},
                         {"routeFamily", {{"type", "integer"}, {"minimum", -1}, {"maximum", 100000}}},
                         {"routeElement", {{"type", "integer"}, {"minimum", 0}, {"maximum", 9}}},
                         {"routeKinds", {{"type", "integer"}, {"minimum", 1}, {"maximum", 15}}},
                         {"routeInterval", NumberSchema(1.5, 30.0)},
                         {"collectInterval", NumberSchema(1.5, 30.0)},
                         {"loopPoints", {{"type", "array"}, {"maxItems", kMaximumPoints},
                                         {"items", ObjectSchema({{"x", coordinate}, {"y", coordinate}, {"z", coordinate}})}}},
                         {"loopInterval", NumberSchema(kMinimumLoopInterval, kMaximumLoopInterval)},
                         {"loopRepeat", ToggleSchema()},
                         {"patrolDwell", NumberSchema(kMinimumPatrolDwell, kMaximumPatrolDwell)},
                         {"routeLine", ToggleSchema()}, {"routeRepeat", ToggleSchema()},
                         {"routeRepeatMinutes", NumberSchema(kMinimumRepeatMinutes, kMaximumRepeatMinutes)}});
}

bool Valid(const Settings& s) {
    if (!Range(s.x, -kCoordinateLimit, kCoordinateLimit) || !Range(s.y, -kCoordinateLimit, kCoordinateLimit) ||
        !Range(s.z, -kCoordinateLimit, kCoordinateLimit) || !Toggle(s.snap) || !Toggle(s.mapEnabled) ||
        !Toggle(s.mapClose) || s.mapKey > 255 || s.taskKey > 255 || s.points.size() > kMaximumPoints || !Toggle(s.expWaypoints) ||
        !Toggle(s.expOculus) || !Toggle(s.expChests) || !Toggle(s.expPuzzles) || !Toggle(s.expBooks) ||
        !Toggle(s.expClaim) || !Range(s.expDelay, kMinimumStepDelay, kMaximumStepDelay) || s.radarCategory < 1 ||
        s.radarCategory > 3 || !Toggle(s.radarAutoTp) || s.collectGroup < 0 || s.collectGroup > 7 ||
        !Toggle(s.collectAvailable) || s.collectKeyword.size() >= kNameCapacity || s.routeMode < 0 ||
        s.routeMode > 2 || s.routeFamily < -1 || s.routeFamily > 100000 || s.routeElement < 0 || s.routeElement > 9 ||
        s.routeKinds < 1 || s.routeKinds > 15 || !Range(s.routeInterval, 1.5, 30.0) ||
        !Range(s.collectInterval, 1.5, 30.0) || s.loopPoints.size() > kMaximumPoints ||
        !Range(s.loopInterval, kMinimumLoopInterval, kMaximumLoopInterval) || !Toggle(s.loopRepeat) ||
        !Range(s.patrolDwell, kMinimumPatrolDwell, kMaximumPatrolDwell) || !Toggle(s.routeLine) ||
        !Toggle(s.routeRepeat) || !Range(s.routeRepeatMinutes, kMinimumRepeatMinutes, kMaximumRepeatMinutes))
        return false;
    for (const auto& p : s.loopPoints)
        if (!Range(p.x, -kCoordinateLimit, kCoordinateLimit) || !Range(p.y, -kCoordinateLimit, kCoordinateLimit) ||
            !Range(p.z, -kCoordinateLimit, kCoordinateLimit))
            return false;
    for (const auto& p : s.points)
        if (p.name.empty() || p.name.size() >= kNameCapacity || p.scene < 0 ||
            !Range(p.x, -kCoordinateLimit, kCoordinateLimit) || !Range(p.y, -kCoordinateLimit, kCoordinateLimit) ||
            !Range(p.z, -kCoordinateLimit, kCoordinateLimit))
            return false;
    return true;
}

// ---------------------------------------------------------------------------------------------
// Render -> Game commands and Game -> Render status

// GroundAt: Kibo GroundTeleport(x, y, z, has_height = true, 200), used for radar results.
enum class Kind {
    Teleport, Ground, GroundAt, Point, Map, Cancel, ExploreStart, ExploreStop, RadarScan, CollectNext, CollectReset,
    CollectProbe, TaskFind, TaskTeleport, RouteSet, RouteNext, RoutePrevious, RouteAuto, RouteStop, CollectAuto,
    CollectStop, LoopStart, LoopStop, PatrolStart, PatrolStop, PatrolDwell, AreaRefresh
};

// One stop of a planned kibo route (planned on Render from the embedded catalog).
struct RouteStop {
    azur::Vec3 position{};
    std::string label;
    std::int32_t species{};  // kibo pet id; 0 counts any live monster
};

// Group 7 object types as reported by __azur_collect.probe().
struct PointStatus {
    std::string type;
    bool defined{};
    int count{};
};
struct Command {
    Kind kind{};
    azur::Vec3 target{};
    bool snap{};
    std::int32_t scene{};
    std::string lua;  // ExploreStart / RadarScan: the Kibo Lua call
    std::vector<RouteStop> stops;  // RouteSet, LoopStart
    float interval{};              // RouteAuto, CollectAuto, LoopStart; PatrolStart/PatrolDwell: dwell per stop
    bool repeat{};                 // LoopStart; RouteAuto: start the route again every `period`
    float period{};                // RouteAuto: seconds between the starts of two rounds
};

// One row of Kibo __kibo_util.radarDump(): "<kind>|<x>|<y>|<z>|<dist>|<oid>|<label>".
struct RadarItem {
    int kind{};  // 1 egg, 2 special kibo
    azur::Vec3 position{};
    float distance{};
    std::string label;
};

// Parsed Kibo exploration status: "<state>|<phase>|<done>|<skipped>|<total>|<detail>".
struct Exploration {
    bool running{};
    int phase{}, done{}, skipped{}, total{};
    std::string state, detail;
};

struct Shared {
    bool has_position{};
    azur::Vec3 position{};
    std::int32_t world{};
    bool ground_active{};
    bool ok{true};
    std::string message;
    Exploration exploration;
    // Outcome of the last finished exploration, kept in its tab until the next start.
    bool exploration_ok{true};
    std::string exploration_result;
    bool radar_pending{};
    std::string radar_message;
    std::vector<RadarItem> radar_items;
    bool collect_ok{true};
    std::string collect_message;
    std::int32_t points_world{};  // map the group 7 status belongs to; 0 = not probed
    std::vector<PointStatus> points;
    bool task_ok{true};
    std::string task_message;
    int route_total{};
    int route_position{-1};  // index of the stop last teleported to; -1 before the first
    bool route_auto{};
    int route_round{};         // automatic round in progress (1 based); 0 when not repeating
    int route_next_in{-1};     // seconds until the next round while waiting; -1 otherwise
    std::string route_label;
    std::string route_message;
    bool collect_auto{};
    bool loop_running{};
    int loop_position{-1};
    int loop_total{};
    std::string loop_message;
    // Teleport patrol.
    bool patrol_running{};
    int patrol_done{}, patrol_total{}, patrol_found{};
    bool patrol_ok{true};
    std::string patrol_message;
    std::uint64_t version{};
};

// Cabbird player-motion hold, keyed by the current controlled entity's data identity.
class MotionHold final : public azur::PositionHold {
public:
    const CabbirdUnityPlayerServiceV1* player{};
    const CabbirdUnityPlayerMotionServiceV1* motion{};
    void Acquire() override {
        if (handle_.id != 0) return;
        Take();
        wanted_ = true;
    }
    // Scene or controlled-object changes revoke a hold without notice (update then returns
    // NOT_FOUND) and native movement resumes, so a held player falls between placements.
    // Re-takes a revoked hold; when no player is live yet, the next tick tries again.
    void Maintain() noexcept {
        if (!wanted_ || !motion) return;
        if (handle_.id != 0 && Succeeded(motion->update(motion->user, handle_, &request_))) return;
        handle_ = {};
        try { Take(); } catch (...) {}
    }
    // The host player snapshot is demand-driven: a snapshot with no request in the last 250 ms clears
    // the cache and fails until a later Game tick samples again. Polling every tick keeps a current
    // sample ready for the synchronous Acquire above.
    void KeepSampled() const noexcept {
        if (!player) return;
        CabbirdUnityPlayerSnapshotV1 snapshot{sizeof(snapshot)};
        static_cast<void>(player->snapshot(player->user, &snapshot));
    }
    void Release() noexcept override {
        wanted_ = false;
        if (handle_.id == 0 || !motion) return;
        try { static_cast<void>(motion->release(motion->user, handle_)); } catch (...) {}
        handle_ = {};
    }

private:
    void Take() {
        azur::Require(player && motion, "Player motion service is unavailable");
        CabbirdUnityPlayerSnapshotV1 snapshot{sizeof(snapshot)};
        azur::Require(Succeeded(player->snapshot(player->user, &snapshot)) &&
                          (snapshot.flags & CABBIRD_UNITY_PLAYER_V1_VALID) && snapshot.entity_id != 0,
                      "No live player for the position hold");
        CabbirdUnityPlayerMotionRequestV1 request{sizeof(request)};
        request.mode = CABBIRD_UNITY_PLAYER_MOTION_V1_HOLD_POSITION;
        request.entity_id = snapshot.entity_id;
        CabbirdGenerationHandleV1 handle{};
        const auto status = motion->acquire(motion->user, &request, &handle);
        if (!Succeeded(status)) azur::Fail("Position hold was refused (status " + std::to_string(status.code) + ")");
        handle_ = handle;
        request_ = request;
    }
    CabbirdGenerationHandleV1 handle_{};
    CabbirdUnityPlayerMotionRequestV1 request_{sizeof(request_)};
    bool wanted_{};
};

constexpr int kCaptureMap = 1;
constexpr int kCaptureTask = 2;

// Press edge of one bound key (Kibo hotkeys.cpp ShortcutPressed).
struct KeyEdge {
    std::uint32_t seen{};
    bool was_down{};
};

struct Context {
    explicit Context(const CabbirdHostApiV1* host) : text(host) {}
    Localizer text;
    ConfigStore config;
    const CabbirdUiServiceV1* ui{};
    const CabbirdCoreServiceV1* core{};
    const CabbirdIl2CppServiceV1* il2cpp{};
    const CabbirdWindowServiceV1* windows{};
    const CabbirdGameLifecycleServiceV1* lifecycle{};
    CabbirdGenerationHandleV1 window{}, cleanup{};
    std::int32_t collision_mask{-1};

    // Render-owned.
    Settings settings;
    std::array<char, kNameCapacity> name_buffer{};
    std::array<char, kNameCapacity> keyword_buffer{};
    std::int32_t probe_requested_world{-1};
    azur::KiboCatalog catalog;  // immutable after Load
    std::array<char, kNameCapacity> family_filter{};
    std::vector<azur::KiboFamily> families;  // cache for (families_world, families_kinds)
    std::int32_t families_world{-1};
    int families_kinds{-1};
    int families_line{-1};
    double loop_x{}, loop_y{}, loop_z{};
    std::vector<Command> outbox;
    Shared shown;
    std::array<bool, 256> capture_previous{};

    // Shared; render only try_locks.
    std::mutex lock;
    std::vector<Command> inbox;
    Shared status;
    std::atomic<int> capturing{};  // Hotkey being rebound: 0 none, kCaptureMap or kCaptureTask.
    std::atomic<std::uint32_t> map_key{};
    std::atomic<std::uint32_t> task_key{};
    std::atomic<bool> map_enabled{};
    std::atomic<bool> map_close{};

    // Game-owned hotkey edge state (Kibo hotkeys.cpp ShortcutPressed).
    KeyEdge map_edge;
    KeyEdge task_edge;

    // Game-owned.
    azur::Mover mover;
    azur::GroundTeleporter ground;
    azur::MapCursor cursor;
    MotionHold hold;
    azur::LuaBridge bridge;
    bool exploring{};
    Clock::time_point next_exploration_tick{};
    bool radar_polling{};
    Clock::time_point next_radar_poll{};
    std::vector<RouteStop> route;
    std::int32_t route_world{};
    Clock::duration route_interval{std::chrono::seconds(5)};
    Clock::time_point next_route_step{};
    // Arrival check of the last route stop: pending until the ground teleport lands, then due
    // once the surroundings had time to stream in.
    bool route_verify{};
    Clock::time_point route_verify_at{};
    Clock::time_point route_wait_since{};
    // Timed repeat: rounds start every route_period; between rounds the traversal waits.
    bool route_repeat{}, route_waiting{};
    Clock::duration route_period{};
    Clock::time_point route_round_start{};
    // Collection traversal: the next() call to repeat, and the arrival check of the last target.
    std::string collect_call;
    Clock::duration collect_interval{std::chrono::seconds(5)};
    Clock::time_point next_collect_step{};
    bool collect_verify{};
    Clock::time_point collect_verify_at{};
    int collect_target{};
    bool collect_preloaded{};  // collect.lua installed once the world is ready (LuaConsole helpers)
    bool collect_loaded{};     // ... and that install succeeded
    Clock::time_point scan_poll_at{};  // next copy of the game's short-lived scan pet cache
    bool collect_refreshing{};  // an egg spot answered WAIT: the server egg list is being refreshed
    Clock::time_point area_back_at{};  // area refresh button: when to restore the mount state
    Clock::time_point collect_wait_since{};
    // Coordinate loop.
    std::vector<azur::Vec3> loop;
    std::int32_t loop_world{};
    bool loop_repeat{};
    Clock::duration loop_interval{std::chrono::seconds(5)};
    Clock::time_point next_loop_step{};
    Clock::time_point loop_wait_since{};
    // Teleport patrol: coverage centres, where the player stood, and the radar search to run once
    // the player is back.
    enum class PatrolPhase { Idle, Moving, Dwelling, Returning } patrol_phase{PatrolPhase::Idle};
    std::vector<azur::Vec3> patrol;
    std::size_t patrol_index{};
    std::int32_t patrol_world{};
    azur::Vec3 patrol_home{};
    Clock::duration patrol_dwell{std::chrono::seconds(2)};
    Clock::time_point patrol_until{};
    Clock::time_point patrol_wait_since{};
    std::string patrol_radar;
    std::vector<Command> work;
    Shared local;
    Clock::time_point next_refresh{}, next_bind{};
    std::string bind_error;

    // Cached labels.
    std::string title;
};

void Log(Context& c, std::uint32_t level, std::string_view message) noexcept {
    if (!c.core || !c.core->log) return;
    try { c.core->log(c.core->user, level, StringView(message)); } catch (...) {}
}

std::string Coordinates(double x, double y, double z) {
    return Number(x, 2) + ", " + Number(y, 2) + ", " + Number(z, 2);
}

// ---------------------------------------------------------------------------------------------
// Game domain

void Report(Context& c, bool ok, std::string message) {
    c.local.ok = ok;
    c.local.message = std::move(message);
}

void Fail(Context& c, std::string_view action, const std::exception& error) {
    Log(c, CABBIRD_CORE_LOG_LEVEL_V1_WARNING, std::string("azur.teleport ") + std::string(action) + ": " + error.what());
    const std::array<std::string_view, 1> args{error.what()};
    Report(c, false, c.text.Format("result.failed", "Teleport failed: {0}", args));
}

bool BindGround(Context& c, const azur::Managed& m) {
    azur::Require(c.collision_mask >= 0, "The teleport compatibility profile is unavailable");
    c.ground.Bind(m, c.collision_mask);
    return true;
}

// ---------------------------------------------------------------------------------------------
// Auto exploration (Kibo exploration.lua, driven like Kibo application.cpp: start, then tick every
// 90 ms; no-repatriation is held from an "ok|" start until a tick stops returning "run|").

Exploration ParseExploration(std::string_view text) {
    Exploration result;
    std::array<std::string_view, 6> parts{};
    std::size_t index{};
    while (index < parts.size()) {
        const auto split = index + 1 < parts.size() ? text.find('|') : std::string_view::npos;
        parts[index++] = text.substr(0, split);
        if (split == std::string_view::npos) break;
        text.remove_prefix(split + 1);
    }
    const auto number = [](std::string_view value) {
        int out{};
        for (const char ch : value) {
            if (ch < '0' || ch > '9') return out;
            out = out * 10 + (ch - '0');
        }
        return out;
    };
    result.state = parts[0];
    result.running = result.state == "run";
    result.phase = number(parts[1]);
    result.done = number(parts[2]);
    result.skipped = number(parts[3]);
    result.total = number(parts[4]);
    result.detail = parts[5];
    return result;
}

void ReadyLua(Context& c, const azur::Managed& m) {
    std::string error;
    azur::Require(c.bridge.Bind(m.Context(), error), error);
    const bool started = c.bridge.Started(m.Context(), error);
    azur::Require(started, error.empty() ? "Lua runtime has not started" : error);
}

void ExplorationOutcome(Context& c, bool ok, std::string message) {
    c.local.exploration_ok = ok;
    c.local.exploration_result = message;
    Report(c, ok, std::move(message));
}

void ReleaseExploration(Context& c, const azur::Managed& m) {
    c.exploring = false;
    c.local.exploration.running = false;
    if (c.ground.Holding()) c.ground.SetNoRepatriation(m, c.mover, c.hold, false);
}

void ExplorationStart(Context& c, const azur::Managed& m, const Command& command) {
    BindGround(c, m);
    ReadyLua(c, m);
    std::string result, error;
    azur::Require(azur::EnsureLuaModule(m.Context(), c.bridge, azur::LuaModule::Exploration, error), error);
    azur::Require(azur::LuaCall(m.Context(), c.bridge, command.lua, result, error), error);
    if (!result.starts_with("ok|")) {
        ReleaseExploration(c, m);
        azur::Fail(result == "err|scene" ? std::string("Exploration is not available in this scene")
                                         : ParseExploration(result).detail);
    }
    try {
        c.ground.SetNoRepatriation(m, c.mover, c.hold, true);
    } catch (...) {
        std::string ignored, stop_error;
        azur::LuaCall(m.Context(), c.bridge, "return __kibo_exp.stop()", ignored, stop_error);
        throw;
    }
    c.exploring = true;
    c.next_exploration_tick = {};
    c.local.exploration_result.clear();
    // "ok|<total>|<city>": the second field is the initial route size.
    c.local.exploration = {true, 0, 0, 0, ParseExploration(result).phase, "run", {}};
    Report(c, true, c.text.Text("explore.started", "Exploration started"));
}

void ExplorationStop(Context& c, const azur::Managed& m) {
    if (c.bridge.Bound()) {
        std::string ignored, error;
        if (!azur::LuaCall(m.Context(), c.bridge, "local s = rawget(_G, '__kibo_exp') if s then return s.stop() end",
                           ignored, error))
            Log(c, CABBIRD_CORE_LOG_LEVEL_V1_WARNING, "azur.teleport exploration stop: " + error);
    }
    ReleaseExploration(c, m);
}

void ExplorationTick(Context& c, const azur::Managed& m, Clock::time_point now) {
    if (!c.exploring || now < c.next_exploration_tick) return;
    c.next_exploration_tick = now + std::chrono::milliseconds(90);
    // GroundTeleporter::Tick drops the no-repatriation scope on a world or position-component
    // change; exploration keeps placing the player, so take it again once the world is ready.
    if (!c.ground.Holding() && c.mover.WorldReady(m)) {
        try { c.ground.SetNoRepatriation(m, c.mover, c.hold, true); } catch (...) {}
    }
    std::string result, error;
    if (!azur::LuaCall(m.Context(), c.bridge,
                       "local s = rawget(_G, '__kibo_exp') if s and s.running then return s.tick() end "
                       "return 'idle|0|0|0|0|'",
                       result, error)) {
        ExplorationStop(c, m);
        const std::array<std::string_view, 1> args{error};
        ExplorationOutcome(c, false, c.text.Format("explore.failed", "Exploration stopped: {0}", args));
        return;
    }
    auto state = ParseExploration(result);
    c.local.exploration = state;
    if (state.running) return;
    ReleaseExploration(c, m);
    if (state.state == "done") {
        const auto done = std::to_string(state.done), skipped = std::to_string(state.skipped),
                   total = std::to_string(state.total);
        const std::array<std::string_view, 3> args{done, skipped, total};
        ExplorationOutcome(c, true, c.text.Format("explore.done", "Exploration finished: {0} done, {1} skipped, {2} total", args));
    } else if (state.state == "scene") {
        ExplorationOutcome(c, false, c.text.Text("explore.scene", "The map changed; exploration stopped"));
    } else if (state.state == "err") {
        Log(c, CABBIRD_CORE_LOG_LEVEL_V1_WARNING, "azur.teleport exploration: " + state.detail);
        const std::array<std::string_view, 1> args{state.detail};
        ExplorationOutcome(c, false, c.text.Format("explore.failed", "Exploration stopped: {0}", args));
    } else {
        ExplorationOutcome(c, true, c.text.Text("explore.stopped", "Exploration stopped"));
    }
}

// ---------------------------------------------------------------------------------------------
// Radar (Kibo utilities.lua radarScan/radarPoll/radarDump, polled every 150 ms as Kibo's
// utility.radar schedule; a DONE result with auto teleport runs Kibo's radarTeleport action).

// At most `fields` parts (0: no limit); the last part keeps any further separators.
std::vector<std::string_view> Split(std::string_view text, std::size_t fields, char separator = '|') {
    std::vector<std::string_view> parts;
    while (fields == 0 || parts.size() + 1 < fields) {
        const auto split = text.find(separator);
        if (split == std::string_view::npos) break;
        parts.push_back(text.substr(0, split));
        text.remove_prefix(split + 1);
    }
    parts.push_back(text);
    return parts;
}

bool ParseFloat(std::string_view text, float& value) {
    const auto parsed = std::from_chars(text.data(), text.data() + text.size(), value);
    return parsed.ec == std::errc{} && parsed.ptr == text.data() + text.size() && std::isfinite(value);
}

std::vector<RadarItem> ParseRadarDump(std::string_view dump) {
    std::vector<RadarItem> items;
    while (!dump.empty()) {
        const auto end = dump.find('\n');
        const auto line = dump.substr(0, end);
        dump.remove_prefix(end == std::string_view::npos ? dump.size() : end + 1);
        const auto parts = Split(line, 7);
        RadarItem item;
        if (parts.size() != 7 || !ParseFloat(parts[1], item.position.x) || !ParseFloat(parts[2], item.position.y) ||
            !ParseFloat(parts[3], item.position.z) || !ParseFloat(parts[4], item.distance))
            continue;
        item.kind = parts[0] == "1" ? 1 : 2;
        item.label = parts[6];
        items.push_back(std::move(item));
    }
    return items;
}

void GroundTeleportTo(Context& c, const azur::Managed& m, azur::Vec3 target) {
    BindGround(c, m);
    if (c.ground.Active()) c.ground.Cancel(m, c.hold);
    c.ground.Start(m, c.mover, c.hold, target, true, 200.f);
    Report(c, true, c.ground.Active()
                        ? c.text.Text("result.waiting", "Waiting for the terrain to load")
                        : c.text.Format("result.teleported", "Teleported to {0}",
                                        std::array<std::string_view, 1>{Coordinates(target.x, target.y, target.z)}));
}

void RadarScan(Context& c, const azur::Managed& m, const Command& command) {
    ReadyLua(c, m);
    std::string result, error;
    azur::Require(azur::EnsureLuaModule(m.Context(), c.bridge, azur::LuaModule::Utilities, error), error);
    // collect.lua supplies the radar's local egg and enemy-group results (__azur_collect.radarExtra).
    azur::Require(azur::EnsureLuaModule(m.Context(), c.bridge, azur::LuaModule::Collect, error), error);
    azur::Require(azur::LuaCall(m.Context(), c.bridge, command.lua, result, error), error);
    if (result.starts_with("ERR|")) azur::Fail(result.substr(4));
    c.radar_polling = true;
    c.next_radar_poll = {};
    c.local.radar_pending = true;
    c.local.radar_items.clear();
    c.local.radar_message = result.starts_with("PENDING|") ? result.substr(8) : result;
}

void RadarStop(Context& c, const azur::Managed& m) {
    c.radar_polling = false;
    c.local.radar_pending = false;
    if (!c.bridge.Bound()) return;
    std::string ignored, error;
    azur::LuaCall(m.Context(), c.bridge, "local s = rawget(_G, '__kibo_util') if s then return s.stopRadar() end",
                  ignored, error);
}

void RadarPoll(Context& c, const azur::Managed& m, Clock::time_point now) {
    if (!c.radar_polling || now < c.next_radar_poll) return;
    c.next_radar_poll = now + std::chrono::milliseconds(150);
    std::string result, error;
    // Kibo lua_catalog.json utility.radar tick, verbatim.
    if (!azur::LuaCall(m.Context(), c.bridge,
                       "local job=__kibo_util.radar if job and not job.reported and (job.active or job.done) then "
                       "local result=__kibo_util.radarPoll() if result:sub(1,5)==\"DONE|\" then job.reported=true end "
                       "return result end return \"idle\"",
                       result, error))
        azur::Fail(error);
    if (result.starts_with("PENDING|")) {
        c.local.radar_message = result.substr(8);
        return;
    }
    c.radar_polling = false;
    c.local.radar_pending = false;
    if (!result.starts_with("DONE|")) return;
    // DONE|<count>|<autoTp>|<x>|<y>|<z>|<message>
    const auto parts = Split(std::string_view(result).substr(5), 6);
    if (parts.size() != 6) azur::Fail("Radar result has no complete position");
    c.local.radar_message = parts[5];
    std::string dump;
    azur::Require(azur::LuaCall(m.Context(), c.bridge, "return __kibo_util.radarDump()", dump, error), error);
    c.local.radar_items = ParseRadarDump(dump);
    azur::Vec3 nearest{};
    if (parts[0] == "0" || parts[1] == "0") return;
    if (!ParseFloat(parts[2], nearest.x) || !ParseFloat(parts[3], nearest.y) || !ParseFloat(parts[4], nearest.z))
        azur::Fail("Radar result contains an invalid coordinate");
    GroundTeleportTo(c, m, nearest);
}

// ---------------------------------------------------------------------------------------------
// Collection targets (Kibo movement.cpp CollectNext; scan and selection run in collect.lua).

// A Lua string literal for arbitrary UTF-8 text: quotes, backslashes and control bytes escaped.
std::string LuaQuote(std::string_view text) {
    std::string out = "\"";
    for (const unsigned char ch : text) {
        if (ch == '"' || ch == '\\') {
            out += '\\';
            out += static_cast<char>(ch);
        } else if (ch < 0x20 || ch == 0x7f) {
            out += "\\" + std::to_string(ch);
        } else {
            out += static_cast<char>(ch);
        }
    }
    return out + "\"";
}

void ReadyCollect(Context& c, const azur::Managed& m) {
    ReadyLua(c, m);
    std::string error;
    azur::Require(azur::EnsureLuaModule(m.Context(), c.bridge, azur::LuaModule::Collect, error), error);
}

void CollectReport(Context& c, bool ok, std::string message) {
    c.local.collect_ok = ok;
    c.local.collect_message = message;
    Report(c, ok, std::move(message));
}

// Returns false when no target is left. Targets that are completed, or streamed in and inactive,
// are never chosen when the call asks for available targets only (collect.lua available()).
bool CollectNext(Context& c, const azur::Managed& m, const Command& command) {
    ReadyCollect(c, m);
    std::string result, error;
    azur::Require(azur::LuaCall(m.Context(), c.bridge, command.lua, result, error), error);
    if (result.starts_with("ERR|")) azur::Fail(result.substr(4));
    if (!result.starts_with("OK|")) {
        CollectReport(c, false, c.text.Text("collect.none", "No unvisited target matches the filters"));
        return false;
    }
    // OK|<city>|<x>|<y>|<z>|<id>|<remaining>|<label>
    const auto parts = Split(std::string_view(result).substr(3), 7);
    azur::Vec3 target{};
    if (parts.size() != 7 || !ParseFloat(parts[1], target.x) || !ParseFloat(parts[2], target.y) ||
        !ParseFloat(parts[3], target.z))
        azur::Fail("Collection target is invalid");
    // Kibo: GroundTeleport(x, y, z, has_height = true, 200), then mark the target visited.
    GroundTeleportTo(c, m, target);
    std::string ignored;
    azur::Require(azur::LuaCall(m.Context(), c.bridge,
                                "return __azur_collect.mark(" + std::string(parts[0]) + "," + std::string(parts[4]) + ")",
                                ignored, error),
                  error);
    int remaining{};
    std::from_chars(parts[5].data(), parts[5].data() + parts[5].size(), remaining);
    const auto left = std::to_string(remaining > 0 ? remaining - 1 : 0);
    const std::array<std::string_view, 2> args{parts[6], left};
    CollectReport(c, true, c.text.Format("collect.target", "{0} ({1} left)", args));
    c.collect_target = 0;
    std::from_chars(parts[4].data(), parts[4].data() + parts[4].size(), c.collect_target);
    c.collect_verify = c.collect_target != 0;  // negative: a live egg entity id
    c.collect_verify_at = {};
    c.collect_refreshing = false;
    return true;
}

// Area refresh button: eggs near a teleport target stream in late and show up at once after a
// mount toggle. collect.lua refreshes the server egg list and toggles the mount; AreaTick restores
// the original mount state two seconds later.
void AreaRefresh(Context& c, const azur::Managed& m) {
    if (c.area_back_at != Clock::time_point{}) return;  // the previous refresh is still running
    ReadyCollect(c, m);
    std::string result, error;
    azur::Require(azur::LuaCall(m.Context(), c.bridge, "return __azur_collect.areaRefresh()", result, error), error);
    if (result.starts_with("ERR|")) azur::Fail(result.substr(4));
    c.area_back_at = Clock::now() + std::chrono::seconds(2);
    CollectReport(c, true, c.text.Text("collect.area_refreshing", "Refreshing the area"));
}

void AreaTick(Context& c, const azur::Managed& m, Clock::time_point now) {
    // A hot reload leaves the previous collect.lua in the game VM until a collect command runs;
    // install the current one as soon as the world is ready so LuaConsole helpers match.
    if (!c.collect_preloaded && c.mover.WorldReady(m)) {
        c.collect_preloaded = true;
        try {
            ReadyCollect(c, m);
            c.collect_loaded = true;
        } catch (const std::exception&) {}  // the next collect command loads it
    }
    // ScanManager clears its wild Kibo individual data (CatchPetInfo) a few seconds after each scan;
    // collect.lua keeps a copy for __azur_collect.scanPets(). Failures are left to the next poll.
    if (c.collect_loaded && now >= c.scan_poll_at && c.mover.WorldReady(m)) {
        c.scan_poll_at = now + std::chrono::milliseconds(500);
        try {
            std::string ignored, error;
            static_cast<void>(azur::LuaCall(m.Context(), c.bridge, "return __azur_collect.scanPoll()", ignored, error));
        } catch (const std::exception&) {}
    }
    if (c.area_back_at == Clock::time_point{} || now < c.area_back_at) return;
    c.area_back_at = {};
    std::string result, error;
    azur::Require(azur::LuaCall(m.Context(), c.bridge, "return __azur_collect.areaBack()", result, error), error);
    if (result.starts_with("ERR|")) azur::Fail(result.substr(4));
    CollectReport(c, true, c.text.Text("collect.area_refreshed", "Area refreshed"));
}

void CollectHalt(Context& c, std::string message) {
    c.local.collect_auto = false;
    c.collect_wait_since = {};
    CollectReport(c, true, std::move(message));
}

// Arrival check: once landed and streamed in, a target that is completed or inactive is gone.
// Automatic traversal then moves on at once instead of waiting out its interval. Egg spots answer
// WAIT while collect.lua refreshes the server egg list, and 2 when the server lists an egg that is
// not streamed in yet (the area refresh button shows it); the full interval counts from then.
void CollectVerify(Context& c, const azur::Managed& m, Clock::time_point now) {
    if (!c.collect_verify || c.ground.Active()) return;
    if (c.collect_verify_at == Clock::time_point{}) {
        c.collect_verify_at = now + std::chrono::milliseconds(1500);
        return;
    }
    if (now < c.collect_verify_at) return;
    std::string result, error;
    azur::Require(azur::LuaCall(m.Context(), c.bridge, "return __azur_collect.present(" + std::to_string(c.collect_target) + ")",
                                result, error),
                  error);
    if (result.starts_with("ERR|")) azur::Fail(result.substr(4));
    if (result == "WAIT") {
        if (!c.collect_refreshing)
            CollectReport(c, true, c.text.Text("collect.refreshing", "Asking the server about the egg"));
        c.collect_refreshing = true;
        c.collect_verify_at = now + std::chrono::milliseconds(300);
        return;
    }
    c.collect_verify = false;
    if (result != "0") {
        if (result == "2")
            CollectReport(c, true, c.text.Text("collect.egg_listed",
                                               "The server lists an egg here; refresh the area if it does not show"));
        else if (c.collect_refreshing)
            CollectReport(c, true, c.text.Text("collect.egg_found", "The egg is here"));
        if (c.collect_refreshing)
            c.next_collect_step = std::max(c.next_collect_step, now + c.collect_interval);
        return;
    }
    CollectReport(c, false, c.text.Text("collect.gone", "The target is gone; skipping"));
    if (c.local.collect_auto) c.next_collect_step = now;
}

// Long runs cross battles, loading screens and character switches where the player is briefly
// unavailable; a step that fails then is retried for up to a minute before the run stops.
bool WaitForPlayer(Context& c, Clock::time_point now, Clock::time_point& since, const std::exception& error) {
    if (since == Clock::time_point{}) since = now;
    if (now - since > std::chrono::seconds(60)) return false;
    Report(c, false, c.text.Format("wait.player", "Waiting for the player: {0}",
                                   std::array<std::string_view, 1>{error.what()}));
    return true;
}

void CollectTick(Context& c, const azur::Managed& m, Clock::time_point now) {
    if (!c.collect_verify && !c.local.collect_auto) return;
    if (!c.mover.WorldReady(m)) return;
    try { CollectVerify(c, m, now); }
    catch (const std::exception&) {}  // the hero is not readable yet; the check runs again next tick
    if (!c.local.collect_auto || now < c.next_collect_step || c.ground.Active() || c.collect_verify) return;
    try {
        if (!CollectNext(c, m, {Kind::CollectNext, {}, false, 0, c.collect_call})) {
            CollectHalt(c, c.text.Text("collect.finished", "Traversal finished: no target left"));
            return;
        }
        c.collect_wait_since = {};
        c.next_collect_step = now + c.collect_interval;
    } catch (const std::exception& error) {
        if (!WaitForPlayer(c, now, c.collect_wait_since, error)) throw;
        c.local.collect_message = c.local.message;
        c.next_collect_step = now + std::chrono::seconds(1);
    }
}

void CollectProbe(Context& c, const azur::Managed& m) {
    ReadyCollect(c, m);
    std::string result, error;
    azur::Require(azur::LuaCall(m.Context(), c.bridge, "return __azur_collect.probe()", result, error), error);
    if (result.starts_with("ERR|")) azur::Fail(result.substr(4));
    // OK|<city>|<type>:<defined>:<count>,...
    const auto parts = Split(std::string_view(result).substr(3), 2);
    if (parts.size() != 2) azur::Fail("Point probe result is invalid");
    std::int32_t world{};
    std::from_chars(parts[0].data(), parts[0].data() + parts[0].size(), world);
    std::vector<PointStatus> points;
    auto rest = parts[1];
    while (!rest.empty()) {
        const auto comma = rest.find(',');
        const auto item = rest.substr(0, comma);
        rest.remove_prefix(comma == std::string_view::npos ? rest.size() : comma + 1);
        const auto first = item.find(':'), second = item.rfind(':');
        if (first == std::string_view::npos || second == first) continue;
        PointStatus status{std::string(item.substr(0, first)), item.substr(first + 1, second - first - 1) == "1", 0};
        const auto count = item.substr(second + 1);
        std::from_chars(count.data(), count.data() + count.size(), status.count);
        points.push_back(std::move(status));
    }
    c.local.points = std::move(points);
    c.local.points_world = world;
}

void CollectReset(Context& c, const azur::Managed& m) {
    ReadyCollect(c, m);
    std::string ignored, error;
    azur::Require(azur::LuaCall(m.Context(), c.bridge, "return __azur_collect.reset()", ignored, error), error);
    CollectReport(c, true, c.text.Text("collect.reset_done", "Visited targets cleared"));
}

// ---------------------------------------------------------------------------------------------
// Task teleport (Kibo tasks.lua findPos + application.cpp taskTeleport result action).

void TaskReport(Context& c, bool ok, std::string message) {
    c.local.task_ok = ok;
    c.local.task_message = message;
    Report(c, ok, std::move(message));
}

// Returns false when the traced task has no known position ("NONE").
bool TaskPosition(Context& c, const azur::Managed& m, azur::Vec3& position) {
    ReadyLua(c, m);
    std::string result, error;
    azur::Require(azur::EnsureLuaModule(m.Context(), c.bridge, azur::LuaModule::Tasks, error), error);
    azur::Require(azur::LuaCall(m.Context(), c.bridge, "return __kibo_task.findPos()", result, error), error);
    if (!result.starts_with("OK|")) return false;
    const auto parts = Split(std::string_view(result).substr(3), 3);
    if (parts.size() != 3 || !ParseFloat(parts[0], position.x) || !ParseFloat(parts[1], position.y) ||
        !ParseFloat(parts[2], position.z))
        azur::Fail("Task position is invalid");
    return true;
}

void TaskFind(Context& c, const azur::Managed& m) {
    azur::Vec3 position{};
    if (!TaskPosition(c, m, position)) {
        TaskReport(c, false, c.text.Text("task.none", "The traced task has no known position"));
        return;
    }
    TaskReport(c, true, c.text.Format("task.position", "Task position: {0}",
                                      std::array<std::string_view, 1>{Coordinates(position.x, position.y, position.z)}));
}

void TaskTeleport(Context& c, const azur::Managed& m) {
    azur::Vec3 position{};
    if (!TaskPosition(c, m, position)) {
        TaskReport(c, false, c.text.Text("task.none", "The traced task has no known position"));
        return;
    }
    if (c.ground.Bound()) c.ground.Cancel(m, c.hold);
    const auto player = c.mover.Controlled(m);
    // Kibo: a real height is placed exactly 0.6 above; a flat (y = 0) position snaps to the ground.
    const auto target = std::abs(position.y) >= 0.01f
                            ? azur::Vec3{position.x, position.y + 0.6f, position.z}
                            : c.mover.SnapDestination(m, player, {position.x, 0.f, position.z});
    c.mover.Place(m, player, target);
    TaskReport(c, true, c.text.Format("result.teleported", "Teleported to {0}",
                                      std::array<std::string_view, 1>{Coordinates(target.x, target.y, target.z)}));
}

// ---------------------------------------------------------------------------------------------
// Kibo route traversal (AzurPromiliaData spawn points; known-height ground teleport per stop).

// Live kibo of the stop's species near a route stop (__azur_collect.alive). Monster entities exist
// only near the player, so "none" is evidence of absence only while the player is within the
// stream radius.
struct KiboPresence {
    int count{};
    float distance{}, radius{};
    bool Gone() const noexcept { return count == 0 && distance <= radius; }
};
constexpr float kKiboRadius = 30.f;  // spawn points are where a kibo appears; it roams around them

KiboPresence Presence(Context& c, const azur::Managed& m, azur::Vec3 point, std::int32_t species) {
    ReadyCollect(c, m);
    std::string result, error;
    azur::Require(azur::LuaCall(m.Context(), c.bridge,
                                "return __azur_collect.alive(" + Number(point.x, 3) + "," + Number(point.y, 3) + "," +
                                    Number(point.z, 3) + "," + Number(kKiboRadius, 1) + "," + std::to_string(species) + ")",
                                result, error),
                  error);
    if (result.starts_with("ERR|")) azur::Fail(result.substr(4));
    const auto parts = Split(result, 3);
    KiboPresence presence;
    if (parts.size() != 3 || std::from_chars(parts[0].data(), parts[0].data() + parts[0].size(), presence.count).ec != std::errc{} ||
        !ParseFloat(parts[1], presence.distance) || !ParseFloat(parts[2], presence.radius))
        azur::Fail("Kibo presence result is invalid");
    return presence;
}

// Teleports to the first stop from position (walking by step) whose surroundings are not
// already known to be empty. Returns false when every remaining stop was skipped.
bool RouteGo(Context& c, const azur::Managed& m, int position, int step) {
    azur::Require(position >= 0 && position < static_cast<int>(c.route.size()), "The route has no such stop");
    azur::Require(c.mover.CurrentWorld(m) == c.route_world, "The route belongs to another map");
    int skipped = 0;
    for (; position >= 0 && position < static_cast<int>(c.route.size()); position += step) {
        const auto& stop = c.route[static_cast<std::size_t>(position)];
        if (Presence(c, m, stop.position, stop.species).Gone()) {
            ++skipped;
            continue;
        }
        GroundTeleportTo(c, m, stop.position);
        c.local.route_position = position;
        c.local.route_label = stop.label;
        c.local.route_message = skipped ? c.text.Format("route.skipped", "Skipped {0} stops with no kibo nearby",
                                                        std::array<std::string_view, 1>{std::to_string(skipped)})
                                        : std::string{};
        c.route_verify = true;
        c.route_verify_at = {};
        return true;
    }
    if (step > 0) c.local.route_position = static_cast<int>(c.route.size()) - 1;
    return false;
}

void RouteHalt(Context& c, std::string message) {
    c.local.route_auto = false;
    c.route_wait_since = {};
    c.route_waiting = false;
    c.local.route_round = 0;
    c.local.route_next_in = -1;
    c.local.route_message = std::move(message);
}

// End of a round: with timed repeat the traversal waits for the next round, otherwise it stops.
void RouteRoundEnd(Context& c, std::string message) {
    if (!c.route_repeat) {
        RouteHalt(c, std::move(message));
        return;
    }
    c.route_waiting = true;
    c.route_wait_since = {};
    c.local.route_message = std::move(message);
}

// Arrival check: once landed and streamed in, a stop with no live kibo is reported, and automatic
// traversal moves on at once instead of waiting out its interval.
void RouteVerify(Context& c, const azur::Managed& m, Clock::time_point now) {
    if (!c.route_verify || c.ground.Active()) return;
    if (c.route_verify_at == Clock::time_point{}) {
        c.route_verify_at = now + std::chrono::milliseconds(1500);
        return;
    }
    if (now < c.route_verify_at) return;
    const auto position = c.local.route_position;
    if (position < 0 || position >= static_cast<int>(c.route.size())) {
        c.route_verify = false;
        return;
    }
    const auto& stop = c.route[static_cast<std::size_t>(position)];
    const auto presence = Presence(c, m, stop.position, stop.species);
    c.route_verify = false;
    if (presence.count > 0) return;
    c.local.route_message = c.text.Text("route.gone", "No kibo here any more");
    if (c.local.route_auto) c.next_route_step = now;
}

void RouteTick(Context& c, const azur::Managed& m, Clock::time_point now) {
    if (!c.route_verify && !c.local.route_auto) return;
    if (!c.mover.WorldReady(m)) return;
    try { RouteVerify(c, m, now); }
    catch (const std::exception&) {}  // the hero is not readable yet; the check runs again next tick
    if (!c.local.route_auto || now < c.next_route_step || c.ground.Active() || c.route_verify) return;
    if (c.mover.CurrentWorld(m) != c.route_world) {
        RouteHalt(c, c.text.Text("route.map_changed", "The map changed; the route stopped"));
        return;
    }
    if (c.route_waiting) {
        const auto due = c.route_round_start + c.route_period;
        if (now < due) {
            c.local.route_next_in =
                static_cast<int>(std::chrono::duration_cast<std::chrono::seconds>(due - now).count()) + 1;
            return;
        }
        // A round that took longer than the period starts the next one at once.
        c.route_waiting = false;
        c.route_round_start = now;
        c.local.route_next_in = -1;
        c.local.route_position = -1;
        ++c.local.route_round;
        c.local.route_message = c.text.Format("route.round", "Round {0} started",
                                              std::array<std::string_view, 1>{std::to_string(c.local.route_round)});
    }
    const int next = c.local.route_position + 1;
    if (next >= static_cast<int>(c.route.size())) {
        RouteRoundEnd(c, c.text.Text("route.finished", "Route finished"));
        return;
    }
    try {
        if (!RouteGo(c, m, next, 1)) {
            RouteRoundEnd(c, c.text.Text("route.none_left", "No kibo is left near the remaining stops"));
            return;
        }
        c.route_wait_since = {};
        c.next_route_step = now + c.route_interval;
    } catch (const std::exception& error) {
        if (!WaitForPlayer(c, now, c.route_wait_since, error)) throw;
        c.local.route_message = c.local.message;
        c.next_route_step = now + std::chrono::seconds(1);
    }
}

void RouteCommand(Context& c, const azur::Managed& m, const Command& command) {
    switch (command.kind) {
    case Kind::RouteSet:
        c.route = command.stops;
        c.route_world = c.mover.CurrentWorld(m);
        c.route_verify = false;
        c.local.route_total = static_cast<int>(c.route.size());
        c.local.route_position = -1;
        c.local.route_auto = false;
        c.route_waiting = false;
        c.local.route_round = 0;
        c.local.route_next_in = -1;
        c.local.route_label.clear();
        c.local.route_message = c.text.Format("route.planned", "Route planned: {0} stops",
                                              std::array<std::string_view, 1>{std::to_string(c.route.size())});
        return;
    case Kind::RouteNext:
        if (c.local.route_position + 1 >= static_cast<int>(c.route.size())) {
            RouteHalt(c, c.text.Text("route.finished", "Route finished"));
            return;
        }
        if (!RouteGo(c, m, c.local.route_position + 1, 1))
            RouteHalt(c, c.text.Text("route.none_left", "No kibo is left near the remaining stops"));
        return;
    case Kind::RoutePrevious:
        if (!RouteGo(c, m, std::max(c.local.route_position - 1, 0), -1))
            RouteHalt(c, c.text.Text("route.none_left", "No kibo is left near the remaining stops"));
        return;
    case Kind::RouteAuto:
        azur::Require(!c.route.empty(), "Plan a route first");
        c.route_interval = std::chrono::duration_cast<Clock::duration>(std::chrono::duration<float>(command.interval));
        c.route_repeat = command.repeat;
        c.route_period = std::chrono::duration_cast<Clock::duration>(std::chrono::duration<float>(command.period));
        c.route_round_start = Clock::now();
        c.route_waiting = false;
        // A finished route starts over; otherwise it continues from the current stop.
        if (c.local.route_position + 1 >= static_cast<int>(c.route.size())) c.local.route_position = -1;
        c.local.route_round = command.repeat ? 1 : 0;
        c.local.route_next_in = -1;
        c.local.route_auto = true;
        c.local.route_message.clear();
        c.route_wait_since = {};
        c.next_route_step = {};
        return;
    case Kind::RouteStop:
        RouteHalt(c, c.text.Text("route.stopped", "Automatic traversal stopped"));
        return;
    default:
        return;
    }
}

// ---------------------------------------------------------------------------------------------
// Coordinate loop (user-entered coordinates, ground teleport with known height per stop).

void LoopHalt(Context& c, std::string message) {
    c.local.loop_running = false;
    c.loop_wait_since = {};
    c.local.loop_message = std::move(message);
}

void LoopCommand(Context& c, const azur::Managed& m, const Command& command) {
    if (command.kind == Kind::LoopStop) {
        LoopHalt(c, c.text.Text("loop.stopped", "Coordinate loop stopped"));
        return;
    }
    azur::Require(!command.stops.empty(), "Add a coordinate first");
    c.loop.clear();
    for (const auto& stop : command.stops) c.loop.push_back(stop.position);
    c.loop_world = c.mover.CurrentWorld(m);
    c.loop_repeat = command.repeat;
    c.loop_interval = std::chrono::duration_cast<Clock::duration>(std::chrono::duration<float>(command.interval));
    c.next_loop_step = {};
    c.loop_wait_since = {};
    c.local.loop_running = true;
    c.local.loop_position = -1;
    c.local.loop_total = static_cast<int>(c.loop.size());
    c.local.loop_message.clear();
}

void LoopTick(Context& c, const azur::Managed& m, Clock::time_point now) {
    if (!c.local.loop_running || now < c.next_loop_step || c.ground.Active() || !c.mover.WorldReady(m)) return;
    if (c.mover.CurrentWorld(m) != c.loop_world) {
        LoopHalt(c, c.text.Text("loop.map_changed", "The map changed; the loop stopped"));
        return;
    }
    int next = c.local.loop_position + 1;
    if (next >= static_cast<int>(c.loop.size())) {
        if (!c.loop_repeat) {
            LoopHalt(c, c.text.Text("loop.finished", "Coordinate loop finished"));
            return;
        }
        next = 0;
    }
    try {
        GroundTeleportTo(c, m, c.loop[static_cast<std::size_t>(next)]);
        c.local.loop_position = next;
        c.local.loop_message.clear();
        c.loop_wait_since = {};
        c.next_loop_step = now + c.loop_interval;
    } catch (const std::exception& error) {
        if (!WaitForPlayer(c, now, c.loop_wait_since, error)) throw;
        c.local.loop_message = c.local.message;
        c.next_loop_step = now + std::chrono::seconds(1);
    }
}

// ---------------------------------------------------------------------------------------------
// Teleport patrol. The JP server keeps enemy-group server data (EnemyGroupSync with the special
// type) only for groups near the real player and ignores spoofed position reports (tested with
// Cabbird's map scan at 70 ms and 3 s per area), so the player itself visits coverage centres of
// the map's enemy groups. It hovers above each centre (no-repatriation hold, so it neither falls
// nor touches the group), collect.lua records the special groups it sees, and the player is sent
// back to where it started before the radar search runs. Nothing else may move the player
// meanwhile: it starts only when no traversal is active and other commands wait for it.

constexpr float kPatrolRadius = 80.0f;      // m covered around each stop
constexpr float kPatrolHeight = 25.0f;      // m above the centre while hovering
constexpr int kPatrolMaximumStops = 400;

bool Traversing(const Context& c) {
    return c.exploring || c.local.route_auto || c.local.collect_auto || c.local.loop_running || c.ground.Active() ||
           c.ground.Holding();
}

bool Patrolling(const Context& c) { return c.patrol_phase != Context::PatrolPhase::Idle; }

void PatrolHalt(Context& c, bool ok, std::string message) {
    c.patrol_phase = Context::PatrolPhase::Idle;
    c.patrol.clear();
    c.patrol_radar.clear();
    c.patrol_wait_since = {};
    c.local.patrol_running = false;
    c.local.patrol_ok = ok;
    c.local.patrol_message = std::move(message);
}

// Leaves the hover and lands back where the patrol started; the radar runs once landed.
void PatrolReturn(Context& c, const azur::Managed& m) {
    if (c.ground.Holding()) c.ground.SetNoRepatriation(m, c.mover, c.hold, false);
    GroundTeleportTo(c, m, c.patrol_home);
    c.patrol_phase = Context::PatrolPhase::Returning;
}

void PatrolMove(Context& c, const azur::Managed& m) {
    const auto& centre = c.patrol[c.patrol_index];
    c.mover.Place(m, c.mover.Controlled(m), {centre.x, centre.y + kPatrolHeight, centre.z});
    c.patrol_phase = Context::PatrolPhase::Dwelling;
    c.local.patrol_done = static_cast<int>(c.patrol_index) + 1;
}

void PatrolStart(Context& c, const azur::Managed& m, const Command& command) {
    if (Traversing(c)) azur::Fail(c.text.Text("patrol.busy", "Stop exploration, traversal and loops first"));
    ReadyCollect(c, m);
    std::string result, error;
    azur::Require(azur::LuaCall(m.Context(), c.bridge, "return __azur_collect.patrolPoints()", result, error), error);
    if (result.starts_with("ERR|")) azur::Fail(result.substr(4));
    azur::Require(result.starts_with("OK|"), "Unexpected patrol point list");
    std::vector<azur_patrol::Position> points;
    for (const auto entry : Split(std::string_view(result).substr(3), 0, ';')) {
        const auto parts = Split(entry, 3, ',');
        azur_patrol::Position p;
        if (parts.size() == 3 && ParseFloat(parts[0], p.x) && ParseFloat(parts[1], p.y) && ParseFloat(parts[2], p.z))
            points.push_back(p);
    }
    if (points.empty()) azur::Fail(c.text.Text("patrol.empty", "This map has no enemy groups to patrol"));
    const auto player = c.mover.Controlled(m);
    c.patrol_home = c.mover.Position(m, player);
    auto centres = azur_patrol::SelectCoverageCenters(points, kPatrolRadius);
    azur_patrol::OrderCenters(centres, {c.patrol_home.x, c.patrol_home.y, c.patrol_home.z});
    if (centres.size() > static_cast<std::size_t>(kPatrolMaximumStops))
        centres.resize(static_cast<std::size_t>(kPatrolMaximumStops));
    c.patrol.clear();
    for (const auto& centre : centres) c.patrol.push_back({centre.x, centre.y, centre.z});
    c.patrol_world = c.mover.CurrentWorld(m);
    c.patrol_index = 0;
    c.patrol_dwell = std::chrono::duration_cast<Clock::duration>(std::chrono::duration<float>(command.interval));
    c.patrol_radar = command.lua;
    c.patrol_wait_since = {};
    BindGround(c, m);
    c.ground.SetNoRepatriation(m, c.mover, c.hold, true);
    c.patrol_phase = Context::PatrolPhase::Moving;
    c.local.patrol_running = true;
    c.local.patrol_ok = true;
    c.local.patrol_done = 0;
    c.local.patrol_total = static_cast<int>(c.patrol.size());
    c.local.patrol_found = 0;
    const auto stops = std::to_string(c.patrol.size()), world = std::to_string(c.patrol_world);
    c.local.patrol_message = c.text.Text("patrol.started", "Teleport patrol started");
    Log(c, CABBIRD_CORE_LOG_LEVEL_V1_INFO,
        c.text.Format("patrol.log.started", "Teleport patrol started: map {0}, {1} stops",
                      std::array<std::string_view, 2>{world, stops}));
}

void PatrolStop(Context& c, const azur::Managed& m) {
    if (!Patrolling(c)) return;
    const bool returning = c.patrol_phase == Context::PatrolPhase::Returning;
    c.patrol_radar.clear();
    if (!returning && c.mover.WorldReady(m) && c.mover.CurrentWorld(m) == c.patrol_world) {
        PatrolReturn(c, m);
        c.local.patrol_message = c.text.Text("patrol.returning", "Returning to the starting position");
        return;
    }
    if (c.ground.Holding()) c.ground.SetNoRepatriation(m, c.mover, c.hold, false);
    PatrolHalt(c, true, c.text.Text("patrol.stopped", "Teleport patrol stopped"));
}

void PatrolTick(Context& c, const azur::Managed& m, Clock::time_point now) {
    if (!Patrolling(c) || !c.mover.WorldReady(m)) return;
    if (c.mover.CurrentWorld(m) != c.patrol_world) {
        if (c.ground.Holding()) c.ground.SetNoRepatriation(m, c.mover, c.hold, false);
        PatrolHalt(c, false, c.text.Text("patrol.map_changed", "The map changed; the patrol stopped"));
        return;
    }
    if (c.ground.Active()) return;
    using Phase = Context::PatrolPhase;
    try {
        switch (c.patrol_phase) {
        case Phase::Idle:
            return;
        case Phase::Moving:
            if (now < c.patrol_until) return;
            PatrolMove(c, m);
            c.patrol_until = now + c.patrol_dwell;
            break;
        case Phase::Dwelling: {
            if (now < c.patrol_until) return;
            std::string result, error;
            azur::Require(azur::LuaCall(m.Context(), c.bridge, "return __azur_collect.patrolSnapshot()", result, error),
                          error);
            if (result.starts_with("ERR|")) azur::Fail(result.substr(4));
            if (result.starts_with("OK|")) {
                int found{};
                const auto digits = std::string_view(result).substr(3);
                std::from_chars(digits.data(), digits.data() + digits.size(), found);
                c.local.patrol_found = found;
            }
            if (++c.patrol_index >= c.patrol.size()) {
                PatrolReturn(c, m);
                c.local.patrol_message = c.text.Text("patrol.returning", "Returning to the starting position");
                return;
            }
            // A failed move is retried from Moving, so the stop is not counted twice.
            c.patrol_phase = Phase::Moving;
            PatrolMove(c, m);
            c.patrol_until = now + c.patrol_dwell;
            break;
        }
        case Phase::Returning: {
            const auto found = std::to_string(c.local.patrol_found), stops = std::to_string(c.patrol.size()),
                       world = std::to_string(c.patrol_world);
            auto radar = std::exchange(c.patrol_radar, {});
            const bool completed = !radar.empty();
            Log(c, CABBIRD_CORE_LOG_LEVEL_V1_INFO,
                c.text.Format("patrol.log.finished", "Teleport patrol finished: map {0}, {1} stops, {2} special kibo",
                              std::array<std::string_view, 3>{world, stops, found}));
            PatrolHalt(c, true, completed
                                    ? c.text.Format("patrol.done", "Patrol finished: {0} stops, {1} special kibo found",
                                                    std::array<std::string_view, 2>{stops, found})
                                    : c.text.Text("patrol.stopped", "Teleport patrol stopped"));
            if (completed) RadarScan(c, m, Command{Kind::RadarScan, {}, false, 0, std::move(radar)});
            return;
        }
        }
        c.patrol_wait_since = {};
    } catch (const std::exception& error) {
        // Battles, loading screens and character switches make the player briefly unavailable.
        if (!WaitForPlayer(c, now, c.patrol_wait_since, error)) throw;
        c.local.patrol_message = c.local.message;
        c.patrol_until = now + std::chrono::seconds(1);
    }
}

void Execute(Context& c, const azur::Managed& m, const Command& command) {
    if (command.kind == Kind::PatrolStop) {
        PatrolStop(c, m);
        return;
    }
    // A dwell change applies from the next stop of a running patrol.
    if (command.kind == Kind::PatrolDwell) {
        c.patrol_dwell = std::chrono::duration_cast<Clock::duration>(std::chrono::duration<float>(command.interval));
        return;
    }
    if (Patrolling(c) && command.kind != Kind::ExploreStop && command.kind != Kind::RouteStop &&
        command.kind != Kind::CollectStop && command.kind != Kind::LoopStop)
        azur::Fail(c.text.Text("patrol.wait", "Wait for the teleport patrol to finish or stop it"));
    if (command.kind == Kind::ExploreStop) {
        ExplorationStop(c, m);
        ExplorationOutcome(c, true, c.text.Text("explore.stopped", "Exploration stopped"));
        return;
    }
    const bool stop = command.kind == Kind::Cancel || command.kind == Kind::RouteStop ||
                      command.kind == Kind::CollectStop || command.kind == Kind::LoopStop;
    azur::Require(stop || c.mover.WorldReady(m), "The world is not loaded yet");
    switch (command.kind) {
    case Kind::ExploreStop:
        return;
    case Kind::ExploreStart:
        ExplorationStart(c, m, command);
        return;
    case Kind::Cancel:
        c.ground.Cancel(m, c.hold);
        Report(c, true, c.text.Text("result.cancelled", "Pending ground teleport cancelled"));
        return;
    case Kind::Teleport:
    case Kind::Point: {
        if (c.ground.Bound()) c.ground.Cancel(m, c.hold);
        const auto player = c.mover.Controlled(m);
        const auto target = command.snap ? c.mover.SnapDestination(m, player, command.target) : command.target;
        c.mover.Place(m, player, target);
        if (command.kind == Kind::Point && command.scene != 0 && command.scene != c.mover.CurrentWorld(m))
            Report(c, true, c.text.Text("result.other_scene",
                                        "The point belongs to another map; only its coordinates were applied"));
        else
            Report(c, true, c.text.Format("result.teleported", "Teleported to {0}",
                                          std::array<std::string_view, 1>{Coordinates(target.x, target.y, target.z)}));
        return;
    }
    case Kind::RadarScan:
        RadarScan(c, m, command);
        return;
    case Kind::CollectNext:
        try { static_cast<void>(CollectNext(c, m, command)); }
        catch (const std::exception& error) {
            c.local.collect_ok = false;
            c.local.collect_message = error.what();
            throw;
        }
        return;
    case Kind::CollectAuto:
        c.collect_call = command.lua;
        c.collect_interval =
            std::chrono::duration_cast<Clock::duration>(std::chrono::duration<float>(command.interval));
        c.collect_wait_since = {};
        c.next_collect_step = {};
        c.local.collect_auto = true;
        return;
    case Kind::CollectStop:
        CollectHalt(c, c.text.Text("collect.stopped", "Automatic traversal stopped"));
        return;
    case Kind::LoopStart:
    case Kind::LoopStop:
        LoopCommand(c, m, command);
        return;
    case Kind::PatrolStart:
        PatrolStart(c, m, command);
        return;
    case Kind::PatrolStop:
    case Kind::PatrolDwell:
        return;
    case Kind::CollectReset:
        CollectReset(c, m);
        return;
    case Kind::AreaRefresh:
        AreaRefresh(c, m);
        return;
    case Kind::CollectProbe:
        CollectProbe(c, m);
        return;
    case Kind::RouteSet:
    case Kind::RouteNext:
    case Kind::RoutePrevious:
    case Kind::RouteAuto:
    case Kind::RouteStop:
        try { RouteCommand(c, m, command); }
        catch (const std::exception& error) {
            RouteHalt(c, error.what());
            throw;
        }
        return;
    case Kind::TaskFind:
    case Kind::TaskTeleport:
        try {
            if (command.kind == Kind::TaskFind) TaskFind(c, m);
            else TaskTeleport(c, m);
        } catch (const std::exception& error) {
            c.local.task_ok = false;
            c.local.task_message = error.what();
            throw;
        }
        return;
    case Kind::Ground:
    case Kind::GroundAt:
    case Kind::Map: {
        BindGround(c, m);
        if (c.ground.Active()) c.ground.Cancel(m, c.hold);
        azur::Vec3 target = command.target;
        float search = 200.f;
        const bool has_height = command.kind == Kind::GroundAt;
        if (command.kind == Kind::Map) {
            c.cursor.Bind(m);
            c.cursor.Resolve(m, c.mover, c.map_close.load(), target, search);
        }
        c.ground.Start(m, c.mover, c.hold, target, has_height, search);
        Report(c, true, c.ground.Active()
                            ? c.text.Text("result.waiting", "Waiting for the terrain to load")
                            : c.text.Format("result.teleported", "Teleported to {0}",
                                            std::array<std::string_view, 1>{Coordinates(target.x, target.y, target.z)}));
        return;
    }
    }
}

CabbirdStatusV1 CABBIRD_CALL Work(void* raw, const CabbirdIl2CppApiV1* api) noexcept {
    auto& c = *static_cast<Context*>(raw);
    try {
        if (!api || api->struct_size < sizeof(*api) || api->api_version != 1) return Status(CABBIRD_STATUS_V1_UNAVAILABLE);
        const azur::Runtime runtime(*api);
        const azur::Managed m(runtime);
        const auto now = Clock::now();
        if (!c.mover.Bound()) {
            if (now < c.next_bind) {
                c.work.clear();
                return Ok();
            }
            try {
                c.mover.Bind(m);
                c.bind_error.clear();
            } catch (const std::exception& error) {
                c.next_bind = now + std::chrono::seconds(1);
                if (c.bind_error != error.what()) {
                    c.bind_error = error.what();
                    Log(c, CABBIRD_CORE_LOG_LEVEL_V1_INFO, "azur.teleport metadata not ready: " + c.bind_error);
                }
                if (!c.work.empty()) {
                    const std::array<std::string_view, 1> args{c.bind_error};
                    Report(c, false, c.text.Format("result.not_ready", "Teleport is not ready: {0}", args));
                }
                c.work.clear();
                return Ok();
            }
        }
        for (const auto& command : c.work) {
            try { Execute(c, m, command); }
            catch (const std::exception& error) { Fail(c, "command", error); }
        }
        c.work.clear();
        if (c.ground.Active() || c.ground.Holding()) {
            const bool transferring = c.ground.Active();
            try {
                c.ground.Tick(m, c.mover, c.hold);
                if (transferring && !c.ground.Active())
                    Report(c, c.ground.Landed(), c.ground.Landed()
                                                     ? c.text.Text("result.landed", "Landed")
                                                     : c.text.Text("result.no_ground", "No ground was found; the teleport was released"));
            } catch (const std::exception& error) { Fail(c, "ground", error); }
        }
        try { ExplorationTick(c, m, now); }
        catch (const std::exception& error) {
            Fail(c, "exploration", error);
            try { ExplorationStop(c, m); } catch (...) {}
        }
        try { RouteTick(c, m, now); }
        catch (const std::exception& error) {
            Fail(c, "route", error);
            RouteHalt(c, error.what());
        }
        try { CollectTick(c, m, now); }
        catch (const std::exception& error) {
            Fail(c, "collect", error);
            CollectHalt(c, error.what());
        }
        try { AreaTick(c, m, now); }
        catch (const std::exception& error) { Fail(c, "area", error); }
        try { LoopTick(c, m, now); }
        catch (const std::exception& error) {
            Fail(c, "loop", error);
            LoopHalt(c, error.what());
        }
        try { PatrolTick(c, m, now); }
        catch (const std::exception& error) {
            Fail(c, "patrol", error);
            try { if (c.ground.Holding()) c.ground.SetNoRepatriation(m, c.mover, c.hold, false); } catch (...) {}
            PatrolHalt(c, false, error.what());
        }
        try { RadarPoll(c, m, now); }
        catch (const std::exception& error) {
            Fail(c, "radar", error);
            c.local.radar_message = error.what();
            try { RadarStop(c, m); } catch (...) {}
        }
        c.local.ground_active = c.ground.Active();
        if (now >= c.next_refresh) {
            c.next_refresh = now + std::chrono::milliseconds(250);
            try {
                const auto player = c.mover.Controlled(m);
                c.local.position = c.mover.Position(m, player);
                c.local.world = c.mover.CurrentWorld(m);
                c.local.has_position = true;
            } catch (const std::exception&) {
                c.local.has_position = false;
            }
        }
        return Ok();
    } catch (...) {
        c.work.clear();
        return Status(CABBIRD_STATUS_V1_FAILED);
    }
}

void PollHotkey(Context& c);

void CABBIRD_CALL Update(void* raw, double) noexcept {
    auto& c = *static_cast<Context*>(raw);
    try {
        c.hold.KeepSampled();
        c.hold.Maintain();
        {
            std::scoped_lock guard(c.lock);
            c.work.insert(c.work.end(), c.inbox.begin(), c.inbox.end());
            c.inbox.clear();
        }
        PollHotkey(c);
        const bool due = Clock::now() >= c.next_refresh;
        if (c.work.empty() && !c.ground.Active() && !c.ground.Holding() && !c.exploring && !c.radar_polling &&
            !c.local.route_auto && !c.route_verify && !c.local.collect_auto && !c.collect_verify &&
            !c.local.loop_running && !Patrolling(c) && !due)
            return;
        const auto status = c.il2cpp->with_runtime(c.il2cpp->user, Work, &c);
        if (!Succeeded(status)) c.local.has_position = false;
        ++c.local.version;
        std::scoped_lock guard(c.lock);
        c.status = c.local;
    } catch (...) {}
}

CabbirdStatusV1 CABBIRD_CALL CleanupWork(void* raw, const CabbirdIl2CppApiV1* api) noexcept {
    auto& c = *static_cast<Context*>(raw);
    try {
        if (!api || api->struct_size < sizeof(*api) || api->api_version != 1) return Status(CABBIRD_STATUS_V1_UNAVAILABLE);
        const azur::Runtime runtime(*api);
        const azur::Managed m(runtime);
        // Exploration runs inside the game's Lua VM and would outlive this plugin otherwise.
        if (c.exploring) ExplorationStop(c, m);
        if (c.radar_polling) RadarStop(c, m);
        // A patrol cannot wait for a ground transfer here: the player goes straight back to where it
        // started (same map only) before the hover is released.
        if (Patrolling(c)) {
            try {
                if (c.mover.WorldReady(m) && c.mover.CurrentWorld(m) == c.patrol_world)
                    c.mover.Place(m, c.mover.Controlled(m), c.patrol_home);
            } catch (...) {}
            PatrolHalt(c, true, {});
        }
        if (c.ground.Bound()) {
            if (c.ground.Holding()) c.ground.SetNoRepatriation(m, c.mover, c.hold, false);
            c.ground.Cancel(m, c.hold);
        }
        return Ok();
    } catch (...) { return Status(CABBIRD_STATUS_V1_FAILED); }
}

// Game-domain stop cleanup: stops exploration, restores CheckPlayerPos and releases the hold.
CabbirdStatusV1 CABBIRD_CALL Cleanup(void* raw) noexcept {
    auto& c = *static_cast<Context*>(raw);
    if (!c.ground.Active() && !c.ground.Holding() && !c.exploring && !c.radar_polling && !Patrolling(c)) {
        c.hold.Release();
        return Ok();
    }
    const auto status = c.il2cpp->with_runtime(c.il2cpp->user, CleanupWork, &c);
    c.hold.Release();
    return status;
}

// ---------------------------------------------------------------------------------------------
// Hotkey (Kibo hotkeys.cpp): physical key state polled with GetAsyncKeyState, an edge per press,
// and only while the game window itself is in the foreground. Cabbird's input service is not used:
// its UI-capture gate swallows keys whenever the standalone overlay window keeps ImGui focus.

bool Down(std::uint32_t vk) noexcept { return vk != 0 && (GetAsyncKeyState(static_cast<int>(vk)) & 0x8000) != 0; }

bool Modifier(std::uint32_t vk) noexcept {
    return vk == VK_SHIFT || vk == VK_CONTROL || vk == VK_MENU || (vk >= VK_LSHIFT && vk <= VK_RMENU) ||
           vk == VK_LWIN || vk == VK_RWIN || vk == VK_CAPITAL || vk == VK_NUMLOCK || vk == VK_SCROLL;
}

// Kibo Binding::Valid, plus the Insert/Delete keys Cabbird reserves for its own menu.
bool Bindable(std::uint32_t vk) noexcept {
    return vk > VK_MBUTTON && vk <= 254 && !Modifier(vk) && vk != VK_ESCAPE && vk != VK_DELETE && vk != VK_BACK &&
           vk != VK_INSERT;
}

bool GameWindowActive() noexcept {
    HWND foreground = GetForegroundWindow();
    if (!foreground) return false;
    DWORD process{};
    GetWindowThreadProcessId(foreground, &process);
    if (process != GetCurrentProcessId()) return false;
    HWND root = GetAncestor(foreground, GA_ROOT);
    wchar_t name[32]{};
    // The Unity player window; Cabbird's standalone overlay lives in the same process.
    return GetClassNameW(root ? root : foreground, name, 32) > 0 && std::wstring_view(name) == L"UnityWndClass";
}

bool NoModifiers() noexcept { return !Down(VK_CONTROL) && !Down(VK_SHIFT) && !Down(VK_MENU); }

bool Pressed(KeyEdge& edge, std::uint32_t key) noexcept {
    const bool down = Down(key);
    if (key != edge.seen) {  // A new binding never fires from a key that is already held.
        edge.seen = key;
        edge.was_down = down;
        return false;
    }
    const bool pressed = down && !edge.was_down;
    edge.was_down = down;
    return pressed;
}

void PollHotkey(Context& c) {
    const bool map = Pressed(c.map_edge, c.map_key.load(std::memory_order_acquire));
    const bool task = Pressed(c.task_edge, c.task_key.load(std::memory_order_acquire));
    if ((!map && !task) || c.capturing.load() != 0 || !GameWindowActive() || !NoModifiers()) return;
    if (map && c.map_enabled.load()) c.work.push_back({Kind::Map});
    if (task) c.work.push_back({Kind::TaskTeleport});
}

std::string KeyName(Context& c, std::uint32_t key) {
    if (key == 0) return c.text.Text("hotkey.unbound", "Unassigned");
    if ((key >= 'A' && key <= 'Z') || (key >= '0' && key <= '9')) return std::string(1, static_cast<char>(key));
    const UINT scan = MapVirtualKeyW(key, MAPVK_VK_TO_VSC_EX);
    const LONG parameter = static_cast<LONG>(((scan & 0xFFU) << 16U) | ((scan & 0xFF00U) ? (1U << 24U) : 0U));
    wchar_t name[64]{};
    if (GetKeyNameTextW(parameter, name, 64) > 0) {
        char bytes[256]{};
        if (WideCharToMultiByte(CP_UTF8, 0, name, -1, bytes, sizeof(bytes), nullptr, nullptr) > 1) return bytes;
    }
    return c.text.Format("hotkey.key", "Key {0}", std::array<std::string_view, 1>{std::to_string(key)});
}

// ---------------------------------------------------------------------------------------------
// Render domain

void Send(Context& c, Command command) { c.outbox.push_back(command); }

void Exchange(Context& c) {
    std::unique_lock guard(c.lock, std::try_to_lock);
    if (!guard) return;
    c.inbox.insert(c.inbox.end(), c.outbox.begin(), c.outbox.end());
    c.outbox.clear();
    if (c.status.version != c.shown.version) c.shown = c.status;
}

void DrawCoordinates(Context& c) {
    const auto* ui = c.ui;
    auto& s = c.settings;
    ui->input_double(ui->user, StringView(c.text.Text("settings.x", "X")), &s.x, 1.0, 10.0);
    ui->input_double(ui->user, StringView(c.text.Text("settings.y", "Y (up)")), &s.y, 1.0, 10.0);
    ui->input_double(ui->user, StringView(c.text.Text("settings.z", "Z")), &s.z, 1.0, 10.0);
    int snap = s.snap;
    ui->checkbox(ui->user, StringView(c.text.Text("settings.snap", "Snap to ground")), &snap);
    s.snap = snap ? 1 : 0;
    if (ui->button_enabled(ui->user, StringView(c.text.Text("action.use_current", "Use current position")), 0, 0,
                           c.shown.has_position)) {
        s.x = c.shown.position.x;
        s.y = c.shown.position.y;
        s.z = c.shown.position.z;
    }
    ui->same_line(ui->user, 0, -1);
    const azur::Vec3 target{static_cast<float>(s.x), static_cast<float>(s.y), static_cast<float>(s.z)};
    if (ui->button(ui->user, StringView(c.text.Text("action.teleport", "Teleport")), 0, 0))
        Send(c, {Kind::Teleport, target, s.snap != 0, 0});
    ui->same_line(ui->user, 0, -1);
    if (ui->button(ui->user, StringView(c.text.Text("action.ground", "Ground teleport (wait for terrain)")), 0, 0))
        Send(c, {Kind::Ground, target, false, 0});
}

void DrawPoints(Context& c) {
    const auto* ui = c.ui;
    auto& s = c.settings;
    ui->set_next_item_width(ui->user, 220);
    ui->input_text(ui->user, StringView(c.text.Text("points.name", "Name")), c.name_buffer.data(), c.name_buffer.size(), 0);
    ui->same_line(ui->user, 0, -1);
    const bool can_save = c.shown.has_position && c.name_buffer[0] != '\0' && s.points.size() < kMaximumPoints;
    if (ui->button_enabled(ui->user, StringView(c.text.Text("points.save", "Save current position")), 0, 0, can_save)) {
        const auto& p = c.shown.position;
        s.points.push_back({c.name_buffer.data(), p.x, p.y, p.z, c.shown.world});
        c.name_buffer.fill('\0');
    }
    if (s.points.empty()) {
        ui->text(ui->user, StringView(c.text.Text("points.empty", "No saved points")));
        return;
    }
    if (!ui->begin_table(ui->user, StringView("points"), 4, 0, 0, 0)) return;
    std::size_t remove = s.points.size();
    for (std::size_t i = 0; i < s.points.size(); ++i) {
        const auto& p = s.points[i];
        const auto suffix = "##" + std::to_string(i);
        ui->table_next_row(ui->user);
        ui->table_next_column(ui->user);
        ui->text(ui->user, StringView(p.name));
        ui->table_next_column(ui->user);
        ui->text(ui->user, StringView(Coordinates(p.x, p.y, p.z)));
        ui->table_next_column(ui->user);
        ui->text(ui->user, StringView(c.text.Format("points.map", "Map {0}", std::array<std::string_view, 1>{std::to_string(p.scene)})));
        ui->table_next_column(ui->user);
        if (ui->button(ui->user, StringView(c.text.Text("points.go", "Go") + suffix), 0, 0))
            Send(c, {Kind::Point, {static_cast<float>(p.x), static_cast<float>(p.y), static_cast<float>(p.z)}, false, p.scene});
        ui->same_line(ui->user, 0, -1);
        if (ui->button(ui->user, StringView(c.text.Text("points.delete", "Delete") + "##d" + std::to_string(i)), 0, 0))
            remove = i;
    }
    ui->end_table(ui->user);
    if (remove < s.points.size()) s.points.erase(s.points.begin() + static_cast<std::ptrdiff_t>(remove));
}

// "Hotkey: X" plus the rebind button. `other` is the other plugin hotkey: one key never drives both.
void DrawHotkey(Context& c, std::uint32_t& key, int target, std::uint32_t other) {
    const auto* ui = c.ui;
    ui->text(ui->user, StringView(c.text.Format("map.hotkey", "Hotkey: {0}", std::array<std::string_view, 1>{KeyName(c, key)})));
    if (c.capturing.load() == target) {
        // Kibo captures the next fresh physical press; held keys from the click are ignored.
        std::array<bool, 256> now{};
        for (std::uint32_t vk = 1; vk < now.size(); ++vk) now[vk] = Down(vk);
        for (std::uint32_t vk = VK_BACK; vk < now.size(); ++vk) {
            if (!now[vk] || c.capture_previous[vk] || Modifier(vk)) continue;
            if (vk == VK_ESCAPE) c.capturing.store(0);
            else if (vk == VK_BACK) { key = 0; c.capturing.store(0); }
            else if (Bindable(vk) && vk != other) { key = vk; c.capturing.store(0); }
            break;
        }
        c.capture_previous = now;
        ui->text(ui->user, StringView(c.text.Text("hotkey.capture", "Press a key (Esc cancels, Backspace clears)")));
    } else if (ui->button(ui->user, StringView(c.text.Text("hotkey.change", "Change hotkey") + "##hotkey" + std::to_string(target)), 0, 0)) {
        for (std::uint32_t vk = 1; vk < c.capture_previous.size(); ++vk) c.capture_previous[vk] = Down(vk);
        c.capturing.store(target);
    }
}

void DrawMap(Context& c) {
    const auto* ui = c.ui;
    auto& s = c.settings;
    int enabled = s.mapEnabled, close = s.mapClose;
    ui->checkbox(ui->user, StringView(c.text.Text("map.enabled", "Enable map cursor teleport")), &enabled);
    ui->checkbox(ui->user, StringView(c.text.Text("map.close", "Close the map after teleporting")), &close);
    s.mapEnabled = enabled ? 1 : 0;
    s.mapClose = close ? 1 : 0;
    DrawHotkey(c, s.mapKey, kCaptureMap, s.taskKey);
    ui->text_wrapped(ui->user, StringView(c.text.Text("map.hint", "Open the big map, point at the destination and press the hotkey")));
}

std::string StartCall(const Settings& s, bool waypoints_only) {
    const auto delay = std::to_string(s.expDelay);
    if (waypoints_only) return "return __kibo_exp.start(1,1,0,0,0," + delay + ")";
    return "return __kibo_exp.start(2," + std::to_string(s.expWaypoints) + "," + std::to_string(s.expOculus) + "," +
           std::to_string(s.expChests) + "," + std::to_string(s.expPuzzles) + "," + delay + "," +
           std::to_string(s.expBooks) + "," + std::to_string(s.expClaim) + ")";
}

std::string KindName(Context& c, std::uint32_t kind) {
    switch (kind) {
    case azur::kKiboWild: return c.text.Text("route.kind.wild", "wild");
    case azur::kKiboFixed: return c.text.Text("route.kind.fixed", "enemy");
    case azur::kKiboRandom: return c.text.Text("route.kind.random", "random enemy");
    default: return c.text.Text("route.kind.boss", "boss");
    }
}

std::string KiboName(const std::string& zh, const std::string& ja) {
    if (zh.empty()) return ja;
    if (ja.empty() || ja == zh) return zh;
    return zh + " " + ja;
}

std::array<std::string, 10> ElementNames(Context& c) {
    return {c.text.Text("element.0", "None"),  c.text.Text("element.1", "Fire"),  c.text.Text("element.2", "Wind"),
            c.text.Text("element.3", "Earth"), c.text.Text("element.4", "Wood"),  c.text.Text("element.5", "Ice"),
            c.text.Text("element.6", "Water"), c.text.Text("element.7", "Thunder"), c.text.Text("element.8", "Light"),
            c.text.Text("element.9", "Dark")};
}

bool Selectable(Context& c, const std::string& label, bool selected) {
    const auto* ui = c.ui;
    return ui->button_selected ? ui->button_selected(ui->user, StringView(label), 0, 0, selected, 1) != 0
                               : ui->button(ui->user, StringView(label), 0, 0) != 0;
}

void DrawRoute(Context& c) {
    const auto* ui = c.ui;
    auto& s = c.settings;
    const auto world = c.shown.world;
    const std::array<std::string, 3> modes{c.text.Text("route.mode.family", "By family"),
                                           c.text.Text("route.mode.element", "By element"),
                                           c.text.Text("route.mode.all", "Whole map")};
    for (int index = 0; index < 3; ++index) {
        if (index) ui->same_line(ui->user, 0, -1);
        if (Selectable(c, modes[static_cast<std::size_t>(index)], s.routeMode == index)) s.routeMode = index;
    }
    int wild = (s.routeKinds & azur::kKiboWild) != 0;
    int enemy = (s.routeKinds & (azur::kKiboFixed | azur::kKiboRandom)) != 0;
    int boss = (s.routeKinds & azur::kKiboBoss) != 0;
    ui->checkbox(ui->user, StringView(c.text.Text("route.kinds.wild", "Wild roaming")), &wild);
    ui->same_line(ui->user, 0, -1);
    ui->checkbox(ui->user, StringView(c.text.Text("route.kinds.enemy", "Enemy form")), &enemy);
    ui->same_line(ui->user, 0, -1);
    ui->checkbox(ui->user, StringView(c.text.Text("route.kinds.boss", "Bosses")), &boss);
    const int kinds = (wild ? azur::kKiboWild : 0) | (enemy ? azur::kKiboFixed | azur::kKiboRandom : 0) |
                      (boss ? azur::kKiboBoss : 0);
    if (kinds) s.routeKinds = kinds;  // keep at least one kind selected

    std::int32_t family = -1, element = -1;
    if (s.routeMode == 0) {
        int line = s.routeLine;
        ui->checkbox(ui->user, StringView(c.text.Text("route.line", "Whole evolution line (without leader forms and bosses)")),
                     &line);
        if ((line != 0) != (s.routeLine != 0)) s.routeFamily = -1;  // family and line numbers differ
        s.routeLine = line ? 1 : 0;
        if (c.families_world != world || c.families_kinds != s.routeKinds || c.families_line != s.routeLine) {
            c.families = c.catalog.Families(world, static_cast<std::uint32_t>(s.routeKinds), s.routeLine != 0);
            c.families_world = world;
            c.families_kinds = s.routeKinds;
            c.families_line = s.routeLine;
        }
        ui->set_next_item_width(ui->user, 220);
        ui->input_text(ui->user, StringView(c.text.Text("route.filter", "Search")), c.family_filter.data(),
                       c.family_filter.size(), 0);
        const std::string_view filter = c.family_filter.data();
        if (ui->begin_child(ui->user, StringView("route-families"), 0, 180, 0)) {
            for (const auto& row : c.families) {
                const auto name = KiboName(row.name_zh, row.name_ja);
                const auto label = "#" + std::to_string(row.family) + " " + name + "  (" + std::to_string(row.count) +
                                   ")##family" + std::to_string(row.family);
                if (!filter.empty() && name.find(filter) == std::string::npos &&
                    std::to_string(row.family).find(filter) == std::string::npos)
                    continue;
                if (Selectable(c, label, s.routeFamily == row.family)) s.routeFamily = row.family;
            }
        }
        ui->end_child(ui->user);
        family = s.routeFamily;
    } else if (s.routeMode == 1) {
        const auto names = ElementNames(c);
        for (int index = 0; index < 10; ++index) {
            if (index % 5 != 0) ui->same_line(ui->user, 0, -1);
            if (Selectable(c, names[static_cast<std::size_t>(index)] + "##element" + std::to_string(index),
                           s.routeElement == index))
                s.routeElement = index;
        }
        element = s.routeElement;
    }

    const bool usable = c.shown.has_position && (s.routeMode != 0 || family >= 0);
    const auto selected = usable ? c.catalog.Select(world, static_cast<std::uint32_t>(s.routeKinds), family, element,
                                                    s.routeLine != 0 && s.routeMode == 0)
                                 : std::vector<std::size_t>{};
    ui->text(ui->user, StringView(c.text.Format("route.matches", "{0} points on this map",
                                                std::array<std::string_view, 1>{std::to_string(selected.size())})));
    if (ui->button_enabled(ui->user, StringView(c.text.Text("route.plan", "Plan a route from here")), 0, 0,
                           !selected.empty())) {
        Command command{Kind::RouteSet};
        for (const auto index : c.catalog.Route(selected, c.shown.position)) {
            const auto& point = c.catalog.Points()[index];
            command.stops.push_back(
                {point.position, KiboName(point.name_zh, point.name_ja) + " (" + KindName(c, point.kind) + ")", point.species});
        }
        Send(c, std::move(command));
    }

    ui->separator(ui->user);
    const auto& shown = c.shown;
    if (shown.route_total > 0) {
        const auto stop = std::to_string(shown.route_position + 1), total = std::to_string(shown.route_total);
        const std::array<std::string_view, 3> args{stop, total, shown.route_label};
        ui->text_wrapped(ui->user, StringView(c.text.Format("route.progress", "Stop {0} / {1}  {2}", args)));
        if (ui->button_enabled(ui->user, StringView(c.text.Text("route.previous", "Previous")), 0, 0,
                               shown.route_position > 0 && !shown.route_auto))
            Send(c, {Kind::RoutePrevious});
        ui->same_line(ui->user, 0, -1);
        if (ui->button_enabled(ui->user, StringView(c.text.Text("route.next", "Next")), 0, 0, !shown.route_auto))
            Send(c, {Kind::RouteNext});
        ui->slider_float(ui->user, StringView(c.text.Text("route.interval", "Automatic interval (s)")),
                         &s.routeInterval, kMinimumRouteInterval, kMaximumRouteInterval);
        // Timed repeat: a new round from the first stop every N minutes (counted from round starts).
        int repeat = s.routeRepeat;
        ui->checkbox(ui->user, StringView(c.text.Text("route.repeat", "Repeat on a timer")), &repeat);
        s.routeRepeat = repeat ? 1 : 0;
        if (s.routeRepeat) {
            ui->same_line(ui->user, 0, -1);
            double minutes = s.routeRepeatMinutes;
            ui->set_next_item_width(ui->user, 140.0f);
            if (ui->input_double(ui->user, StringView(c.text.Text("route.repeat_minutes", "Every (minutes)")), &minutes,
                                 1.0, 10.0))
                s.routeRepeatMinutes = static_cast<float>(std::clamp(
                    std::round(minutes), static_cast<double>(kMinimumRepeatMinutes), static_cast<double>(kMaximumRepeatMinutes)));
        }
        if (shown.route_auto) {
            if (ui->button(ui->user, StringView(c.text.Text("route.auto_stop", "Stop automatic traversal")), 0, 0))
                Send(c, {Kind::RouteStop});
        } else if (ui->button(ui->user, StringView(c.text.Text("route.auto_start", "Start automatic traversal")), 0, 0)) {
            Command command{Kind::RouteAuto};
            command.interval = s.routeInterval;
            command.repeat = s.routeRepeat != 0;
            command.period = s.routeRepeatMinutes * 60.0f;
            Send(c, std::move(command));
        }
        if (shown.route_auto && shown.route_next_in >= 0) {
            const auto round = std::to_string(shown.route_round);
            const auto wait = std::to_string(shown.route_next_in / 60) + ":" +
                              (shown.route_next_in % 60 < 10 ? "0" : "") + std::to_string(shown.route_next_in % 60);
            ui->text_wrapped(ui->user, StringView(c.text.Format("route.repeat_wait", "Round {0} done; the next one starts in {1}",
                                                                std::array<std::string_view, 2>{round, wait})));
        } else if (shown.route_auto && shown.route_round > 0) {
            ui->text(ui->user, StringView(c.text.Format("route.repeat_round", "Round {0}",
                                                        std::array<std::string_view, 1>{std::to_string(shown.route_round)})));
        }
    }
    if (!shown.route_message.empty()) ui->text_wrapped(ui->user, StringView(shown.route_message));
}

void DrawTask(Context& c) {
    const auto* ui = c.ui;
    const bool ready = c.shown.has_position;
    if (ui->button_enabled(ui->user, StringView(c.text.Text("task.teleport", "Teleport to the traced task")), 0, 0, ready))
        Send(c, {Kind::TaskTeleport});
    ui->same_line(ui->user, 0, -1);
    if (ui->button_enabled(ui->user, StringView(c.text.Text("task.find", "Show the task position")), 0, 0, ready))
        Send(c, {Kind::TaskFind});
    DrawHotkey(c, c.settings.taskKey, kCaptureTask, c.settings.mapKey);
    if (!c.shown.task_message.empty())
        ui->text_wrapped(ui->user, StringView((c.shown.task_ok ? "" : "! ") + c.shown.task_message));
}

void DrawCollect(Context& c) {
    const auto* ui = c.ui;
    auto& s = c.settings;
    const std::array<std::string, 8> groups{
        c.text.Text("collect.group.all", "All"),          c.text.Text("collect.group.chests", "Chests"),
        c.text.Text("collect.group.puzzles", "Puzzles and oculi"), c.text.Text("collect.group.items", "Collectibles"),
        c.text.Text("collect.group.eggs", "Kibo eggs"),   c.text.Text("collect.group.enemies", "Enemies"),
        c.text.Text("collect.group.teleports", "Teleport points"),
        c.text.Text("collect.group.other", "Fishing / buff / nest")};
    for (int index = 0; index < 8; ++index) {
        if (index % 4 != 0) ui->same_line(ui->user, 0, -1);
        const auto& label = groups[static_cast<std::size_t>(index)];
        const bool clicked = ui->button_selected
                                 ? ui->button_selected(ui->user, StringView(label), 0, 0, s.collectGroup == index, 1) != 0
                                 : ui->button(ui->user, StringView(label), 0, 0) != 0;
        if (clicked) s.collectGroup = index;
    }
    if (s.collectGroup == 7 && c.shown.has_position) {
        // Probe once per map: which of the three types this client defines and how many are here.
        if (c.shown.points_world != c.shown.world && c.probe_requested_world != c.shown.world) {
            c.probe_requested_world = c.shown.world;
            Send(c, {Kind::CollectProbe});
        }
        if (c.shown.points_world == c.shown.world) {
            for (const auto& point : c.shown.points) {
                const auto name = point.type == "FishingPoint"    ? c.text.Text("collect.point.fishing", "Fishing points")
                                  : point.type == "WildBuffPoint" ? c.text.Text("collect.point.buff", "Wild buff points")
                                  : point.type == "NestCoopPoint" ? c.text.Text("collect.point.nest", "Co-op nests")
                                                                  : point.type;
                const auto line =
                    !point.defined
                        ? c.text.Format("collect.point.missing", "{0}: not in the current version",
                                        std::array<std::string_view, 1>{name})
                    : point.count == 0
                        ? c.text.Format("collect.point.none", "{0}: none on this map", std::array<std::string_view, 1>{name})
                        : c.text.Format("collect.point.count", "{0}: {1} on this map",
                                        std::array<std::string_view, 2>{name, std::to_string(point.count)});
                ui->text(ui->user, StringView(line));
            }
        }
    }
    int available = s.collectAvailable;
    ui->checkbox(ui->user, StringView(c.text.Text("collect.available", "Active, unfinished targets only")), &available);
    s.collectAvailable = available ? 1 : 0;
    ui->set_next_item_width(ui->user, 220);
    ui->input_text(ui->user, StringView(c.text.Text("collect.keyword", "Name or ID")), c.keyword_buffer.data(),
                   c.keyword_buffer.size(), 0);
    s.collectKeyword = c.keyword_buffer.data();
    if (ui->button_enabled(ui->user, StringView(c.text.Text("collect.next", "Teleport to the next target")), 0, 0,
                           c.shown.has_position))
        Send(c, {Kind::CollectNext, {}, false, 0,
                 "return __azur_collect.next(" + std::to_string(s.collectGroup) + "," +
                     (s.collectAvailable ? "true" : "false") + "," + LuaQuote(s.collectKeyword) + ")"});
    ui->same_line(ui->user, 0, -1);
    if (ui->button(ui->user, StringView(c.text.Text("collect.reset", "Reset visited targets")), 0, 0))
        Send(c, {Kind::CollectReset});
    ui->same_line(ui->user, 0, -1);
    if (ui->button_enabled(ui->user, StringView(c.text.Text("collect.area_refresh", "Refresh the area (mount toggle)")), 0, 0,
                           c.shown.has_position))
        Send(c, {Kind::AreaRefresh});
    ui->slider_float(ui->user, StringView(c.text.Text("collect.interval", "Automatic interval (s)")),
                     &s.collectInterval, kMinimumRouteInterval, kMaximumRouteInterval);
    if (c.shown.collect_auto) {
        if (ui->button(ui->user, StringView(c.text.Text("collect.auto_stop", "Stop automatic traversal")), 0, 0))
            Send(c, {Kind::CollectStop});
    } else if (ui->button_enabled(ui->user, StringView(c.text.Text("collect.auto_start", "Start automatic traversal")),
                                  0, 0, c.shown.has_position)) {
        // Traversal always skips completed and vanished targets, whatever the checkbox says.
        Command command{Kind::CollectAuto, {}, false, 0,
                        "return __azur_collect.next(" + std::to_string(s.collectGroup) + ",true," +
                            LuaQuote(s.collectKeyword) + ")"};
        command.interval = s.collectInterval;
        Send(c, std::move(command));
    }
    if (!c.shown.collect_message.empty())
        ui->text_wrapped(ui->user, StringView((c.shown.collect_ok ? "" : "! ") + c.shown.collect_message));
}

void DrawRadar(Context& c) {
    const auto* ui = c.ui;
    auto& s = c.settings;
    const std::array<std::string, 3> categories{c.text.Text("radar.eggs", "Wild kibo eggs"),
                                                c.text.Text("radar.special", "Shiny and variant kibo"),
                                                c.text.Text("radar.both", "Both")};
    for (int index = 1; index <= 3; ++index) {
        if (index > 1) ui->same_line(ui->user, 0, -1);
        const auto& label = categories[static_cast<std::size_t>(index - 1)];
        const bool clicked = ui->button_selected
                                 ? ui->button_selected(ui->user, StringView(label), 0, 0, s.radarCategory == index, 1) != 0
                                 : ui->button(ui->user, StringView(label), 0, 0) != 0;
        if (clicked) s.radarCategory = index;
    }
    int auto_tp = s.radarAutoTp;
    ui->checkbox(ui->user, StringView(c.text.Text("radar.auto_tp", "Teleport to the nearest result")), &auto_tp);
    s.radarAutoTp = auto_tp ? 1 : 0;
    const bool pending = c.shown.radar_pending;
    if (ui->button_enabled(ui->user, StringView(c.text.Text("radar.scan", "Search the whole map")), 0, 0,
                           c.shown.has_position && !pending))
        Send(c, {Kind::RadarScan, {}, false, 0,
                 "return __kibo_util.radarScan(" + std::to_string(s.radarCategory) + "," +
                     (s.radarAutoTp ? "true" : "false") + ")"});
    // Teleport patrol: far special kibo are only synced near the player, so visit every enemy-group
    // area first, then search. Wild eggs need no patrol (the server lists them map-wide).
    ui->separator(ui->user);
    ui->text_wrapped(ui->user, StringView(c.text.Text(
        "patrol.hint", "Far shiny and variant kibo are only synced near your character. The patrol teleports "
                       "through every enemy area of the map, hovering above each, then returns you to where you "
                       "started and searches")));
    // Exact entry with -/+ steps of 0.1 s (Ctrl: 1 s); also adjustable while a patrol runs, from its
    // next stop on.
    double dwell = s.patrolDwell;
    ui->set_next_item_width(ui->user, 160.0f);
    if (ui->input_double(ui->user, StringView(c.text.Text("patrol.dwell", "Wait at each stop (s)")), &dwell, 0.1, 1.0)) {
        dwell = std::clamp(dwell, static_cast<double>(kMinimumPatrolDwell), static_cast<double>(kMaximumPatrolDwell));
        s.patrolDwell = static_cast<float>(std::round(dwell * 10.0) / 10.0);
        if (c.shown.patrol_running) {
            Command command{Kind::PatrolDwell};
            command.interval = s.patrolDwell;
            Send(c, std::move(command));
        }
    }
    ui->same_line(ui->user, 0, -1);
    ui->text(ui->user, StringView(c.text.Format("patrol.dwell_range", "{0}-{1} s",
                                                std::array<std::string_view, 2>{Number(kMinimumPatrolDwell, 1),
                                                                                Number(kMaximumPatrolDwell, 0)})));
    const auto& shown = c.shown;
    if (!shown.patrol_running) {
        if (ui->button_enabled(ui->user, StringView(c.text.Text("patrol.start", "Patrol the map, then search")), 0, 0,
                               shown.has_position && !pending && !shown.route_auto && !shown.collect_auto &&
                                   !shown.loop_running && !shown.exploration.running && !shown.ground_active &&
                                   s.radarCategory != 1)) {
            Command command{Kind::PatrolStart, {}, false, 0,
                            "return __kibo_util.radarScan(" + std::to_string(s.radarCategory) + "," +
                                (s.radarAutoTp ? "true" : "false") + ")"};
            command.interval = s.patrolDwell;
            Send(c, std::move(command));
        }
    } else {
        if (ui->button(ui->user, StringView(c.text.Text("patrol.stop", "Stop the patrol")), 0, 0))
            Send(c, {Kind::PatrolStop});
        ui->same_line(ui->user, 0, -1);
        const auto done = std::to_string(shown.patrol_done), total = std::to_string(shown.patrol_total),
                   found = std::to_string(shown.patrol_found);
        ui->text(ui->user, StringView(c.text.Format("patrol.progress", "Stop {0} / {1}, special kibo found: {2}",
                                                    std::array<std::string_view, 3>{done, total, found})));
    }
    if (!shown.patrol_message.empty())
        ui->text_wrapped(ui->user, StringView((shown.patrol_ok ? "" : "! ") + shown.patrol_message));
    if (!c.shown.radar_message.empty()) ui->text_wrapped(ui->user, StringView(c.shown.radar_message));
    const auto& items = c.shown.radar_items;
    if (items.empty() || !ui->begin_table(ui->user, StringView("radar"), 3, 0, 0, 0)) return;
    for (std::size_t i = 0; i < items.size(); ++i) {
        const auto& item = items[i];
        ui->table_next_row(ui->user);
        ui->table_next_column(ui->user);
        ui->text(ui->user, StringView(item.label));
        ui->table_next_column(ui->user);
        ui->text(ui->user, StringView(c.text.Format("radar.distance", "{0} m",
                                                    std::array<std::string_view, 1>{Number(item.distance, 0)})));
        ui->table_next_column(ui->user);
        if (ui->button(ui->user, StringView(c.text.Text("points.go", "Go") + "##radar" + std::to_string(i)), 0, 0))
            Send(c, {Kind::GroundAt, item.position});
    }
    ui->end_table(ui->user);
}

void DrawLoop(Context& c) {
    const auto* ui = c.ui;
    auto& s = c.settings;
    const bool running = c.shown.loop_running;
    ui->input_double(ui->user, StringView(c.text.Text("settings.x", "X") + "##loop"), &c.loop_x, 1.0, 10.0);
    ui->input_double(ui->user, StringView(c.text.Text("settings.y", "Y (up)") + "##loop"), &c.loop_y, 1.0, 10.0);
    ui->input_double(ui->user, StringView(c.text.Text("settings.z", "Z") + "##loop"), &c.loop_z, 1.0, 10.0);
    const bool room = s.loopPoints.size() < kMaximumPoints;
    if (ui->button_enabled(ui->user, StringView(c.text.Text("loop.add", "Add coordinate")), 0, 0, room))
        s.loopPoints.push_back({c.loop_x, c.loop_y, c.loop_z});
    ui->same_line(ui->user, 0, -1);
    if (ui->button_enabled(ui->user, StringView(c.text.Text("loop.add_current", "Add current position")), 0, 0,
                           room && c.shown.has_position)) {
        const auto& p = c.shown.position;
        s.loopPoints.push_back({p.x, p.y, p.z});
    }
    ui->same_line(ui->user, 0, -1);
    if (ui->button_enabled(ui->user, StringView(c.text.Text("loop.clear", "Clear")), 0, 0,
                           !running && !s.loopPoints.empty()))
        s.loopPoints.clear();

    if (s.loopPoints.empty()) {
        ui->text(ui->user, StringView(c.text.Text("loop.empty", "No coordinates yet")));
    } else if (ui->begin_table(ui->user, StringView("loop"), 3, 0, 0, 0)) {
        std::size_t remove = s.loopPoints.size();
        for (std::size_t i = 0; i < s.loopPoints.size(); ++i) {
            const auto& p = s.loopPoints[i];
            const bool current = running && static_cast<int>(i) == c.shown.loop_position;
            ui->table_next_row(ui->user);
            ui->table_next_column(ui->user);
            ui->text(ui->user, StringView((current ? "> " : "") + std::to_string(i + 1)));
            ui->table_next_column(ui->user);
            ui->text(ui->user, StringView(Coordinates(p.x, p.y, p.z)));
            ui->table_next_column(ui->user);
            if (ui->button(ui->user, StringView(c.text.Text("points.go", "Go") + "##loopgo" + std::to_string(i)), 0, 0))
                Send(c, {Kind::GroundAt, {static_cast<float>(p.x), static_cast<float>(p.y), static_cast<float>(p.z)}});
            ui->same_line(ui->user, 0, -1);
            if (ui->button_enabled(ui->user, StringView(c.text.Text("points.delete", "Delete") + "##loopdel" + std::to_string(i)),
                                   0, 0, !running))
                remove = i;
        }
        ui->end_table(ui->user);
        if (remove < s.loopPoints.size()) s.loopPoints.erase(s.loopPoints.begin() + static_cast<std::ptrdiff_t>(remove));
    }

    ui->separator(ui->user);
    ui->slider_float(ui->user, StringView(c.text.Text("loop.interval", "Interval (s)")), &s.loopInterval,
                     kMinimumLoopInterval, kMaximumLoopInterval);
    int repeat = s.loopRepeat;
    ui->checkbox(ui->user, StringView(c.text.Text("loop.repeat", "Start over after the last coordinate")), &repeat);
    s.loopRepeat = repeat ? 1 : 0;
    if (running) {
        const auto position = std::to_string(c.shown.loop_position + 1), total = std::to_string(c.shown.loop_total);
        const std::array<std::string_view, 2> args{position, total};
        ui->text(ui->user, StringView(c.text.Format("loop.progress", "Coordinate {0} / {1}", args)));
        if (ui->button(ui->user, StringView(c.text.Text("loop.stop", "Stop")), 0, 0)) Send(c, {Kind::LoopStop});
    } else if (ui->button_enabled(ui->user, StringView(c.text.Text("loop.start", "Start")), 0, 0,
                                  c.shown.has_position && !s.loopPoints.empty())) {
        Command command{Kind::LoopStart};
        for (const auto& p : s.loopPoints)
            command.stops.push_back({{static_cast<float>(p.x), static_cast<float>(p.y), static_cast<float>(p.z)}, {}});
        command.interval = s.loopInterval;
        command.repeat = s.loopRepeat != 0;
        Send(c, std::move(command));
    }
    if (!c.shown.loop_message.empty()) ui->text_wrapped(ui->user, StringView(c.shown.loop_message));
}

void DrawExploration(Context& c) {
    const auto* ui = c.ui;
    auto& s = c.settings;
    const auto& e = c.shown.exploration;
    if (e.running) {
        const std::array<std::string, 3> phases{c.text.Text("explore.phase.waypoints", "Teleport points"),
                                                     c.text.Text("explore.phase.items", "Chests and oculi"),
                                                     c.text.Text("explore.phase.puzzles", "Puzzles")};
        const auto phase = e.phase >= 1 && e.phase <= 3 ? std::string(phases[static_cast<std::size_t>(e.phase - 1)])
                                                        : std::string("-");
        const auto done = std::to_string(e.done), skipped = std::to_string(e.skipped), total = std::to_string(e.total);
        const std::array<std::string_view, 4> args{phase, done, skipped, total};
        ui->text(ui->user, StringView(c.text.Format("explore.progress", "{0}: {1} done, {2} skipped, {3} total", args)));
        if (!e.detail.empty()) ui->text_wrapped(ui->user, StringView(e.detail));
        if (ui->button(ui->user, StringView(c.text.Text("explore.stop", "Stop exploration")), 0, 0))
            Send(c, {Kind::ExploreStop});
        return;
    }
    if (!c.shown.exploration_result.empty()) {
        ui->text_wrapped(ui->user, StringView((c.shown.exploration_ok ? "" : "! ") + c.shown.exploration_result));
        ui->separator(ui->user);
    }
    const auto toggle = [&](const std::string& label, int& value) {
        int current = value;
        ui->checkbox(ui->user, StringView(label), &current);
        value = current ? 1 : 0;
    };
    toggle(c.text.Text("explore.waypoints", "Teleport points"), s.expWaypoints);
    toggle(c.text.Text("explore.oculus", "Oculi"), s.expOculus);
    toggle(c.text.Text("explore.chests", "Chests"), s.expChests);
    toggle(c.text.Text("explore.puzzles", "Puzzles"), s.expPuzzles);
    toggle(c.text.Text("explore.books", "Books and voices"), s.expBooks);
    toggle(c.text.Text("explore.claim", "Claim exploration rewards when finished"), s.expClaim);
    ui->slider_float(ui->user, StringView(c.text.Text("explore.delay", "Delay between targets (s)")), &s.expDelay,
                     kMinimumStepDelay, kMaximumStepDelay);
    const bool ready = c.shown.has_position;
    if (ui->button_enabled(ui->user, StringView(c.text.Text("explore.start", "Start exploration")), 0, 0, ready))
        Send(c, {Kind::ExploreStart, {}, false, 0, StartCall(s, false)});
    ui->same_line(ui->user, 0, -1);
    if (ui->button_enabled(ui->user, StringView(c.text.Text("explore.waypoints_only", "Unlock teleport points only")), 0, 0,
                           ready))
        Send(c, {Kind::ExploreStart, {}, false, 0, StartCall(s, true)});
}

void DrawContent(Context& c) {
    const auto* ui = c.ui;
    if (c.shown.has_position) {
        const auto& p = c.shown.position;
        const auto coordinates = Coordinates(p.x, p.y, p.z), world = std::to_string(c.shown.world);
        const std::array<std::string_view, 2> args{coordinates, world};
        ui->text(ui->user, StringView(c.text.Format("status.position", "Position: {0}  Map {1}", args)));
    } else {
        ui->text(ui->user, StringView(c.text.Text("status.no_player", "No controlled player")));
    }
    if (c.shown.ground_active) {
        ui->same_line(ui->user, 0, -1);
        if (ui->button(ui->user, StringView(c.text.Text("action.cancel", "Cancel")), 0, 0)) Send(c, {Kind::Cancel});
    }
    if (!c.shown.message.empty()) ui->text_wrapped(ui->user, StringView((c.shown.ok ? "" : "! ") + c.shown.message));
    ui->separator(ui->user);
    if (ui->begin_tab_bar(ui->user, StringView("teleport-tabs"), 0)) {
        if (ui->begin_tab_item(ui->user, StringView(c.text.Text("tab.coordinates", "Coordinates")), nullptr, 0, 1)) {
            DrawCoordinates(c);
            ui->end_tab_item(ui->user);
        }
        if (ui->begin_tab_item(ui->user, StringView(c.text.Text("tab.points", "Saved points")), nullptr, 0, 1)) {
            DrawPoints(c);
            ui->end_tab_item(ui->user);
        }
        if (ui->begin_tab_item(ui->user, StringView(c.text.Text("tab.loop", "Coordinate loop")), nullptr, 0, 1)) {
            DrawLoop(c);
            ui->end_tab_item(ui->user);
        }
        if (ui->begin_tab_item(ui->user, StringView(c.text.Text("tab.map", "Map")), nullptr, 0, 1)) {
            DrawMap(c);
            ui->end_tab_item(ui->user);
        }
        if (ui->begin_tab_item(ui->user, StringView(c.text.Text("tab.exploration", "Auto exploration")), nullptr, 0, 1)) {
            DrawExploration(c);
            ui->end_tab_item(ui->user);
        }
        if (ui->begin_tab_item(ui->user, StringView(c.text.Text("tab.task", "Task")), nullptr, 0, 1)) {
            DrawTask(c);
            ui->end_tab_item(ui->user);
        }
        if (ui->begin_tab_item(ui->user, StringView(c.text.Text("tab.collect", "Collection targets")), nullptr, 0, 1)) {
            DrawCollect(c);
            ui->end_tab_item(ui->user);
        }
        if (ui->begin_tab_item(ui->user, StringView(c.text.Text("tab.route", "Kibo route")), nullptr, 0, 1)) {
            DrawRoute(c);
            ui->end_tab_item(ui->user);
        }
        if (ui->begin_tab_item(ui->user, StringView(c.text.Text("tab.radar", "Radar")), nullptr, 0, 1)) {
            DrawRadar(c);
            ui->end_tab_item(ui->user);
        }
        ui->end_tab_bar(ui->user);
    }
}

void CABBIRD_CALL Draw(void* raw, const CabbirdUiServiceV1*) noexcept {
    auto& c = *static_cast<Context*>(raw);
    try {
        Exchange(c);
        CabbirdWindowStateV1 state{sizeof(state)};
        if (!c.window.id || !Succeeded(c.windows->state(c.windows->user, c.window, &state)) || !state.open) return;
        std::int32_t visible{};
        if (!Succeeded(c.windows->begin(c.windows->user, c.window, 0, &visible))) return;
        struct EndWindow {
            Context& c;
            ~EndWindow() { static_cast<void>(c.windows->end(c.windows->user, c.window)); }
        } end{c};
        if (!visible) return;
        const auto before = c.settings;
        DrawContent(c);
        if (c.settings == before) return;
        if (!Valid(c.settings)) {
            c.settings = before;
            return;
        }
        c.map_key.store(c.settings.mapKey, std::memory_order_release);
        c.task_key.store(c.settings.taskKey, std::memory_order_release);
        c.map_enabled.store(c.settings.mapEnabled != 0);
        c.map_close.store(c.settings.mapClose != 0);
        if (!c.config.Queue(Json(c.settings)))
            Log(c, CABBIRD_CORE_LOG_LEVEL_V1_WARNING, "azur.teleport settings could not be queued for saving");
    } catch (...) {}
}

// ---------------------------------------------------------------------------------------------
// Lifecycle

CabbirdStatusV1 CABBIRD_CALL Load(const CabbirdHostApiV1* host, void** output) noexcept {
    if (!host || !output) return Status(CABBIRD_STATUS_V1_INVALID_ARGUMENT);
    *output = nullptr;
    try {
        auto c = std::make_unique<Context>(host);
        c->core = Query<CabbirdCoreServiceV1>(host, CABBIRD_CORE_SERVICE_V1_ID);
        c->ui = Query<CabbirdUiServiceV1>(host, CABBIRD_UI_SERVICE_V1_ID);
        c->il2cpp = Query<CabbirdIl2CppServiceV1>(host, CABBIRD_IL2CPP_SERVICE_V1_ID);
        c->windows = Query<CabbirdWindowServiceV1>(host, CABBIRD_WINDOW_SERVICE_V1_ID);
        c->lifecycle = Query<CabbirdGameLifecycleServiceV1>(host, CABBIRD_GAME_LIFECYCLE_SERVICE_V1_ID);
        c->hold.player = Query<CabbirdUnityPlayerServiceV1>(host, CABBIRD_UNITY_PLAYER_SERVICE_V1_ID);
        c->hold.motion = Query<CabbirdUnityPlayerMotionServiceV1>(host, CABBIRD_UNITY_PLAYER_MOTION_SERVICE_V1_ID);
        const auto* ui = c->ui;
        if (!ui || !ui->text || !ui->text_wrapped || !ui->button || !ui->button_enabled || !ui->checkbox ||
            !ui->input_double || !ui->input_text || !ui->same_line || !ui->separator || !ui->begin_table ||
            !ui->table_next_row || !ui->table_next_column || !ui->end_table || !ui->begin_tab_bar ||
            !ui->begin_tab_item || !ui->end_tab_item || !ui->end_tab_bar || !ui->set_next_item_width ||
            !c->il2cpp || !c->il2cpp->with_runtime || !c->windows || !c->windows->register_window ||
            !c->windows->release_window || !c->windows->state || !c->windows->begin || !c->windows->end ||
            !c->lifecycle || !c->lifecycle->register_stop_cleanup || !c->lifecycle->unregister_stop_cleanup ||
            !c->hold.player || !c->hold.player->snapshot || !c->hold.motion || !c->hold.motion->acquire ||
            !c->hold.motion->release)
            return Status(CABBIRD_STATUS_V1_UNAVAILABLE);

        if (auto profile = LoadProfile(Host(host), "compatibility.profile.json",
                                       {"ap", "GameAssembly.dll", "il2cpp", kContract})) {
            try {
                c->collision_mask = static_cast<std::int32_t>(profile.value().Value("collisionMask", 0x7fffffff));
            } catch (const std::exception& error) {
                Log(*c, CABBIRD_CORE_LOG_LEVEL_V1_WARNING, std::string("azur.teleport profile: ") + error.what());
            }
        } else {
            Log(*c, CABBIRD_CORE_LOG_LEVEL_V1_WARNING, "azur.teleport profile unavailable: " + profile.error());
        }

        const auto status = c->config.Bind(host, "teleport-settings", Schema());
        if (!Succeeded(status)) return status;
        try {
            if (const auto json = c->config.Read()) {
                auto loaded = json->get<Settings>();
                if (Valid(loaded)) c->settings = std::move(loaded);
            }
        } catch (...) {}
        if (c->settings.mapKey != 0 && !Bindable(c->settings.mapKey)) c->settings.mapKey = 'T';
        c->map_key.store(c->settings.mapKey);
        if (c->settings.taskKey != 0 && (!Bindable(c->settings.taskKey) || c->settings.taskKey == c->settings.mapKey))
            c->settings.taskKey = 0;
        c->task_key.store(c->settings.taskKey);
        std::memcpy(c->keyword_buffer.data(), c->settings.collectKeyword.data(),
                    std::min(c->settings.collectKeyword.size(), c->keyword_buffer.size() - 1));
        c->map_enabled.store(c->settings.mapEnabled != 0);
        c->map_close.store(c->settings.mapClose != 0);
        c->title = c->text.Text("window.title", "SS_Teleport");
        if (!c->catalog.Load()) Log(*c, CABBIRD_CORE_LOG_LEVEL_V1_WARNING, "azur.teleport kibo point table is empty");
        const auto cleanup = c->lifecycle->register_stop_cleanup(c->lifecycle->user, Cleanup, c.get(), &c->cleanup);
        if (!Succeeded(cleanup)) return cleanup;
        *output = c.release();
        return Ok();
    } catch (...) { return Status(CABBIRD_STATUS_V1_FAILED); }
}

CabbirdStatusV1 CABBIRD_CALL Start(void* raw) noexcept {
    try {
        auto& c = *static_cast<Context*>(raw);
        CabbirdWindowSpecV1 spec{};
        spec.struct_size = sizeof(spec);
        spec.id = StringView("azur-teleport");
        spec.title = StringView(c.title);
        spec.initial_width = 560;
        spec.initial_height = 420;
        spec.minimum_width = 320;
        spec.minimum_height = 200;
        spec.maximum_width = 8192;
        spec.maximum_height = 8192;
        spec.default_open = 1;
        return c.windows->register_window(c.windows->user, &spec, &c.window);
    } catch (...) { return Status(CABBIRD_STATUS_V1_FAILED); }
}

CabbirdStatusV1 CABBIRD_CALL Stop(void* raw, std::uint32_t) noexcept {
    try {
        auto& c = *static_cast<Context*>(raw);
        auto result = c.config.Stop() ? Ok() : Status(CABBIRD_STATUS_V1_FAILED);
        c.hold.Release();
        if (c.window.id) {
            const auto status = c.windows->release_window(c.windows->user, c.window);
            if (Succeeded(status) || status.code == CABBIRD_STATUS_V1_NOT_FOUND) c.window = {};
            else if (Succeeded(result)) result = status;
        }
        if (c.cleanup.id) {
            const auto status = c.lifecycle->unregister_stop_cleanup(c.lifecycle->user, c.cleanup);
            if (Succeeded(status) || status.code == CABBIRD_STATUS_V1_NOT_FOUND) c.cleanup = {};
            else if (Succeeded(result)) result = status;
        }
        return result;
    } catch (...) { return Status(CABBIRD_STATUS_V1_FAILED); }
}

void CABBIRD_CALL Unload(void* raw) noexcept {
    try { delete static_cast<Context*>(raw); } catch (...) {}
}
}  // namespace

CABBIRD_SDK_EXPORT CabbirdStatusV1 CABBIRD_CALL CabbirdPluginEntryV1(CabbirdPluginDescriptorV1* d) {
    if (!d || d->struct_size < sizeof(*d) || d->api_major != CABBIRD_PLUGIN_API_V1_MAJOR)
        return {CABBIRD_STATUS_V1_INVALID_ARGUMENT, 0, {}};
    *d = {sizeof(*d), CABBIRD_PLUGIN_API_V1_MAJOR, CABBIRD_PLUGIN_API_V1_MINOR,
          StringView("azur.teleport"), StringView("SS_Teleport"), StringView("Azur"), StringView("0.2.15"),
          Load, Start, Stop, Unload, Update, Draw};
    return Ok();
}
