// Azur Farm: traversal plugins stitched from azur.teleport, Kibo pickup.lua and Kibo aura.lua.
// One source, built twice (the including plugin.cpp defines the variant):
//   * AZUR_FARM_COLLECT (azur.auto-collect): ground teleport from one collection target to the next
//     (collect.lua: chests, collectibles, kibo eggs, oculi and puzzles), range pickup around the
//     player (pickup.lua: items, eggs, chests, oculi; breakables optional) and the kill aura
//   * AZUR_FARM_ROUTE (azur.kibo-route): ground teleport along the kibo spawn points of the embedded
//     catalog (by family, evolution line, element or the whole map) with the kill aura; a stop is left
//     as soon as no live kibo is near it
// Each stop: teleport and land, settle, then stay until the target is gone (collect.lua present /
// alive) or the stay time ends. The aura and the pickup run on their own intervals while traversing
// (optionally also while stopped).
#include "azur/kibo_points.hpp"
#include "azur/lua_bridge.hpp"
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
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <ctime>
#include <deque>
#include <memory>
#include <mutex>
#include <span>
#include <string>
#include <string_view>
#include <system_error>
#include <vector>

#if defined(AZUR_FARM_COLLECT) == defined(AZUR_FARM_ROUTE)
#error "Define exactly one of AZUR_FARM_COLLECT and AZUR_FARM_ROUTE"
#endif

namespace {
using namespace cabbird::sdk;
using namespace cabbird::plugins;
using Clock = std::chrono::steady_clock;
using namespace std::chrono_literals;

#if defined(AZUR_FARM_COLLECT)
constexpr bool kCollect = true;
constexpr std::string_view kId = "azur.auto-collect", kName = "SS_AutoCollect", kVersion = "0.2.1";
constexpr std::string_view kContract = "azur.auto-collect.v1", kConfigId = "auto-collect-settings";
constexpr std::string_view kWindowId = "azur-auto-collect", kLogTag = "azur.auto-collect";
#else
constexpr bool kCollect = false;
constexpr std::string_view kId = "azur.kibo-route", kName = "SS_KiboRoute", kVersion = "0.2.1";
constexpr std::string_view kContract = "azur.kibo-route.v1", kConfigId = "kibo-route-settings";
constexpr std::string_view kWindowId = "azur-kibo-route", kLogTag = "azur.kibo-route";
#endif

constexpr std::size_t kNameCapacity = 64;
constexpr std::size_t kLogLines = 80;
constexpr float kKiboRadius = 30.f;  // spawn points are where a kibo appears; it roams around them

// collect.lua groups offered here (group number = bit index of collectGroups).
constexpr int kGroupChests = 1, kGroupPuzzles = 2, kGroupItems = 3, kGroupEggs = 4;
constexpr int kAllGroups = (1 << kGroupChests) | (1 << kGroupPuzzles) | (1 << kGroupItems) | (1 << kGroupEggs);

// ---------------------------------------------------------------------------------------------
// Settings (one set for both variants; each uses its own part)

struct Range2 {
    float low, high;
};
constexpr Range2 kStay{1.5f, 120.f}, kSettle{0.5f, 10.f}, kRepeat{1.f, 1440.f};
constexpr Range2 kAuraRadius{1.f, 200.f}, kAuraInterval{0.2f, 2.f};
constexpr Range2 kPickRange{3.f, 70.f}, kPickInterval{0.1f, 3.f};

struct Settings {
    // Collection traversal.
    int collectGroups{kAllGroups};
    std::string keyword;
    // Kibo route.
    int routeMode{0};  // 0 by family, 1 by element, 2 every point on the map
    int routeFamily{-1};
    int routeElement{1};
    int routeKinds{0xF};
    int routeLine{0};
    int routeRepeat{0};
    float routeRepeatMinutes{10.f};
    // Every stop.
    float stay{kCollect ? 6.f : 15.f};  // most seconds at one stop
    float settle{1.5f};                 // seconds after landing before the first check
    // Range pickup (collect variant).
    int pick{1};
    float pickRange{10.f};
    float pickInterval{0.5f};
    int pickMaxSends{3};
    int pickItems{1}, pickChests{1}, pickOculus{1}, pickBreakable{0};
    int pickIdle{0};
    // Kill aura.
    int aura{1};
    float auraRadius{25.f};
    int auraTargets{8};
    int auraHits{24};  // most hits on one target per pass (stops once it is dead)
    float auraInterval{0.6f};
    int auraFlash{0}, auraColorful{0};
    int auraIdle{0};
    bool operator==(const Settings&) const = default;
};
NLOHMANN_DEFINE_TYPE_NON_INTRUSIVE_WITH_DEFAULT(Settings, collectGroups, keyword, routeMode, routeFamily, routeElement,
                                                routeKinds, routeLine, routeRepeat, routeRepeatMinutes, stay, settle,
                                                pick, pickRange, pickInterval, pickMaxSends, pickItems, pickChests,
                                                pickOculus, pickBreakable, pickIdle, aura, auraRadius, auraTargets,
                                                auraInterval, auraFlash, auraColorful, auraIdle, auraHits)

Json IntegerSchema(std::int64_t low, std::int64_t high) {
    return {{"type", "integer"}, {"minimum", low}, {"maximum", high}};
}
Json RangeSchema(Range2 range) { return NumberSchema(range.low, range.high); }

Json Schema() {
    return ObjectSchema({{"collectGroups", IntegerSchema(0, kAllGroups)},
                         {"keyword", {{"type", "string"}, {"maxLength", kNameCapacity - 1}}},
                         {"routeMode", IntegerSchema(0, 2)}, {"routeFamily", IntegerSchema(-1, 100000)},
                         {"routeElement", IntegerSchema(0, 9)}, {"routeKinds", IntegerSchema(1, 15)},
                         {"routeLine", ToggleSchema()}, {"routeRepeat", ToggleSchema()},
                         {"routeRepeatMinutes", RangeSchema(kRepeat)}, {"stay", RangeSchema(kStay)}, {"settle", RangeSchema(kSettle)},
                         {"pick", ToggleSchema()}, {"pickRange", RangeSchema(kPickRange)},
                         {"pickInterval", RangeSchema(kPickInterval)}, {"pickMaxSends", IntegerSchema(1, 8)},
                         {"pickItems", ToggleSchema()}, {"pickChests", ToggleSchema()}, {"pickOculus", ToggleSchema()},
                         {"pickBreakable", ToggleSchema()}, {"pickIdle", ToggleSchema()}, {"aura", ToggleSchema()},
                         {"auraRadius", RangeSchema(kAuraRadius)}, {"auraTargets", IntegerSchema(1, 20)},
                         {"auraInterval", RangeSchema(kAuraInterval)}, {"auraFlash", ToggleSchema()},
                         {"auraColorful", ToggleSchema()}, {"auraIdle", ToggleSchema()},
                         {"auraHits", IntegerSchema(1, 64)}});
}

bool In(float value, Range2 range) { return Range(value, range.low, range.high); }

bool Valid(const Settings& s) {
    return s.collectGroups >= 0 && s.collectGroups <= kAllGroups && (s.collectGroups & ~kAllGroups) == 0 &&
           s.keyword.size() < kNameCapacity && s.routeMode >= 0 && s.routeMode <= 2 && s.routeFamily >= -1 &&
           s.routeFamily <= 100000 && s.routeElement >= 0 && s.routeElement <= 9 && s.routeKinds >= 1 &&
           s.routeKinds <= 15 && Toggle(s.routeLine) && Toggle(s.routeRepeat) && In(s.routeRepeatMinutes, kRepeat) &&
           In(s.stay, kStay) && In(s.settle, kSettle) && Toggle(s.pick) && In(s.pickRange, kPickRange) &&
           In(s.pickInterval, kPickInterval) && s.pickMaxSends >= 1 && s.pickMaxSends <= 8 && Toggle(s.pickItems) &&
           Toggle(s.pickChests) && Toggle(s.pickOculus) && Toggle(s.pickBreakable) && Toggle(s.pickIdle) &&
           Toggle(s.aura) && In(s.auraRadius, kAuraRadius) && s.auraTargets >= 1 && s.auraTargets <= 20 &&
           In(s.auraInterval, kAuraInterval) && Toggle(s.auraFlash) && Toggle(s.auraColorful) && Toggle(s.auraIdle) &&
           s.auraHits >= 1 && s.auraHits <= 64;
}

// ---------------------------------------------------------------------------------------------
// Render <-> Game

struct Words {
    const Localizer* t{};
    std::string Text(std::string_view key, std::string_view english) const { return t->Text(key, english); }
    std::string Format(std::string_view key, std::string_view english,
                       std::initializer_list<std::string_view> arguments) const {
        return t->Format(key, english, std::span<const std::string_view>(arguments.begin(), arguments.size()));
    }
};

struct RouteStop {
    azur::Vec3 position{};
    std::string label;
    std::int32_t species{};
};

enum class Kind { Start, Stop, Skip, Reset, AreaRefresh };

struct Command {
    Kind kind{};
    std::string lua;               // Start (collect): the collect.lua next() call
    std::vector<RouteStop> stops;  // Start (route)
};

enum class Phase { Idle, Travel, Settle, Stay, Waiting };

struct Shared {
    bool has_position{};
    azur::Vec3 position{};
    std::int32_t world{};
    bool running{};
    Phase phase{Phase::Idle};
    std::string target;
    int stop{-1}, total{}, remaining{-1};
    int stays_left{-1};  // seconds left at this stop
    int round{}, next_round_in{-1};
    std::uint64_t stops_done{}, gone{}, skipped{};
    std::uint64_t pick_sent{}, pick_items{}, pick_chests{}, pick_oculi{}, pick_other{};
    std::uint64_t aura_passes{}, aura_hits{}, aura_kills{}, aura_protected{};
    std::string error;
    std::deque<std::string> log;
    std::uint64_t version{};
};

// Cabbird player-motion hold (same as azur.teleport), keyed by the controlled entity.
class MotionHold final : public azur::PositionHold {
public:
    const CabbirdUnityPlayerServiceV1* player{};
    const CabbirdUnityPlayerMotionServiceV1* motion{};
    void Acquire() override {
        if (handle_.id != 0) return;
        Take();
        wanted_ = true;
    }
    void Maintain() noexcept {
        if (!wanted_ || !motion) return;
        if (handle_.id != 0 && Succeeded(motion->update(motion->user, handle_, &request_))) return;
        handle_ = {};
        try { Take(); } catch (...) {}
    }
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

struct Context {
    explicit Context(const CabbirdHostApiV1* host) : text(host) { w.t = &text; }
    Localizer text;
    Words w;
    ConfigStore config;
    const CabbirdUiServiceV1* ui{};
    const CabbirdCoreServiceV1* core{};
    const CabbirdIl2CppServiceV1* il2cpp{};
    const CabbirdWindowServiceV1* windows{};
    const CabbirdGameLifecycleServiceV1* lifecycle{};
    CabbirdGenerationHandleV1 window{}, cleanup{};
    std::int32_t collision_mask{-1};
    std::string title;

    // Render-owned.
    Settings settings;
    std::array<char, kNameCapacity> keyword_buffer{};
    std::array<char, kNameCapacity> family_filter{};
    azur::KiboCatalog catalog;  // immutable after Load
    std::vector<azur::KiboFamily> families;
    std::int32_t families_world{-1};
    int families_kinds{-1}, families_line{-1};
    Clock::time_point area_refresh_until{};  // the area refresh button stays disabled for 2 s
    std::vector<Command> outbox;
    Shared shown;
    bool settings_dirty{true};

    // Shared; render only try_locks.
    std::mutex lock;
    std::vector<Command> inbox;
    Settings inbound;
    bool inbound_fresh{};
    Shared status;

    // Game-owned.
    Settings s;
    azur::Mover mover;
    azur::GroundTeleporter ground;
    MotionHold hold;
    azur::LuaBridge bridge;
    std::vector<Command> work;
    Shared local;
    Clock::time_point next_refresh{}, next_bind{};
    std::string bind_error;
    bool running{};
    Phase phase{Phase::Idle};
    Clock::time_point phase_until{}, next_check{}, wait_since{};
    std::string collect_call;
    std::int32_t target_id{};
    bool refreshing{};
    std::vector<RouteStop> route;
    std::int32_t route_world{};
    int route_position{-1};
    Clock::time_point round_start{};
    Clock::time_point next_pick{}, next_aura{};
    bool pick_active{}, aura_active{};
    Clock::time_point area_back_at{};
};

void Log(Context& c, std::uint32_t level, std::string_view message) noexcept {
    if (!c.core || !c.core->log) return;
    try { c.core->log(c.core->user, level, StringView(message)); } catch (...) {}
}

std::string Fixed(double value, int digits) {
    char text[48];
    std::snprintf(text, sizeof(text), "%.*f", digits, value);
    return text;
}

std::string Coordinates(azur::Vec3 p) { return Fixed(p.x, 1) + ", " + Fixed(p.y, 1) + ", " + Fixed(p.z, 1); }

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

std::uint64_t ParseCount(std::string_view text) {
    std::uint64_t value{};
    std::from_chars(text.data(), text.data() + text.size(), value);
    return value;
}

// A Lua string literal for arbitrary UTF-8 text.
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

Clock::duration Seconds(float seconds) {
    return std::chrono::duration_cast<Clock::duration>(std::chrono::duration<float>(seconds));
}

// ---------------------------------------------------------------------------------------------
// Game domain

void Note(Context& c, std::string line) {
    // "HH:MM:SS  message"
    const auto now = std::time(nullptr);
    std::tm local{};
    char stamp[16]{};
    if (localtime_s(&local, &now) == 0 && std::strftime(stamp, sizeof(stamp), "%H:%M:%S  ", &local) > 0)
        line.insert(0, stamp);
    c.local.log.push_back(std::move(line));
    while (c.local.log.size() > kLogLines) c.local.log.pop_front();
}

void ReadyLua(Context& c, const azur::Managed& m, azur::LuaModule module) {
    std::string error;
    azur::Require(c.bridge.Bind(m.Context(), error), error);
    azur::Require(c.bridge.Started(m.Context(), error), error.empty() ? "Lua runtime has not started" : error);
    azur::Require(azur::EnsureLuaModule(m.Context(), c.bridge, module, error), error);
}

std::string Lua(Context& c, const azur::Managed& m, const std::string& source) {
    std::string result, error;
    azur::Require(azur::LuaCall(m.Context(), c.bridge, source, result, error), error);
    if (result.starts_with("ERR|")) azur::Fail(result.substr(4));
    return result;
}

void GroundTeleportTo(Context& c, const azur::Managed& m, azur::Vec3 target) {
    azur::Require(c.collision_mask >= 0, "The compatibility profile is unavailable");
    c.ground.Bind(m, c.collision_mask);
    if (c.ground.Active()) c.ground.Cancel(m, c.hold);
    c.ground.Start(m, c.mover, c.hold, target, true, 200.f);
    c.phase = Phase::Travel;
    c.local.stops_done++;
}

void Halt(Context& c, const azur::Managed* m, std::string message) {
    c.running = false;
    c.phase = Phase::Idle;
    c.local.target.clear();
    c.local.stays_left = -1;
    c.local.next_round_in = -1;
    c.wait_since = {};
    if (m && c.ground.Bound() && c.ground.Active()) {
        try { c.ground.Cancel(*m, c.hold); } catch (...) {}
    }
    if (!message.empty()) Note(c, std::move(message));
}

// Kibo presence near a route stop: "<count>|<nearest distance>|<stream radius>".
struct Presence {
    int count{};
    float distance{}, radius{};
    bool Gone() const noexcept { return count == 0 && distance <= radius; }
};

Presence KiboPresence(Context& c, const azur::Managed& m, const RouteStop& stop) {
    ReadyLua(c, m, azur::LuaModule::Collect);
    const auto result = Lua(c, m, "return __azur_collect.alive(" + Fixed(stop.position.x, 3) + "," +
                                      Fixed(stop.position.y, 3) + "," + Fixed(stop.position.z, 3) + "," +
                                      Fixed(kKiboRadius, 1) + "," + std::to_string(stop.species) + ")");
    const auto parts = Split(result, 3);
    Presence presence;
    if (parts.size() != 3 || std::from_chars(parts[0].data(), parts[0].data() + parts[0].size(), presence.count).ec != std::errc{} ||
        !ParseFloat(parts[1], presence.distance) || !ParseFloat(parts[2], presence.radius))
        azur::Fail("Kibo presence result is invalid");
    return presence;
}

// Collect: teleports to the nearest unvisited target. False when none is left.
bool CollectNext(Context& c, const azur::Managed& m) {
    ReadyLua(c, m, azur::LuaModule::Collect);
    const auto result = Lua(c, m, c.collect_call);
    if (!result.starts_with("OK|")) return false;
    // OK|<city>|<x>|<y>|<z>|<id>|<remaining>|<label>
    const auto parts = Split(std::string_view(result).substr(3), 7);
    azur::Vec3 target{};
    if (parts.size() != 7 || !ParseFloat(parts[1], target.x) || !ParseFloat(parts[2], target.y) ||
        !ParseFloat(parts[3], target.z))
        azur::Fail("Collection target is invalid");
    GroundTeleportTo(c, m, target);
    Lua(c, m, "return __azur_collect.mark(" + std::string(parts[0]) + "," + std::string(parts[4]) + ")");
    c.target_id = 0;
    std::from_chars(parts[4].data(), parts[4].data() + parts[4].size(), c.target_id);
    int remaining{};
    std::from_chars(parts[5].data(), parts[5].data() + parts[5].size(), remaining);
    c.local.remaining = remaining > 0 ? remaining - 1 : 0;
    c.local.target = std::string(parts[6]);
    c.refreshing = false;
    Note(c, c.w.Format("log.collect_go", "Going to {0} ({1} left)", {parts[6], std::to_string(c.local.remaining)}));
    return true;
}

// Route: teleports to the next stop that is not known to be empty. False at the end of the round.
bool RouteNext(Context& c, const azur::Managed& m) {
    azur::Require(c.mover.CurrentWorld(m) == c.route_world, "The route belongs to another map");
    int skipped = 0;
    for (int position = c.route_position + 1; position < static_cast<int>(c.route.size()); ++position) {
        const auto& stop = c.route[static_cast<std::size_t>(position)];
        if (KiboPresence(c, m, stop).Gone()) {
            ++skipped;
            continue;
        }
        GroundTeleportTo(c, m, stop.position);
        c.route_position = position;
        c.local.stop = position;
        c.local.target = stop.label;
        c.local.skipped += static_cast<std::uint64_t>(skipped);
        Note(c, skipped ? c.w.Format("log.route_go_skipped", "Stop {0}/{1}: {2} (skipped {3} empty)",
                                     {std::to_string(position + 1), std::to_string(c.route.size()), stop.label,
                                      std::to_string(skipped)})
                        : c.w.Format("log.route_go", "Stop {0}/{1}: {2}",
                                     {std::to_string(position + 1), std::to_string(c.route.size()), stop.label}));
        return true;
    }
    c.local.skipped += static_cast<std::uint64_t>(skipped);
    c.route_position = static_cast<int>(c.route.size()) - 1;
    c.local.stop = c.route_position;
    return false;
}

// True while the current stop still has something to do.
bool StopBusy(Context& c, const azur::Managed& m, Clock::time_point now) {
    if constexpr (kCollect) {
        if (c.target_id == 0) return false;
        const auto result = Lua(c, m, "return __azur_collect.present(" + std::to_string(c.target_id) + ")");
        if (result == "WAIT") {  // collect.lua is asking the server about an egg spot
            c.refreshing = true;
            c.next_check = now + 300ms;
            return true;
        }
        return result != "0";
    } else {
        if (c.route_position < 0 || c.route_position >= static_cast<int>(c.route.size())) return false;
        return KiboPresence(c, m, c.route[static_cast<std::size_t>(c.route_position)]).count > 0;
    }
}

// Moves on: teleports to the next target, or ends the round.
void Advance(Context& c, const azur::Managed& m) {
    const bool moved = kCollect ? CollectNext(c, m) : RouteNext(c, m);
    c.wait_since = {};
    if (moved) return;
    if constexpr (kCollect) {
        Halt(c, &m, c.w.Text("log.collect_done", "Traversal finished: no target left"));
        return;
    }
    if (!c.s.routeRepeat) {
        Halt(c, &m, c.w.Text("log.route_done", "Route finished"));
        return;
    }
    c.phase = Phase::Waiting;
    c.phase_until = c.round_start + Seconds(c.s.routeRepeatMinutes * 60.f);
    c.local.target.clear();
    Note(c, c.w.Format("log.round_done", "Round {0} finished", {std::to_string(c.local.round)}));
}

void Traverse(Context& c, const azur::Managed& m, Clock::time_point now) {
    if (!c.running) return;
    if constexpr (!kCollect) {
        if (c.mover.CurrentWorld(m) != c.route_world) {
            Halt(c, &m, c.w.Text("log.map_changed", "The map changed; the route stopped"));
            return;
        }
    }
    switch (c.phase) {
    case Phase::Travel:
        if (c.ground.Active()) return;
        c.phase = Phase::Settle;
        c.phase_until = now + Seconds(c.s.settle);
        return;
    case Phase::Settle:
        if (now < c.phase_until) return;
        c.phase = Phase::Stay;
        c.phase_until = now + Seconds(c.s.stay);
        c.next_check = now;
        return;
    case Phase::Stay: {
        c.local.stays_left = static_cast<int>(std::chrono::duration_cast<std::chrono::seconds>(
                                                  std::max(c.phase_until - now, Clock::duration{})).count());
        if (now >= c.phase_until) {
            Note(c, c.w.Text("log.stay_over", "Stay time is over; moving on"));
            Advance(c, m);
            return;
        }
        if (now < c.next_check) return;
        c.next_check = now + 1s;
        if (StopBusy(c, m, now)) return;
        c.local.gone++;
        Note(c, c.w.Text("log.cleared", "Done here; moving on"));
        Advance(c, m);
        return;
    }
    case Phase::Waiting: {
        if (now < c.phase_until) {
            c.local.next_round_in =
                static_cast<int>(std::chrono::duration_cast<std::chrono::seconds>(c.phase_until - now).count()) + 1;
            return;
        }
        c.local.next_round_in = -1;
        c.round_start = now;
        c.route_position = -1;
        ++c.local.round;
        Note(c, c.w.Format("log.round_start", "Round {0} started", {std::to_string(c.local.round)}));
        Advance(c, m);
        return;
    }
    case Phase::Idle:
        Advance(c, m);
        return;
    }
}

void PickTick(Context& c, const azur::Managed& m, Clock::time_point now) {
    if constexpr (!kCollect) return;
    const bool want = c.s.pick && (c.running || c.s.pickIdle) && c.mover.WorldReady(m);
    if (!want) {
        if (c.pick_active) {
            c.pick_active = false;
            Lua(c, m, "local s = rawget(_G, '__azur_pick') if s then return s.stop() end");
        }
        return;
    }
    if (now < c.next_pick) return;
    c.next_pick = now + Seconds(c.s.pickInterval);
    ReadyLua(c, m, azur::LuaModule::Pickup);
    const auto flag = [](int value) { return value ? "true" : "false"; };
    const auto result = Lua(c, m, std::string("return __azur_pick.tick({range=") + Fixed(c.s.pickRange, 1) +
                                      ",items=" + flag(c.s.pickItems) + ",breakable=" + flag(c.s.pickBreakable) +
                                      ",chests=" + flag(c.s.pickChests) + ",oculus=" + flag(c.s.pickOculus) +
                                      ",maxSends=" + std::to_string(c.s.pickMaxSends) + "})");
    c.pick_active = true;
    // <sent>|<items>|<breakable boxes>|<resources>|<chests>|<oculi>|<note>
    const auto parts = Split(result, 7);
    if (parts.size() != 7) return;
    c.local.pick_sent += ParseCount(parts[0]);
    c.local.pick_items += ParseCount(parts[1]);
    c.local.pick_other += ParseCount(parts[2]) + ParseCount(parts[3]);
    c.local.pick_chests += ParseCount(parts[4]);
    c.local.pick_oculi += ParseCount(parts[5]);
}

void AuraTick(Context& c, const azur::Managed& m, Clock::time_point now) {
    const bool want = c.s.aura && (c.running || c.s.auraIdle) && c.mover.WorldReady(m);
    if (!want) {
        if (c.aura_active) {
            c.aura_active = false;
            Lua(c, m, "local s = rawget(_G, '__kibo_aura') if s then return s.stop() end");
        }
        return;
    }
    if (now < c.next_aura) return;
    c.next_aura = now + Seconds(c.s.auraInterval);
    ReadyLua(c, m, azur::LuaModule::Aura);
    const auto result = Lua(c, m, "return __kibo_aura.pass(" + Fixed(c.s.auraRadius, 1) + "," +
                                      std::to_string(c.s.auraTargets) + "," + (c.s.auraFlash ? "1" : "0") + "," +
                                      (c.s.auraColorful ? "1" : "0") + "," + std::to_string(c.s.auraHits) + ")");
    c.aura_active = true;
    c.local.aura_passes++;
    // <hit>|<dead>|<shiny skipped>|<error>
    const auto parts = Split(result, 4);
    if (parts.size() != 4) return;
    c.local.aura_hits += ParseCount(parts[0]);
    c.local.aura_kills += ParseCount(parts[1]);
    c.local.aura_protected = ParseCount(parts[2]);
    if (!parts[3].empty()) azur::Fail("aura: " + std::string(parts[3]));
}

void Execute(Context& c, const azur::Managed& m, const Command& command, Clock::time_point now) {
    switch (command.kind) {
    case Kind::Start:
        if constexpr (kCollect) {
            c.collect_call = command.lua;
        } else {
            azur::Require(!command.stops.empty(), "No spawn point matches the selection on this map");
            c.route = command.stops;
            c.route_world = c.mover.CurrentWorld(m);
            c.route_position = -1;
            c.local.total = static_cast<int>(c.route.size());
            c.local.round = 1;
        }
        c.running = true;
        c.phase = Phase::Idle;
        c.round_start = now;
        c.local.error.clear();
        Note(c, kCollect ? c.w.Text("log.collect_start", "Collection traversal started")
                         : c.w.Format("log.route_start", "Route started: {0} stops", {std::to_string(c.route.size())}));
        return;
    case Kind::Stop:
        Halt(c, &m, c.w.Text("log.stopped", "Stopped"));
        return;
    case Kind::Skip:
        if (c.running && c.phase != Phase::Waiting) {
            if (c.ground.Bound() && c.ground.Active()) c.ground.Cancel(m, c.hold);
            Note(c, c.w.Text("log.skip", "Skipped by hand"));
            Advance(c, m);
        }
        return;
    case Kind::Reset:
        if constexpr (kCollect) {
            ReadyLua(c, m, azur::LuaModule::Collect);
            Lua(c, m, "return __azur_collect.reset()");
            ReadyLua(c, m, azur::LuaModule::Pickup);
            Lua(c, m, "return __azur_pick.reset()");
        }
        c.local.stops_done = c.local.gone = c.local.skipped = 0;
        c.local.pick_sent = c.local.pick_items = c.local.pick_chests = c.local.pick_oculi = c.local.pick_other = 0;
        c.local.aura_passes = c.local.aura_hits = c.local.aura_kills = c.local.aura_protected = 0;
        Note(c, c.w.Text("log.reset", "Visited targets and counters cleared"));
        return;
    case Kind::AreaRefresh:
        if constexpr (kCollect) {
            if (c.area_back_at != Clock::time_point{}) return;
            ReadyLua(c, m, azur::LuaModule::Collect);
            Lua(c, m, "return __azur_collect.areaRefresh()");
            c.area_back_at = now + 2s;
            Note(c, c.w.Text("log.area_refresh", "Refreshing the area (mount toggle)"));
        }
        return;
    }
}

void ReportError(Context& c, std::string_view where, const std::exception& error) {
    c.local.error = error.what();
    Log(c, CABBIRD_CORE_LOG_LEVEL_V1_WARNING, std::string(kLogTag) + " " + std::string(where) + ": " + error.what());
}

// Long runs cross battles, loading screens and character switches where the player is briefly
// unavailable; a failing step is retried for up to a minute before the run stops.
void Retry(Context& c, const azur::Managed& m, Clock::time_point now, const std::exception& error) {
    if (c.wait_since == Clock::time_point{}) c.wait_since = now;
    if (now - c.wait_since > 60s) {
        Halt(c, &m, c.w.Format("log.failed", "Stopped: {0}", {error.what()}));
        return;
    }
    c.local.error = c.w.Format("status.retry", "Waiting for the player: {0}", {error.what()});
    c.phase = c.phase == Phase::Waiting ? Phase::Waiting : Phase::Idle;
    c.next_check = now + 1s;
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
                c.next_bind = now + 1s;
                if (c.bind_error != error.what()) {
                    c.bind_error = error.what();
                    Log(c, CABBIRD_CORE_LOG_LEVEL_V1_INFO, std::string(kLogTag) + " metadata not ready: " + c.bind_error);
                }
                if (!c.work.empty()) c.local.error = c.bind_error;
                c.work.clear();
                return Ok();
            }
        }
        for (const auto& command : c.work) {
            try { Execute(c, m, command, now); }
            catch (const std::exception& error) {
                ReportError(c, "command", error);
                if (command.kind == Kind::Start || command.kind == Kind::Skip) Halt(c, &m, error.what());
            }
        }
        c.work.clear();
        if (c.ground.Bound() && (c.ground.Active() || c.ground.Holding())) {
            try { c.ground.Tick(m, c.mover, c.hold); }
            catch (const std::exception& error) { ReportError(c, "ground", error); }
        }
        if (c.running && c.mover.WorldReady(m)) {
            if (c.phase == Phase::Idle && now < c.next_check) {
                // retry delay after a failed step
            } else {
                try {
                    Traverse(c, m, now);
                    if (c.phase != Phase::Idle) c.wait_since = {};
                } catch (const std::exception& error) { Retry(c, m, now, error); }
            }
        }
        try { PickTick(c, m, now); }
        catch (const std::exception& error) { ReportError(c, "pickup", error); }
        try { AuraTick(c, m, now); }
        catch (const std::exception& error) { ReportError(c, "aura", error); }
        if (c.area_back_at != Clock::time_point{} && now >= c.area_back_at) {
            c.area_back_at = {};
            try { Lua(c, m, "return __azur_collect.areaBack()"); }
            catch (const std::exception& error) { ReportError(c, "area", error); }
        }
        c.local.running = c.running;
        c.local.phase = c.phase;
        if (c.phase != Phase::Stay) c.local.stays_left = -1;
        if (now >= c.next_refresh) {
            c.next_refresh = now + 250ms;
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

void CABBIRD_CALL Update(void* raw, double) noexcept {
    auto& c = *static_cast<Context*>(raw);
    try {
        c.hold.KeepSampled();
        c.hold.Maintain();
        {
            std::scoped_lock guard(c.lock);
            c.work.insert(c.work.end(), c.inbox.begin(), c.inbox.end());
            c.inbox.clear();
            if (c.inbound_fresh) {
                c.s = c.inbound;
                c.inbound_fresh = false;
            }
        }
        const auto now = Clock::now();
        const bool idle_work = (c.s.aura && c.s.auraIdle) || (kCollect && c.s.pick && c.s.pickIdle) || c.aura_active ||
                               c.pick_active || c.area_back_at != Clock::time_point{};
        if (c.work.empty() && !c.running && !c.ground.Active() && !c.ground.Holding() && !idle_work &&
            now < c.next_refresh)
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
        Halt(c, &m, {});
        if (c.bridge.Bound()) {
            std::string ignored, error;
            if (c.aura_active)
                azur::LuaCall(m.Context(), c.bridge, "local s = rawget(_G, '__kibo_aura') if s then return s.stop() end",
                              ignored, error);
            if (c.pick_active)
                azur::LuaCall(m.Context(), c.bridge, "local s = rawget(_G, '__azur_pick') if s then return s.stop() end",
                              ignored, error);
            if (c.area_back_at != Clock::time_point{})
                azur::LuaCall(m.Context(), c.bridge, "return __azur_collect.areaBack()", ignored, error);
        }
        c.aura_active = c.pick_active = false;
        c.area_back_at = {};
        if (c.ground.Bound()) c.ground.Cancel(m, c.hold);
        return Ok();
    } catch (...) { return Status(CABBIRD_STATUS_V1_FAILED); }
}

// Game-domain stop cleanup: stops the traversal, the aura and the pickup, and releases the hold.
CabbirdStatusV1 CABBIRD_CALL Cleanup(void* raw) noexcept {
    auto& c = *static_cast<Context*>(raw);
    if (!c.running && !c.ground.Active() && !c.ground.Holding() && !c.aura_active && !c.pick_active &&
        c.area_back_at == Clock::time_point{}) {
        c.hold.Release();
        return Ok();
    }
    const auto status = c.il2cpp->with_runtime(c.il2cpp->user, CleanupWork, &c);
    c.hold.Release();
    return status;
}

// ---------------------------------------------------------------------------------------------
// Render domain

void Send(Context& c, Command command) { c.outbox.push_back(std::move(command)); }

void Exchange(Context& c) {
    std::unique_lock guard(c.lock, std::try_to_lock);
    if (!guard) return;
    c.inbox.insert(c.inbox.end(), c.outbox.begin(), c.outbox.end());
    c.outbox.clear();
    if (c.settings_dirty) {
        c.inbound = c.settings;
        c.inbound_fresh = true;
        c.settings_dirty = false;
    }
    if (c.status.version != c.shown.version) c.shown = c.status;
}

void Text(Context& c, const std::string& text) { c.ui->text(c.ui->user, StringView(text)); }
void Wrapped(Context& c, const std::string& text) { c.ui->text_wrapped(c.ui->user, StringView(text)); }
void SameLine(Context& c) { c.ui->same_line(c.ui->user, 0, -1); }
bool Button(Context& c, const std::string& label, bool enabled = true) {
    return c.ui->button_enabled(c.ui->user, StringView(label), 0, 0, enabled) != 0;
}
bool Selected(Context& c, const std::string& label, bool selected) {
    const auto* ui = c.ui;
    return ui->button_selected ? ui->button_selected(ui->user, StringView(label), 0, 0, selected, 1) != 0
                               : ui->button(ui->user, StringView((selected ? "> " : "") + label), 0, 0) != 0;
}
void Check(Context& c, const std::string& label, int& value) { c.ui->checkbox(c.ui->user, StringView(label), &value); }
void Slider(Context& c, const std::string& label, float& value, Range2 range) {
    c.ui->set_next_item_width(c.ui->user, 200);
    c.ui->slider_float(c.ui->user, StringView(label), &value, range.low, range.high);
    value = std::clamp(value, range.low, range.high);
}
void SliderInt(Context& c, const std::string& label, int& value, int low, int high) {
    float temporary = static_cast<float>(value);
    Slider(c, label, temporary, {static_cast<float>(low), static_cast<float>(high)});
    value = std::clamp(static_cast<int>(std::lround(temporary)), low, high);
}
// Design system: the label on its own line, the slider over the full width below it.
void WideSlider(Context& c, const std::string& label, const char* id, float& value, Range2 range) {
    Text(c, label);
    c.ui->set_next_item_width(c.ui->user, -1);
    c.ui->slider_float(c.ui->user, StringView(id), &value, range.low, range.high);
    value = std::clamp(value, range.low, range.high);
}
void WideSliderInt(Context& c, const std::string& label, const char* id, int& value, int low, int high) {
    float temporary = static_cast<float>(value);
    WideSlider(c, label, id, temporary, {static_cast<float>(low), static_cast<float>(high)});
    value = std::clamp(static_cast<int>(std::lround(temporary)), low, high);
}
float WindowWidth(Context& c) {
    float width{}, height{};
    if (c.ui->get_window_size) c.ui->get_window_size(c.ui->user, &width, &height);
    return width;
}

std::string KiboName(const std::string& zh, const std::string& ja) {
    if (zh.empty()) return ja;
    if (ja.empty() || ja == zh) return zh;
    return zh + " " + ja;
}

std::string KindName(Context& c, std::uint32_t kind) {
    switch (kind) {
    case azur::kKiboWild: return c.w.Text("route.kind.wild", "wild");
    case azur::kKiboFixed: return c.w.Text("route.kind.fixed", "enemy");
    case azur::kKiboRandom: return c.w.Text("route.kind.random", "random enemy");
    default: return c.w.Text("route.kind.boss", "boss");
    }
}

std::string PhaseName(Context& c, Phase phase) {
    switch (phase) {
    case Phase::Travel: return c.w.Text("phase.travel", "Teleporting");
    case Phase::Settle: return c.w.Text("phase.settle", "Landing");
    case Phase::Stay: return c.w.Text("phase.stay", "Working");
    case Phase::Waiting: return c.w.Text("phase.waiting", "Waiting for the next round");
    default: return c.w.Text("phase.idle", "Idle");
    }
}

std::string CollectCall(const Settings& s) {
    // collect.lua: a negative group selects several groups (sum of 2^group).
    return "return __azur_collect.next(" + std::to_string(-s.collectGroups) + ",true," + LuaQuote(s.keyword) + ")";
}

// Route stops from the current position for the current selection (empty when nothing matches).
std::vector<RouteStop> PlanRoute(Context& c, std::vector<std::size_t> selected) {
    std::vector<RouteStop> stops;
    for (const auto index : c.catalog.Route(std::move(selected), c.shown.position)) {
        const auto& point = c.catalog.Points()[index];
        stops.push_back({point.position, KiboName(point.name_zh, point.name_ja) + " (" + KindName(c, point.kind) + ")",
                         point.species});
    }
    return stops;
}

std::vector<std::size_t> RouteSelection(Context& c) {
    const auto& s = c.settings;
    if (!c.shown.has_position || (s.routeMode == 0 && s.routeFamily < 0)) return {};
    return c.catalog.Select(c.shown.world, static_cast<std::uint32_t>(s.routeKinds), s.routeMode == 0 ? s.routeFamily : -1,
                            s.routeMode == 1 ? s.routeElement : -1, s.routeLine != 0 && s.routeMode == 0);
}

void DrawHeader(Context& c) {
    const auto& v = c.shown;
    const auto& s = c.settings;
    if (v.has_position)
        Text(c, c.w.Format("status.position", "Map {0}  Position {1}", {std::to_string(v.world), Coordinates(v.position)}));
    else
        Text(c, c.w.Text("status.no_player", "Waiting for the big world"));
    std::string blocked;
    if (v.running) {
        if (Button(c, c.w.Text("action.stop", "Stop"))) Send(c, {Kind::Stop});
        SameLine(c);
        if (Button(c, c.w.Text("action.skip", "Skip this stop"), v.phase != Phase::Waiting)) Send(c, {Kind::Skip});
    } else if constexpr (kCollect) {
        if (!v.has_position) blocked = c.w.Text("hint.no_world_collect", "Enter the big world to start collecting");
        else if (s.collectGroups == 0) blocked = c.w.Text("hint.no_groups", "▲ Tick at least one teleport target in the Targets tab");
        if (Button(c, c.w.Text("action.start_collect", "Start collecting"), blocked.empty()))
            Send(c, {Kind::Start, CollectCall(s)});
    } else {
        auto selected = RouteSelection(c);
        if (!v.has_position) blocked = c.w.Text("hint.no_world_route", "Enter the big world to start the route");
        else if (selected.empty()) blocked = c.w.Text("hint.no_points", "▲ The current choice has no spawn points on this map");
        if (Button(c, c.w.Text("action.start_route", "Plan from here and start"), blocked.empty())) {
            Command command{Kind::Start};
            command.stops = PlanRoute(c, std::move(selected));
            Send(c, std::move(command));
        }
    }
    if (WindowWidth(c) >= 350) SameLine(c);
    if (Button(c, c.w.Text("action.reset", "Reset visits and counters"))) Send(c, {Kind::Reset});
    if (!blocked.empty()) Wrapped(c, blocked);
    if constexpr (kCollect)
        Wrapped(c, c.w.Text("warning.top_collect", "▲ Do not run Azur Teleport traversal or another kill aura at the same time"));
    else
        Wrapped(c, c.w.Text("warning.top_route", "▲ Do not run SS_RouteCapture, Azur Teleport traversal or another kill aura at the same time"));

    std::string phase = "【" + PhaseName(c, v.phase) + "】";
    if (v.phase == Phase::Stay && v.stays_left >= 0)
        phase += c.w.Format("status.stay_left", "{0} s left", {std::to_string(v.stays_left)});
    if (v.phase == Phase::Waiting && v.next_round_in >= 0)
        phase += c.w.Format("status.next_round", "next round in {0}:{1}",
                            {std::to_string(v.next_round_in / 60),
                             (v.next_round_in % 60 < 10 ? "0" : "") + std::to_string(v.next_round_in % 60)});
    Text(c, (v.running ? "● " : "○ ") + c.w.Format("status.phase", "State: {0}", {phase}));
    if (!v.target.empty()) {
        if constexpr (kCollect)
            Wrapped(c, c.w.Format("status.collect_target", "Target: {0}  ({1} left)",
                                  {v.target, v.remaining >= 0 ? std::to_string(v.remaining) : std::string("?")}));
        else
            Wrapped(c, c.w.Format("status.route_target", "Stop {0}/{1}: {2}",
                                  {std::to_string(v.stop + 1), std::to_string(v.total), v.target}));
    }
    // Counters: traversal / pickup / aura columns (a column only when its feature is on); stacked lines
    // in a narrow window.
    const bool pick = kCollect && s.pick, aura = s.aura != 0;
    const std::string route = c.w.Format("stats.route", "Arrived {0}  done {1}  skipped {2}",
                                         {std::to_string(v.stops_done), std::to_string(v.gone), std::to_string(v.skipped)});
    const std::string pickup = c.w.Format("stats.pick", "Items {0}  chests {1}  oculi {2}  other {3}",
                                          {std::to_string(v.pick_items), std::to_string(v.pick_chests),
                                           std::to_string(v.pick_oculi), std::to_string(v.pick_other)});
    const std::string hits = c.w.Format("stats.aura", "Hits {0}  kills {1}  protected {2}",
                                        {std::to_string(v.aura_hits), std::to_string(v.aura_kills),
                                         std::to_string(v.aura_protected)});
    const int columns = 1 + (pick ? 1 : 0) + (aura ? 1 : 0);
    if (WindowWidth(c) < 420 || columns == 1 || !c.ui->begin_table(c.ui->user, StringView("farm-stats"), columns, 0, 0, 0)) {
        Wrapped(c, c.w.Text("stats.route_title", "Route") + ": " + route);
        if (pick) Wrapped(c, c.w.Text("stats.pick_title", "Pickup") + ": " + pickup);
        if (aura) Wrapped(c, c.w.Text("stats.aura_title", "Aura") + ": " + hits);
    } else {
        c.ui->table_next_row(c.ui->user);
        const auto cell = [&](const std::string& title, const std::string& body) {
            c.ui->table_next_column(c.ui->user);
            Text(c, title);
            Wrapped(c, body);
        };
        cell(c.w.Text("stats.route_title", "Route"), route);
        if (pick) cell(c.w.Text("stats.pick_title", "Pickup"), pickup);
        if (aura) cell(c.w.Text("stats.aura_title", "Aura"), hits);
        c.ui->end_table(c.ui->user);
    }
    if (!v.error.empty()) Wrapped(c, "! " + v.error);
}

void DrawTargets(Context& c) {
    auto& s = c.settings;
    Text(c, c.w.Text("targets.groups", "Teleport targets (at least one)"));
    const std::array<std::pair<int, std::string>, 4> groups{
        std::pair{kGroupChests, c.w.Text("group.chests", "Chests")},
        std::pair{kGroupItems, c.w.Text("group.items", "Collectibles")},
        std::pair{kGroupEggs, c.w.Text("group.eggs", "Kibo eggs")},
        std::pair{kGroupPuzzles, c.w.Text("group.puzzles", "Oculi and puzzles")}};
    if (c.ui->begin_table(c.ui->user, StringView("farm-groups"), 2, 0, 0, 0)) {
        for (std::size_t i = 0; i < groups.size(); ++i) {
            if (i % 2 == 0) c.ui->table_next_row(c.ui->user);
            c.ui->table_next_column(c.ui->user);
            int on = (s.collectGroups >> groups[i].first) & 1;
            Check(c, groups[i].second, on);
            s.collectGroups = on ? (s.collectGroups | (1 << groups[i].first)) : (s.collectGroups & ~(1 << groups[i].first));
        }
        c.ui->end_table(c.ui->user);
    }
    Text(c, c.w.Text("targets.keyword", "Name or ID filter (empty = no filter)"));
    c.ui->set_next_item_width(c.ui->user, -1);
    c.ui->input_text(c.ui->user, StringView("##farm-keyword"), c.keyword_buffer.data(), c.keyword_buffer.size(), 0);
    s.keyword = c.keyword_buffer.data();
    Wrapped(c, c.w.Text("targets.hint", "Completed and vanished targets are skipped; the nearest unvisited one is next"));
    c.ui->separator(c.ui->user);
    WideSlider(c, c.w.Text("set.stay", "Most seconds at one target"), "##farm-stay", s.stay, kStay);
    WideSlider(c, c.w.Text("set.settle", "Seconds after landing before checking"), "##farm-settle", s.settle, kSettle);
    c.ui->separator(c.ui->user);
    const auto now = Clock::now();
    const bool refreshing = now < c.area_refresh_until;
    if (Button(c, refreshing ? c.w.Text("action.area_refreshing", "Refreshing (back in 2 s)...") + "##area"
                             : c.w.Text("action.area_refresh", "Refresh the area (mount toggle)") + "##area",
               c.shown.has_position && !refreshing)) {
        Send(c, {Kind::AreaRefresh});
        c.area_refresh_until = now + std::chrono::seconds(2);
    }
    Wrapped(c, c.w.Text("action.area_refresh_hint", "When kibo eggs load slowly, this mounts and dismounts so the area "
                                                    "loads, and switches back after 2 s"));
}

void DrawRoute(Context& c) {
    const auto* ui = c.ui;
    auto& s = c.settings;
    const std::array<std::string, 3> modes{c.w.Text("route.mode.family", "By family"),
                                           c.w.Text("route.mode.element", "By element"),
                                           c.w.Text("route.mode.all", "Whole map")};
    if (c.shown.running)
        Wrapped(c, c.w.Text("route.running_note", "Running: changes below do not affect the current route; they apply next start"));
    if (ui->begin_table(ui->user, StringView("route-modes"), 3, 0, 0, 0)) {
        ui->table_next_row(ui->user);
        for (int index = 0; index < 3; ++index) {
            ui->table_next_column(ui->user);
            if (Selected(c, modes[static_cast<std::size_t>(index)] + "##route-mode", s.routeMode == index))
                s.routeMode = index;
        }
        ui->end_table(ui->user);
    }
    Text(c, c.w.Text("route.kinds", "Spawn kinds (at least one)"));
    int wild = (s.routeKinds & azur::kKiboWild) != 0;
    int enemy = (s.routeKinds & (azur::kKiboFixed | azur::kKiboRandom)) != 0;
    int boss = (s.routeKinds & azur::kKiboBoss) != 0;
    Check(c, c.w.Text("route.kinds.wild", "Wild roaming"), wild);
    SameLine(c);
    Check(c, c.w.Text("route.kinds.enemy", "Enemy form"), enemy);
    SameLine(c);
    Check(c, c.w.Text("route.kinds.boss", "Bosses"), boss);
    const int kinds = (wild ? azur::kKiboWild : 0) | (enemy ? azur::kKiboFixed | azur::kKiboRandom : 0) |
                      (boss ? azur::kKiboBoss : 0);
    if (kinds) s.routeKinds = kinds;
    const auto world = c.shown.world;
    if (s.routeMode == 0) {
        int line = s.routeLine;
        Check(c, c.w.Text("route.line", "Whole evolution line (without leader forms and bosses)"), line);
        if ((line != 0) != (s.routeLine != 0)) s.routeFamily = -1;
        s.routeLine = line ? 1 : 0;
        if (c.families_world != world || c.families_kinds != s.routeKinds || c.families_line != s.routeLine) {
            c.families = c.catalog.Families(world, static_cast<std::uint32_t>(s.routeKinds), s.routeLine != 0);
            c.families_world = world;
            c.families_kinds = s.routeKinds;
            c.families_line = s.routeLine;
        }
        Text(c, c.w.Text("route.filter", "Search"));
        ui->set_next_item_width(ui->user, -1);
        ui->input_text(ui->user, StringView("##family-filter"), c.family_filter.data(), c.family_filter.size(), 0);
        const std::string_view filter = c.family_filter.data();
        if (ui->begin_child(ui->user, StringView("route-families"), 0, 180, 0)) {
            for (const auto& row : c.families) {
                const auto name = KiboName(row.name_zh, row.name_ja);
                if (!filter.empty() && name.find(filter) == std::string::npos &&
                    std::to_string(row.family).find(filter) == std::string::npos)
                    continue;
                const auto label = "#" + std::to_string(row.family) + " " + name + "  (" + std::to_string(row.count) +
                                   ")##family" + std::to_string(row.family);
                if (Selected(c, label, s.routeFamily == row.family)) s.routeFamily = row.family;
            }
        }
        ui->end_child(ui->user);
    } else if (s.routeMode == 1) {
        const std::array<std::string, 10> names{
            c.w.Text("element.0", "None"),  c.w.Text("element.1", "Fire"),    c.w.Text("element.2", "Wind"),
            c.w.Text("element.3", "Earth"), c.w.Text("element.4", "Wood"),    c.w.Text("element.5", "Ice"),
            c.w.Text("element.6", "Water"), c.w.Text("element.7", "Thunder"), c.w.Text("element.8", "Light"),
            c.w.Text("element.9", "Dark")};
        if (ui->begin_table(ui->user, StringView("route-elements"), 5, 0, 0, 0)) {
            for (int index = 0; index < 10; ++index) {
                if (index % 5 == 0) ui->table_next_row(ui->user);
                ui->table_next_column(ui->user);
                if (Selected(c, names[static_cast<std::size_t>(index)] + "##element" + std::to_string(index),
                             s.routeElement == index))
                    s.routeElement = index;
            }
            ui->end_table(ui->user);
        }
    }
    Text(c, c.w.Format("route.matches", "{0} points on this map", {std::to_string(RouteSelection(c).size())}));
    c.ui->separator(c.ui->user);
    WideSlider(c, c.w.Text("set.stay_route", "Most seconds at one stop"), "##route-stay", s.stay, kStay);
    WideSlider(c, c.w.Text("set.settle", "Seconds after landing before checking"), "##route-settle", s.settle, kSettle);
    Check(c, c.w.Text("route.repeat", "Start the route again on a timer"), s.routeRepeat);
    if (s.routeRepeat)
        WideSlider(c, c.w.Text("route.repeat_minutes", "Every (minutes)"), "##route-repeat", s.routeRepeatMinutes, kRepeat);
    Wrapped(c, c.w.Text("route.hint", "A stop is left as soon as no live kibo is near it; stops already known to be empty are skipped"));
}

void DrawPickup(Context& c) {
    auto& s = c.settings;
    Check(c, c.w.Text("pick.enabled", "Range pickup"), s.pick);
    Wrapped(c, c.w.Text("pick.hint", "Dropped loot is not covered here; use Cabbird AutoLoot for it"));
    c.ui->separator(c.ui->user);
    Text(c, c.w.Text("pick.kinds", "Pickup kinds"));
    Check(c, c.w.Text("pick.items", "Collectibles and kibo eggs"), s.pickItems);
    if (WindowWidth(c) >= 380) SameLine(c);
    Check(c, c.w.Text("pick.chests", "Chests"), s.pickChests);
    SameLine(c);
    Check(c, c.w.Text("pick.oculus", "Oculi"), s.pickOculus);
    WideSlider(c, c.w.Text("pick.range", "Range (m)"), "##pick-range", s.pickRange, kPickRange);
    WideSlider(c, c.w.Text("pick.interval", "Interval (s)"), "##pick-interval", s.pickInterval, kPickInterval);
    WideSliderInt(c, c.w.Text("pick.max_sends", "Most requests per pass"), "##pick-sends", s.pickMaxSends, 1, 8);
    Check(c, c.w.Text("pick.idle", "Keep picking up while stopped"), s.pickIdle);
    c.ui->separator(c.ui->user);
    Wrapped(c, c.w.Text("pick.danger", "▲ Dangerous: the kinds below send state packets"));
    Check(c, c.w.Text("pick.breakable", "Trees, ores and crates (sends state packets)"), s.pickBreakable);
}

void DrawAura(Context& c) {
    auto& s = c.settings;
    Check(c, c.w.Text("aura.enabled", "Kill aura"), s.aura);
    Wrapped(c, c.w.Text("aura.warning", "Do not run another kill aura (Azur Combat, Kibo, Cabbird KillAura) at the same time"));
    WideSlider(c, c.w.Text("aura.radius", "Radius (m)"), "##aura-radius", s.auraRadius, kAuraRadius);
    WideSliderInt(c, c.w.Text("aura.targets", "Targets per pass"), "##aura-targets", s.auraTargets, 1, 20);
    WideSlider(c, c.w.Text("aura.interval", "Interval (s)"), "##aura-interval", s.auraInterval, kAuraInterval);
    WideSliderInt(c, c.w.Text("aura.hits", "Most hits on one target per pass"), "##aura-hits", s.auraHits, 1, 64);
    Wrapped(c, c.w.Text("aura.hits_hint", "More hits kill tougher monsters in one pass; hitting stops once the target is dead"));
    Check(c, c.w.Text("aura.idle", "Keep the aura on while stopped"), s.auraIdle);
    c.ui->separator(c.ui->user);
    Wrapped(c, c.w.Text("aura.danger", "▲ Dangerous: rare kibo are protected by default; ticking these hits them too"));
    Check(c, c.w.Text("aura.kill_flash", "Also hit shiny kibo"), s.auraFlash);
    Check(c, c.w.Text("aura.kill_colorful", "Also hit colorful or special kibo"), s.auraColorful);
}

void DrawLog(Context& c) {
    Text(c, c.w.Text("log.title", "Recent log (80 lines at most, newest first)"));
    if (!c.ui->begin_child(c.ui->user, StringView("farm-log"), 0, 0, 0)) {
        c.ui->end_child(c.ui->user);
        return;
    }
    if (c.shown.log.empty()) Text(c, c.w.Text("log.empty", "Nothing yet"));
    for (auto it = c.shown.log.rbegin(); it != c.shown.log.rend(); ++it) Wrapped(c, *it);
    c.ui->end_child(c.ui->user);
}

void DrawContent(Context& c) {
    const auto* ui = c.ui;
    DrawHeader(c);
    ui->separator(ui->user);
    if (!ui->begin_tab_bar(ui->user, StringView("farm-tabs"), 0)) return;
    const auto tab = [&](const std::string& label, auto&& body) {
        if (ui->begin_tab_item(ui->user, StringView(label), nullptr, 0, 1)) {
            body();
            ui->end_tab_item(ui->user);
        }
    };
    if constexpr (kCollect) {
        tab(c.w.Text("tab.targets", "Targets"), [&] { DrawTargets(c); });
        tab(c.w.Text("tab.pickup", "Pickup"), [&] { DrawPickup(c); });
    } else {
        tab(c.w.Text("tab.route", "Route"), [&] { DrawRoute(c); });
    }
    tab(c.w.Text("tab.aura", "Kill aura"), [&] { DrawAura(c); });
    tab(c.w.Text("tab.log", "Log"), [&] { DrawLog(c); });
    ui->end_tab_bar(ui->user);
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
        c.settings_dirty = true;
        if (!c.config.Queue(Json(c.settings)))
            Log(c, CABBIRD_CORE_LOG_LEVEL_V1_WARNING, std::string(kLogTag) + " settings could not be queued for saving");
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
            !ui->input_text || !ui->same_line || !ui->separator || !ui->slider_float || !ui->begin_child ||
            !ui->end_child || !ui->begin_tab_bar || !ui->begin_tab_item || !ui->end_tab_item || !ui->end_tab_bar ||
            !ui->set_next_item_width || !c->il2cpp || !c->il2cpp->with_runtime || !c->windows ||
            !c->windows->register_window || !c->windows->release_window || !c->windows->state || !c->windows->begin ||
            !c->windows->end || !c->lifecycle || !c->lifecycle->register_stop_cleanup ||
            !c->lifecycle->unregister_stop_cleanup || !c->hold.player || !c->hold.player->snapshot || !c->hold.motion ||
            !c->hold.motion->acquire || !c->hold.motion->release)
            return Status(CABBIRD_STATUS_V1_UNAVAILABLE);

        if (auto profile = LoadProfile(Host(host), "compatibility.profile.json", {"ap", "GameAssembly.dll", "il2cpp", kContract})) {
            try {
                c->collision_mask = static_cast<std::int32_t>(profile.value().Value("collisionMask", 0x7fffffff));
            } catch (const std::exception& error) {
                Log(*c, CABBIRD_CORE_LOG_LEVEL_V1_WARNING, std::string(kLogTag) + " profile: " + error.what());
            }
        } else {
            Log(*c, CABBIRD_CORE_LOG_LEVEL_V1_WARNING, std::string(kLogTag) + " profile unavailable: " + profile.error());
        }

        const auto status = c->config.Bind(host, kConfigId, Schema());
        if (!Succeeded(status)) return status;
        try {
            if (const auto json = c->config.Read()) {
                auto loaded = json->get<Settings>();
                if (Valid(loaded)) c->settings = std::move(loaded);
            }
        } catch (...) {}
        std::memcpy(c->keyword_buffer.data(), c->settings.keyword.data(),
                    std::min(c->settings.keyword.size(), c->keyword_buffer.size() - 1));
        c->s = c->settings;
        c->title = c->text.Text("window.title", kCollect ? "SS_AutoCollect" : "SS_KiboRoute");
        if constexpr (!kCollect) {
            if (!c->catalog.Load())
                Log(*c, CABBIRD_CORE_LOG_LEVEL_V1_WARNING, std::string(kLogTag) + " kibo point table is empty");
        }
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
        spec.id = StringView(kWindowId);
        spec.title = StringView(c.title);
        spec.initial_width = 480;
        spec.initial_height = 560;
        spec.minimum_width = 340;
        spec.minimum_height = 260;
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
    *d = {sizeof(*d), CABBIRD_PLUGIN_API_V1_MAJOR, CABBIRD_PLUGIN_API_V1_MINOR, StringView(kId), StringView(kName),
          StringView("Azur"), StringView(kVersion), Load, Start, Stop, Unload, Update, Draw};
    return Ok();
}
