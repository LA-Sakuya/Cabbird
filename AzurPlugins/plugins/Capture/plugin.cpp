// Azur Capture: Kibo 1.2.1-TW (A base) automatic star capture as a Cabbird plugin.
//   * the state machine is Kibo's capture.lua (common/lua/capture.lua), driven every 200 ms like
//     Kibo catch.cpp: the Lua tick returns a directive (goto / wait / rescan / busy / idle / ERR /
//     killmode) and the plugin carries it out with the shared ground teleport
//   * capture goes through the game's own protocol (CatchPetCard -> CatchPet -> CatchPetPlayOver)
//   * points: the plugin's Kibo spawn catalog for the current map plus the monsters already loaded
//     (capture_points.lua); recorded points are stored per map through cabbird.config
// Kibo's external release/craft scripts, idle mining and login auto-enter are not ported.
// Built a second time with AZUR_ROUTE_CAPTURE (plugins/RouteCapture, azur.route-capture): the mode is
// fixed to recorded points and the points come from a kibo route planned over the spawn catalog
// (by family, evolution line, element or the whole map), so capture.lua walks the route and captures
// at every stop.
#include "azur/kibo_points.hpp"
#include "azur/lua_bridge.hpp"
#include "azur/lua_modules.hpp"
#include "azur/teleport.hpp"
#include "cabbird/plugin_support/spatial.hpp"
#include "cabbird/sdk/profile.hpp"
#include "cabbird/sdk/services/game_lifecycle.h"
#include "cabbird/sdk/services/il2cpp.h"
#include "cabbird/sdk/services/player_motion.h"

#include <windows.h>

#include <algorithm>
#include <array>
#include <charconv>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <memory>
#include <set>
#include <mutex>
#include <span>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

namespace {
using namespace cabbird::sdk;
using namespace cabbird::plugins;
using Clock = std::chrono::steady_clock;
using namespace std::chrono_literals;

#if defined(AZUR_ROUTE_CAPTURE)
constexpr bool kRoute = true;
constexpr std::string_view kContract = "azur.route-capture.v1", kId = "azur.route-capture",
                           kName = "SS_RouteCapture", kConfigId = "route-capture-settings",
                           kWindowId = "azur-route-capture";
#else
constexpr bool kRoute = false;
constexpr std::string_view kContract = "azur.capture.v1", kId = "azur.capture", kName = "SS_Capture",
                           kConfigId = "capture-settings", kWindowId = "azur-capture";
#endif
constexpr std::string_view kVersion = "0.4.2";
constexpr int kSpotMode = 5;
constexpr std::size_t kMaximumTargets = 40;
constexpr std::size_t kNameBytes = 64;
constexpr std::size_t kMaximumSpots = 500;
constexpr std::size_t kMaximumRouteFamilies = 64;
constexpr double kCoordinateLimit = 1000000.0;
constexpr auto kTickInterval = 200ms;
constexpr auto kGotoTimeout = 9s;
constexpr auto kPendingLimit = 6s;
constexpr double kArriveRadius = 6.0;

// Star knot cards on the JP client (common_item type 410). Names come from the locale.
constexpr std::array<std::uint32_t, 10> kCardIds{1000001, 1000002, 1000003, 1000004, 1000005,
                                                 1000006, 1000007, 1000008, 1000009, 1000091};
struct StatusText {
    const char* key;
    const char* english;
};
constexpr StatusText kCardNames[] = {
    {"card.1000001", "Ordinary card"}, {"card.1000002", "Curious card"},  {"card.1000003", "Precious card"},
    {"card.1000004", "Shining card"},  {"card.1000005", "Gilded card"},   {"card.1000006", "Superb card"},
    {"card.1000007", "Exquisite card"}, {"card.1000008", "Outstanding card"}, {"card.1000009", "Card 1000009"},
    {"card.1000091", "Prismatic card"}};
static_assert(std::size(kCardNames) == kCardIds.size());
// Cards the game can quick-produce (products 501001 / 501002 / 501003).
constexpr std::array<std::uint32_t, 3> kCraftCards{1000001, 1000002, 1000007};

constexpr std::array<int, 5> kModes{0, 1, 2, 5, 6};  // near, map, dex, spot, kill (capture.lua numbers)

// ---------------------------------------------------------------------------------------------
// Settings

struct Spot {
    std::int32_t scene{};
    double x{}, y{}, z{};
    bool operator==(const Spot&) const = default;
};
NLOHMANN_DEFINE_TYPE_NON_INTRUSIVE(Spot, scene, x, y, z)

struct Settings {
    int mode{0};
    int purpose{0};  // 0 capture only, 1 kill (specials are still captured unless recorded only)
    float radius{35.f};
    int waitSeconds{12};
    int weakenBoss{1};
    float hpPercent{15.f};
    int allowUnknown{1};
    std::uint32_t ball{0};          // 0 = automatic
    std::uint32_t allowedBalls{0};  // bit i = kCardIds[i]; 0 = every card
    float tpDelay{1.5f};
    float capDelay{3.f};
    int skipAir{0};
    int skipBoss{1};
    int pointOnce{1};
    int livePoints{1};
    int killNonSpecial{0};
    int killDexFull{0};
    int mapUnfilled{0};
    int requireCatchable{0};
    int muteToasts{1};
    int hideDamageText{1};  // the game's own damage number block, on while running
    int killOthers{0};
    int killSkipUnfilled{1};
    int skipSpecial{0};
    int killHits{10};  // hits per kill tick (each is a real, server-settled hit)
    int captureLimit{0};  // successful captures per run before stopping on its own; 0 = no limit
    int releaseWeak{0};   // release this run's captures that are not special and have no S+ aptitude
    int craftAuto{0};     // quick-produce star knot cards when they run low
    std::uint32_t craftItem{1000007};  // the card to produce (a quick-product recipe)
    int craftBelow{100};  // produce when fewer than this many are left, up to this many
    float killRadius{20.f};
    int killOnFull{0};
    int respawnSeconds{600};
    int spotSettleSeconds{10};
    // After landing at a stop, scans that started earlier than this never count as "nothing here";
    // slower PCs stream monsters in later.
    float spotLandSeconds{2.0f};
    // Scan load, both adjustable since PCs differ: the most game-thread time one scan step may take
    // (ms per tick), and the pause between two full route scans (s).
    float scanBudgetMs{2.0f};
    float scanGapSeconds{0.5f};
    int spotRadius{30};
    int resumeTimer{1};
    std::vector<std::string> targets;      // capture list
    std::vector<std::string> killTargets;  // kill list (specials are never killed)
    std::vector<Spot> spots;
    // Route planner (azur.route-capture).
    int routeMode{0};  // 0 by family, 1 by element, 2 every point on the map
    int routeFamily{-1};                // legacy single choice, moved into routeFamilies
    std::vector<int> routeFamilies;     // by family: every ticked family / evolution line
    int routeElement{1};
    int routeKinds{azur::kKiboWild | azur::kKiboFixed | azur::kKiboRandom};
    int routeLine{1};
    int routeTargets{1};  // planning also sets the name list to the planned kibo
    int routeAction{0};   // 0: planned kibo go to the capture list, 1: to the kill list
    bool operator==(const Settings&) const = default;
};
NLOHMANN_DEFINE_TYPE_NON_INTRUSIVE_WITH_DEFAULT(Settings, mode, purpose, radius, waitSeconds, weakenBoss, hpPercent, allowUnknown,
                                                ball, allowedBalls, tpDelay, capDelay, skipAir, skipBoss, pointOnce,
                                                livePoints, killNonSpecial, killDexFull, mapUnfilled, requireCatchable,
                                                muteToasts, hideDamageText, killOthers, killSkipUnfilled, skipSpecial, killHits,
                                                killRadius, killOnFull, respawnSeconds, spotSettleSeconds, spotLandSeconds, scanBudgetMs, scanGapSeconds, spotRadius, captureLimit,
                                                releaseWeak, craftAuto, craftItem, craftBelow,
                                                resumeTimer, targets, killTargets, spots, routeMode, routeFamily, routeFamilies,
                                                routeElement, routeKinds, routeLine, routeTargets, routeAction)

Json IntegerSchema(std::int64_t low, std::int64_t high) {
    return {{"type", "integer"}, {"minimum", low}, {"maximum", high}};
}

Json Schema() {
    const auto coordinate = NumberSchema(-kCoordinateLimit, kCoordinateLimit);
    const Json spot = ObjectSchema({{"scene", IntegerSchema(0, 2147483647)}, {"x", coordinate}, {"y", coordinate},
                                    {"z", coordinate}});
    return ObjectSchema({
        {"mode", IntegerSchema(0, 6)}, {"purpose", IntegerSchema(0, 1)}, {"radius", NumberSchema(5, 120)}, {"waitSeconds", IntegerSchema(1, 30)},
        {"weakenBoss", ToggleSchema()}, {"hpPercent", NumberSchema(5, 60)}, {"allowUnknown", ToggleSchema()},
        {"ball", IntegerSchema(0, 99999999)}, {"allowedBalls", IntegerSchema(0, 1023)},
        {"tpDelay", NumberSchema(0, 15)}, {"capDelay", NumberSchema(0, 60)}, {"skipAir", ToggleSchema()},
        {"skipBoss", ToggleSchema()}, {"pointOnce", ToggleSchema()}, {"livePoints", ToggleSchema()},
        {"killNonSpecial", ToggleSchema()}, {"killDexFull", ToggleSchema()}, {"mapUnfilled", ToggleSchema()},
        {"requireCatchable", ToggleSchema()}, {"muteToasts", ToggleSchema()}, {"hideDamageText", ToggleSchema()}, {"killOthers", ToggleSchema()},
        {"killSkipUnfilled", ToggleSchema()}, {"skipSpecial", ToggleSchema()}, {"killHits", IntegerSchema(1, 64)}, {"captureLimit", IntegerSchema(0, 9999)}, {"releaseWeak", ToggleSchema()}, {"craftAuto", ToggleSchema()},
        {"craftItem", {{"enum", Json::array({1000001, 1000002, 1000007})}}}, {"craftBelow", IntegerSchema(1, 9999)},
        {"killRadius", NumberSchema(5, 60)}, {"killOnFull", ToggleSchema()}, {"respawnSeconds", IntegerSchema(0, 7200)},
        {"spotSettleSeconds", IntegerSchema(2, 60)}, {"spotLandSeconds", NumberSchema(0, 15)},
        {"scanBudgetMs", NumberSchema(0.5, 10)}, {"scanGapSeconds", NumberSchema(0, 5)}, {"spotRadius", IntegerSchema(5, 500)},
        {"resumeTimer", ToggleSchema()},
        {"targets", {{"type", "array"}, {"maxItems", kMaximumTargets},
                     {"items", {{"type", "string"}, {"minLength", 1}, {"maxLength", kNameBytes}}}}},
        {"killTargets", {{"type", "array"}, {"maxItems", kMaximumTargets},
                         {"items", {{"type", "string"}, {"minLength", 1}, {"maxLength", kNameBytes}}}}},
        {"spots", {{"type", "array"}, {"maxItems", kMaximumSpots}, {"items", spot}}},
        {"routeMode", IntegerSchema(0, 2)}, {"routeFamily", IntegerSchema(-1, 100000)},
        {"routeFamilies", {{"type", "array"}, {"maxItems", kMaximumRouteFamilies}, {"items", IntegerSchema(0, 100000)}}},
        {"routeElement", IntegerSchema(0, 9)}, {"routeKinds", IntegerSchema(1, 15)}, {"routeLine", ToggleSchema()},
        {"routeTargets", ToggleSchema()}, {"routeAction", IntegerSchema(0, 1)}});
}

bool Valid(const Settings& s) {
    const auto toggles = {s.weakenBoss, s.allowUnknown, s.skipAir, s.skipBoss, s.pointOnce, s.livePoints,
                          s.killNonSpecial, s.killDexFull, s.mapUnfilled, s.requireCatchable, s.muteToasts, s.hideDamageText,
                          s.killOthers, s.killSkipUnfilled, s.skipSpecial, s.killOnFull, s.resumeTimer,
                          s.routeLine, s.routeTargets, s.releaseWeak, s.craftAuto};
    if (!std::all_of(toggles.begin(), toggles.end(), Toggle)) return false;
    if (std::find(kModes.begin(), kModes.end(), s.mode) == kModes.end()) return false;
    if (!Range(s.radius, 5, 120) || s.waitSeconds < 1 || s.waitSeconds > 30 || !Range(s.hpPercent, 5, 60) ||
        s.ball > 99999999 || s.allowedBalls > 1023 || !Range(s.tpDelay, 0, 15) || !Range(s.capDelay, 0, 60) ||
        s.killHits < 1 || s.killHits > 64 || s.captureLimit < 0 || s.captureLimit > 9999 || s.craftBelow < 1 || s.craftBelow > 9999 ||
        std::find(kCraftCards.begin(), kCraftCards.end(), s.craftItem) == kCraftCards.end() || !Range(s.killRadius, 5, 60) || s.respawnSeconds < 0 ||
        s.respawnSeconds > 7200 || s.spotSettleSeconds < 2 || s.spotSettleSeconds > 60 || !Range(s.spotLandSeconds, 0, 15) || !Range(s.scanBudgetMs, 0.5, 10) ||
        !Range(s.scanGapSeconds, 0, 5) || s.spotRadius < 5 ||
        s.spotRadius > 500 || s.targets.size() > kMaximumTargets || s.spots.size() > kMaximumSpots ||
        s.routeMode < 0 || s.routeMode > 2 || s.routeFamily < -1 || s.routeFamily > 100000 || s.routeElement < 0 ||
        s.routeElement > 9 || s.routeKinds < 1 || s.routeKinds > 15 || s.purpose < 0 || s.purpose > 1 ||
        s.routeFamilies.size() > kMaximumRouteFamilies || s.killTargets.size() > kMaximumTargets ||
        s.routeAction < 0 || s.routeAction > 1)
        return false;
    for (const auto family : s.routeFamilies)
        if (family < 0 || family > 100000) return false;
    for (const auto* list : {&s.targets, &s.killTargets})
        for (const auto& name : *list)
            if (name.empty() || name.size() > kNameBytes) return false;
    for (const auto& spot : s.spots)
        if (spot.scene < 0 || !Range(spot.x, -kCoordinateLimit, kCoordinateLimit) ||
            !Range(spot.y, -kCoordinateLimit, kCoordinateLimit) || !Range(spot.z, -kCoordinateLimit, kCoordinateLimit))
            return false;
    return true;
}

// ---------------------------------------------------------------------------------------------
// Context

// Localized text; member calls so the i18n checker sees every key.
struct Words {
    const Localizer* t{};
    std::string Text(std::string_view key, std::string_view english) const { return t->Text(key, english); }
    std::string Format(std::string_view key, std::string_view english,
                       std::initializer_list<std::string_view> arguments) const {
        return t->Format(key, english, std::span<const std::string_view>(arguments.begin(), arguments.size()));
    }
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

enum class Kind { Scan, Reset, Probe, Teleport, ClearSpecial };
struct Command {
    Kind kind{};
    azur::Vec3 target{};
};

// Game -> render.
struct View {
    bool world_ready{}, has_position{}, running{};
    std::int32_t world{};
    azur::Vec3 position{};
    std::string phase{"idle"}, status, error, probe;
    std::shared_ptr<const Json> snapshot;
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
    azur::KiboCatalog catalog;                              // immutable after Load
    std::unordered_map<std::string, std::string> zh_of_ja;  // immutable after Load
    std::unordered_map<std::string, std::string> ja_of_zh;  // immutable after Load
    // Catalog name (Japanese or Chinese) -> species ids (the game's pet id), immutable after Load.
    std::unordered_map<std::string, std::vector<std::int32_t>> species_of_name;
    std::string token;                                     // marks the Lua state this load has fed
    std::string title;

    // Render-owned.
    Settings settings;
    View shown;
    bool enabled_ui{};
    std::array<char, kNameBytes> manual{};
    bool add_kill{};  // the targets tab adds to the kill list
    std::array<char, kNameBytes> filter{};
    std::vector<azur::KiboFamily> families;
    std::int32_t families_world{-1};
    std::array<char, kNameBytes> route_filter{};
    std::vector<azur::KiboFamily> route_families;
    std::int32_t route_families_world{-1};
    int route_families_kinds{-1}, route_families_line{-1};
    std::string route_message;
    std::vector<Command> outbox;

    // Shared; render only try_locks.
    std::mutex lock;
    std::vector<Command> inbox;
    Settings published;
    std::uint64_t revision{1};
    View view;
    std::atomic<bool> enabled{};
    std::atomic<bool> stop_request{};  // the script asked to stop (capture limit); render clears enabled_ui
    std::atomic<std::int64_t> drawn_at{};

    // Game-owned.
    azur::Mover mover;
    azur::GroundTeleporter ground;
    azur::LuaBridge bridge;
    MotionHold hold;
    Settings s;
    std::uint64_t seen_revision{};
    View local;
    bool running{}, lua_ready{}, lua_synced{};
    std::string lua_targets, lua_points;  // what the Lua state holds
    Clock::time_point next_bind{}, next_tick{}, next_retry{}, next_points{}, next_snapshot{}, next_position{};
    Clock::time_point pending_since{}, goto_deadline{}, registry_at{};
    bool goto_pending{}, arrived{}, kill_switch{};
    Clock::time_point round_wait_until{};  // a finished round waits here for the respawn
    azur::Vec3 goto_target{};
    int slow_ticks{};
    std::int32_t points_world{-1};
    int points_skip_boss{-1};
    std::string static_points, live_points, points_text, points_error;
    std::size_t static_count{}, live_count{};
    int registry_ball{};
    // Lua note() sequence already written to the Cabbird log (the UI keeps only the latest lines).
    std::int64_t log_seq{};
    // Game-thread cost of the Lua calls, written to the log once a minute while running.
    struct Cost {
        std::int64_t calls{}, total_us{}, max_us{};
        void Add(std::int64_t us) { ++calls; total_us += us; max_us = std::max(max_us, us); }
    } tick_cost, snapshot_cost;
    Clock::time_point next_cost_log{};
};

void Log(Context& c, std::uint32_t level, std::string_view message) noexcept {
    if (!c.core || !c.core->log) return;
    try { c.core->log(c.core->user, level, StringView(message)); } catch (...) {}
}

std::int64_t NowMs() {
    return std::chrono::duration_cast<std::chrono::milliseconds>(Clock::now().time_since_epoch()).count();
}

std::string Quote(std::string_view value) {
    std::string out{"\""};
    for (const unsigned char byte : value) {
        if (byte == '"' || byte == '\\') { out += '\\'; out += static_cast<char>(byte); }
        else if (byte == '\n') out += "\\n";
        else if (byte == '\r') out += "\\r";
        else if (byte == '\t') out += "\\t";
        else if (byte < 32 || byte == 127) out += ' ';
        else out += static_cast<char>(byte);
    }
    out += '"';
    return out;
}

std::string Fixed(double value, int digits = 2) {
    char text[48]{};
    std::snprintf(text, sizeof(text), "%.*f", digits, value);
    return text;
}

const char* Bool(bool value) { return value ? "true" : "false"; }

std::string Display(const Context& c, const std::string& name) {
    const auto found = c.zh_of_ja.find(name);
    if (found == c.zh_of_ja.end() || found->second.empty() || found->second == name) return name;
    return found->second + " (" + name + ")";
}

// ---------------------------------------------------------------------------------------------
// Game: inputs for the state machine

// The game stores the last used card per account in PlayerPrefs; capture.lua uses it as the last
// fallback. Kibo read the TW key (manjuu\AzurPromilia); the JP client writes YostarJP\AzurPromiliaJP.
int ReadRegistryBall() {
    for (const auto* path : {L"Software\\YostarJP\\AzurPromiliaJP", L"Software\\manjuu\\AzurPromilia"}) {
        HKEY key{};
        if (RegOpenKeyExW(HKEY_CURRENT_USER, path, 0, KEY_READ, &key) != ERROR_SUCCESS) continue;
        int plain = 0, realtime = 0;
        wchar_t name[512]{};
        for (DWORD index = 0;; ++index) {
            DWORD length = static_cast<DWORD>(std::size(name)), type = 0, data = 0, size = sizeof(data);
            const auto status = RegEnumValueW(key, index, name, &length, nullptr, &type,
                                              reinterpret_cast<LPBYTE>(&data), &size);
            if (status == ERROR_NO_MORE_ITEMS) break;
            if (status != ERROR_SUCCESS || type != REG_DWORD) continue;
            const std::wstring_view view{name, length};
            if (view.find(L"LastUsedRealTimePetCatchBallId") != std::wstring_view::npos) realtime = static_cast<int>(data);
            else if (view.find(L"LastUsedPetCatchBallId") != std::wstring_view::npos) plain = static_cast<int>(data);
        }
        RegCloseKey(key);
        if (plain > 0 || realtime > 0) return plain > 0 ? plain : realtime;
    }
    return 0;
}

int RegistryBall(Context& c, Clock::time_point now) {
    if (now >= c.registry_at) {
        c.registry_at = now + 30s;
        c.registry_ball = ReadRegistryBall();
    }
    return c.registry_ball;
}

std::string BallsText(const Settings& s) {
    std::string text;
    for (std::size_t i = 0; i < kCardIds.size(); ++i) {
        if (!(s.allowedBalls & (1u << i))) continue;
        if (!text.empty()) text += ',';
        text += std::to_string(kCardIds[i]);
    }
    return text;
}

// A list name plus its catalog name in the other language: the route planner writes Japanese names,
// while the CN client shows Chinese ones (and the JP client Japanese), so a list must match both.
std::vector<std::string> WithAliases(const Context& c, const std::vector<std::string>& names) {
    std::vector<std::string> out;
    const auto add = [&](const std::string& name) {
        if (!name.empty() && std::find(out.begin(), out.end(), name) == out.end()) out.push_back(name);
    };
    for (const auto& name : names) {
        add(name);
        if (const auto zh = c.zh_of_ja.find(name); zh != c.zh_of_ja.end()) add(zh->second);
        if (const auto ja = c.ja_of_zh.find(name); ja != c.ja_of_zh.end()) add(ja->second);
    }
    return out;
}

// The capture and kill lists as species ids (as Cabbird RarityScan matches by the creature's own
// identity rather than its name). A list name the catalog does not know stays a name-only entry.
// Sets S.wantIds / S.killIds ({[id]=true}) and S.idNames (names that resolved to ids, which then
// match only by id when the creature's id is readable).
std::string ListIdsSource(const Context& c) {
    std::set<std::string> resolved;
    const auto ids = [&](const std::vector<std::string>& names) {
        std::set<std::int32_t> found;
        for (const auto& name : WithAliases(c, names)) {
            const auto hit = c.species_of_name.find(name);
            if (hit == c.species_of_name.end()) continue;
            resolved.insert(name);
            found.insert(hit->second.begin(), hit->second.end());
        }
        std::string out = "{";
        for (const auto id : found) out += "[" + std::to_string(id) + "]=true,";
        return out + "}";
    };
    std::string out = "S.wantIds=" + ids(c.s.targets) + " S.killIds=" + ids(c.s.killTargets) + " S.idNames={";
    for (const auto& name : resolved) out += "[" + Quote(name) + "]=true,";
    return out + "} ";
}

std::string TargetsText(const Context& c) {
    std::string text;
    for (const auto& name : WithAliases(c, c.s.targets)) {
        if (!text.empty()) text += '\n';
        text += name;
    }
    return text;
}

// The traversal the user picked (the old recorded points kill mode 6 is now mode 5 plus a kill list).
int Traversal(int mode) { return mode == 6 ? 5 : mode; }
// capture.lua mode. Capture and kill are chosen per kibo (capture list / kill list), not per mode.
int Mode(const Context& c) { return c.kill_switch ? 6 : Traversal(c.s.mode); }
bool SpotLike(int mode) { return mode == 5 || mode == 6; }

std::string SpotsText(const Context& c, std::int32_t world) {
    std::string text;
    for (const auto& spot : c.s.spots)
        if (spot.scene == world) text += "P|" + Fixed(spot.x, 3) + "|" + Fixed(spot.y, 3) + "|" + Fixed(spot.z, 3) + "\n";
    return text;
}

std::string Clean(std::string text) {
    std::replace_if(text.begin(), text.end(), [](char ch) { return ch == '|' || ch == '\n' || ch == '\r'; }, ' ');
    return text;
}

const char* KindName(std::uint32_t kind) {
    switch (kind) {
    case azur::kKiboFixed: return "FixedEnemies";
    case azur::kKiboRandom: return "RandomEnemies";
    case azur::kKiboBoss: return "AffixBoss";
    default: return "Wild";
    }
}

// Static points of the map from the catalog ("name|x|y|z|id|static|pet|kind"), ids = index + 1.
void BuildStatic(Context& c, std::int32_t world) {
    const int skip = c.s.skipBoss ? 1 : 0;
    if (c.points_world == world && c.points_skip_boss == skip) return;
    c.points_world = world;
    c.points_skip_boss = skip;
    c.static_points.clear();
    c.static_count = 0;
    const auto& points = c.catalog.Points();
    for (std::size_t i = 0; i < points.size(); ++i) {
        const auto& p = points[i];
        if (p.scene != world || (skip && p.kind == azur::kKiboBoss)) continue;
        const auto name = Clean(p.name_ja.empty() ? p.name_zh : p.name_ja);
        if (name.empty()) continue;
        c.static_points += name + "|" + Fixed(p.position.x) + "|" + Fixed(p.position.y) + "|" + Fixed(p.position.z) +
                           "|" + std::to_string(i + 1) + "|static|" + std::to_string(p.species) + "|" +
                           KindName(p.kind) + "\n";
        ++c.static_count;
    }
}

void RefreshPoints(Context& c, const azur::Managed& m, std::int32_t world, Clock::time_point now) {
    if (now < c.next_points) return;
    c.next_points = now + 3s;
    BuildStatic(c, world);
    c.live_points.clear();
    c.live_count = 0;
    c.points_error.clear();
    if (c.s.livePoints) {
        std::string result, error;
        if (!azur::EnsureLuaModule(m.Context(), c.bridge, azur::LuaModule::CapturePoints, error) ||
            !azur::LuaCall(m.Context(), c.bridge, "return __azur_capture_points.live(200)", result, error)) {
            c.points_error = error;
        } else if (result.starts_with("ERR|")) {
            c.points_error = result.substr(4);
        } else {
            c.live_points = std::move(result);
            if (!c.live_points.empty()) c.live_count = std::count(c.live_points.begin(), c.live_points.end(), '\n') + 1;
        }
    }
    c.points_text = c.static_points + c.live_points;
    if (c.static_count + c.live_count == 0 && c.points_error.empty())
        c.points_error = c.w.Text("points.empty", "This map has no kibo spawn points in the catalog");
}

// Inputs for a tick or snapshot chunk: the token check, then the targets and points arguments
// (nil when the Lua state already holds them).
struct Inputs {
    std::string prefix, targets{"nil"}, points{"nil"};
    std::string sent_targets, sent_points;
};

Inputs MakeInputs(Context& c, std::int32_t world, bool for_mode) {
    Inputs in;
    in.sent_targets = TargetsText(c);
    in.sent_points = for_mode && SpotLike(Mode(c)) ? SpotsText(c, world) : c.points_text;
    if (!c.lua_synced) {
        in.prefix = "local S = rawget(_G, '__azur_capture') S.azurToken = '" + c.token + "' ";
        in.targets = Quote(in.sent_targets);
        in.points = Quote(in.sent_points);
    } else {
        in.prefix = "local S = rawget(_G, '__azur_capture') if S.azurToken ~= '" + c.token +
                    "' then return 'resend' end ";
        if (in.sent_targets != c.lua_targets) in.targets = Quote(in.sent_targets);
        if (in.sent_points != c.lua_points) in.points = Quote(in.sent_points);
    }
    return in;
}

void Accept(Context& c, Inputs& in) {
    c.lua_targets = std::move(in.sent_targets);
    c.lua_points = std::move(in.sent_points);
    c.lua_synced = true;
}

// capture.lua S.tick, argument for argument as Kibo catch.cpp BuildTickSource.
std::string TickSource(Context& c, const Inputs& in, std::int32_t world, Clock::time_point now) {
    const auto& s = c.s;
    // The kill list goes in before every tick; a kibo that keeps failing capture is given up, never
    // killed (only the kill list kills).
    std::string out = in.prefix + "S.captureOnly=true S.captureLimit=" + std::to_string(s.captureLimit) +
                      " S.releaseWeak=" + Bool(s.releaseWeak) + " S.craftAuto=" + Bool(s.craftAuto) +
                      " S.craftItem=" + std::to_string(s.craftItem) + " S.craftBelow=" + std::to_string(s.craftBelow) +
                      " S.spotLandSeconds=" + Fixed(s.spotLandSeconds, 1) +
                      " S.hideDamage=" + Bool(s.hideDamageText) + " S.scanBudget=" + Fixed(s.scanBudgetMs / 1000.0, 4) + " S.scanGap=" + Fixed(s.scanGapSeconds, 2) +
                      " " + ListIdsSource(c) + "S.killWanted={";
    for (const auto& name : WithAliases(c, s.killTargets)) out += Quote(name) + ",";
    out += "} return S.tick(";
    const auto add = [&](std::string_view value) { out += value; out += ','; };
    add(std::to_string(Mode(c)));
    add(Fixed(s.radius, 1));
    add("5");
    add(std::to_string(s.waitSeconds));
    add(Bool(s.weakenBoss));
    add(Fixed(s.hpPercent, 1));
    add(Bool(s.allowUnknown));
    add(Bool(c.arrived));
    add(in.targets);
    add(in.points);
    add(std::to_string(RegistryBall(c, now)));
    add(std::to_string(s.ball));
    add(std::to_string(world));
    add(Fixed(s.tpDelay));
    add(Fixed(s.capDelay));
    add(Bool(s.skipAir));
    add(Quote(BallsText(s)));
    add(Bool(s.skipBoss));
    add(Bool(s.pointOnce));
    add("false");  // killNonSpecial: replaced by the kill list
    add("false");  // killDexFull
    add(Bool(s.mapUnfilled));
    add(Bool(s.requireCatchable));
    add(Bool(s.muteToasts));
    add(Bool(s.killOthers));
    add(Bool(s.killSkipUnfilled));
    add(std::to_string(s.respawnSeconds));
    add("true");   // verifyCapture
    add(std::to_string(s.spotRadius));
    add("0.5");    // spotStagger
    add("10");     // spotAttempts
    add("true");   // spotBatch
    add(Bool(s.resumeTimer));
    add("false");  // autoRelease (external script, not ported)
    add("false");  // autoCraft (external script, not ported)
    add("550");
    add("200");
    add("false");  // killOnFull: capture and kill are separate purposes now
    add(Fixed(s.killRadius, 1));
    add(std::to_string(s.spotSettleSeconds));
    add(Bool(s.skipSpecial));
    add(std::to_string(s.killHits));
    out += "false)";  // groupKill
    return out;
}

std::string ContextSource(Context& c, std::int32_t world, Clock::time_point now) {
    return "S.setContext(" + std::to_string(RegistryBall(c, now)) + "," + std::to_string(c.s.ball) + "," +
           std::to_string(world) + "," + Quote(BallsText(c.s)) + "," + Bool(c.running) + ") ";
}

// ---------------------------------------------------------------------------------------------
// Game: state machine (Kibo catch.cpp Tick)

void ReadyLua(Context& c, const azur::Managed& m) {
    std::string error;
    azur::Require(c.bridge.Bind(m.Context(), error), error);
    azur::Require(c.bridge.Started(m.Context(), error), error.empty() ? "Lua runtime has not started" : error);
    azur::Require(azur::EnsureLuaModule(m.Context(), c.bridge, azur::LuaModule::Capture, error), error);
    c.lua_ready = true;
}

void SetError(Context& c, std::string text, Clock::time_point now) {
    c.local.error = std::move(text);
    c.next_retry = now + 1s;
}

void StopCapture(Context& c, const azur::Managed& m) {
    c.running = false;
    c.goto_pending = c.arrived = c.kill_switch = false;
    c.slow_ticks = 0;
    if (!c.s.resumeTimer) c.round_wait_until = {};  // "keep the round countdown when stopped"
    if (c.lua_ready) {
        std::string ignored, error;
        azur::LuaCall(m.Context(), c.bridge,
                      "local S = rawget(_G, '__azur_capture') if S then S.stop() return S.setContext(0,0,0,'',false) end",
                      ignored, error);
    }
    if (c.ground.Bound()) c.ground.Cancel(m, c.hold);
    c.local.phase = "idle";
    c.local.status.clear();
    c.local.error.clear();
}

void Goto(Context& c, const azur::Managed& m, azur::Vec3 target, Clock::time_point now) {
    azur::Require(c.collision_mask >= 0, "The capture compatibility profile is unavailable");
    if (!c.ground.Bound()) c.ground.Bind(m, c.collision_mask);
    if (c.ground.Active()) c.ground.Cancel(m, c.hold);
    c.ground.Start(m, c.mover, c.hold, target, true, 200.f);
    c.goto_pending = true;
    c.arrived = false;
    c.goto_target = target;
    c.goto_deadline = now + kGotoTimeout;
}

void PollArrival(Context& c, const azur::Managed& m, Clock::time_point now) {
    if (!c.goto_pending) return;
    try {
        const auto p = c.mover.Position(m, c.mover.Controlled(m));
        const double dx = p.x - c.goto_target.x, dz = p.z - c.goto_target.z, dy = p.y - c.goto_target.y;
        if (std::sqrt(dx * dx + dz * dz) <= kArriveRadius && std::fabs(dy) <= 80.0) {
            c.goto_pending = false;
            c.arrived = true;
            c.local.status = c.w.Text("status.arrived", "Arrived at the target point");
            return;
        }
    } catch (const azur::ManagedError&) {}
    if (now >= c.goto_deadline) {
        // No retry: the state machine re-evaluates (map mode marks the point visited).
        c.goto_pending = false;
        c.arrived = true;
        c.local.status = c.w.Text("status.goto_timeout", "Teleport wait timed out; re-evaluating the target");
    }
}

bool ParseGoto(std::string_view text, azur::Vec3& out) {
    std::array<float, 3> values{};
    text.remove_prefix(5);
    for (std::size_t i = 0; i < values.size(); ++i) {
        const auto bar = text.find('|');
        const std::string part(text.substr(0, bar));
        char* end{};
        values[i] = std::strtof(part.c_str(), &end);
        if (part.empty() || end != part.c_str() + part.size() || !std::isfinite(values[i])) return false;
        if (i + 1 < values.size()) {
            if (bar == std::string_view::npos) return false;
            text.remove_prefix(bar + 1);
        }
    }
    out = {values[0], values[1], values[2]};
    return true;
}

void Directive(Context& c, const azur::Managed& m, const std::string& directive, Clock::time_point now) {
    c.local.error.clear();
    const std::string_view d = directive;
    if (d.starts_with("goto|")) {
        azur::Vec3 target{};
        if (!ParseGoto(d, target)) return SetError(c, c.w.Text("error.bad_target", "The target coordinates are invalid"), now);
        try {
            Goto(c, m, target, now);
        } catch (const std::exception& error) {
            c.arrived = true;  // let the script re-evaluate instead of retrying the same target
            return SetError(c, error.what(), now);
        }
        c.local.phase = "travel";
        c.local.status = c.w.Format("status.goto", "Going to {0}, {1}, {2}",
                                    {Fixed(target.x, 1), Fixed(target.y, 1), Fixed(target.z, 1)});
        return;
    }
    c.arrived = false;
    const auto after = [&](std::size_t prefix) { return std::string(d.substr(std::min(prefix, d.size()))); };
    if (d.starts_with("killmode|")) {
        // The pet box is full and "switch to kill" is on.
        c.kill_switch = true;
        const auto rest = after(9);
        const auto bar = rest.find('|');
        c.local.status = bar == std::string::npos ? rest : rest.substr(bar + 1);
        c.local.phase = "busy";
        return;
    }
    if (d.starts_with("wait|")) {
        // "wait|<seconds>|<message>": the script has closed the round; hold here until the respawn
        // wait is over instead of ticking again (the next tick would start the next round at once).
        const auto rest = after(5);
        const auto bar = rest.find('|');
        int seconds = 0;
        const auto digits = rest.substr(0, bar);
        std::from_chars(digits.data(), digits.data() + digits.size(), seconds);
        seconds = std::clamp(seconds, 0, 7200);
        c.round_wait_until = now + std::chrono::seconds(seconds);
        c.local.status = bar == std::string::npos ? rest : rest.substr(bar + 1);
        c.local.phase = "wait";
        c.next_tick = now + 1s;
        return;
    }
    if (d.starts_with("rescan")) {
        c.next_points = {};
        c.local.phase = "rescan";
        c.local.status = d.size() > 7 ? after(7) : c.w.Text("status.rescan", "All points visited; scanning again");
        return;
    }
    if (d.starts_with("busy|")) {
        c.local.phase = "busy";
        c.local.status = after(5);
        return;
    }
    if (d.starts_with("stop|")) {
        // The run reached its capture limit: stop here and keep the reason on screen.
        c.stop_request.store(true);
        c.enabled.store(false);
        StopCapture(c, m);
        c.local.status = after(5);
        return;
    }
    if (d.starts_with("release|") || d.starts_with("craft|")) {
        c.local.phase = "busy";
        c.local.status = c.w.Text("status.no_scripts", "Auto release and craft are not available in this plugin");
        return;
    }
    if (d.starts_with("idle")) {
        c.local.phase = "idle";
        c.local.status = d.size() > 5 ? after(5) : c.w.Text("status.idle", "Idle");
        return;
    }
    if (d.starts_with("ERR|")) {
        c.local.phase = "idle";
        return SetError(c, after(4), now);
    }
    c.local.phase = "idle";
    c.local.status = directive;
}

void CaptureTick(Context& c, const azur::Managed& m, std::int32_t world, Clock::time_point now) {
    if (c.ground.Active()) {
        if (c.pending_since == Clock::time_point{}) c.pending_since = now;
        else if (now - c.pending_since > kPendingLimit) {
            // A transfer that never lands would keep the player pinned.
            c.ground.Cancel(m, c.hold);
            c.pending_since = {};
            c.local.status = c.w.Text("status.pending_cancelled", "The teleport took too long and was cancelled");
        }
    } else {
        c.pending_since = {};
    }
    if (now < c.next_retry || now < c.next_tick) return;
    c.next_tick = now + kTickInterval;
    if (now < c.round_wait_until) {
        const auto left = std::chrono::duration_cast<std::chrono::seconds>(c.round_wait_until - now).count();
        c.local.phase = "wait";
        c.local.status = c.w.Format("status.round_wait", "Round finished; next round in {0}:{1} (the respawn interval counts from the start of the round)",
                                    {std::to_string(left / 60), (left % 60 < 10 ? "0" : "") + std::to_string(left % 60)});
        c.next_tick = now + 1s;
        return;
    }
    PollArrival(c, m, now);
    if (c.goto_pending || c.ground.Active()) {
        c.local.phase = "travel";
        return;
    }
    if (!SpotLike(Mode(c))) RefreshPoints(c, m, world, now);
    auto in = MakeInputs(c, world, true);
    const auto started = Clock::now();
    std::string directive, error;
    if (!azur::LuaCall(m.Context(), c.bridge, TickSource(c, in, world, now), directive, error)) {
        c.lua_synced = false;
        c.lua_ready = false;  // the game may have restarted Lua; load the module again
        return SetError(c, error.empty() ? c.w.Text("error.tick", "The capture state machine call failed") : error, now);
    }
    if (directive == "resend") {
        c.lua_synced = false;
        c.next_tick = now;
        return;
    }
    Accept(c, in);
    c.tick_cost.Add(std::chrono::duration_cast<std::chrono::microseconds>(Clock::now() - started).count());
    // Watchdog (Kibo): a tick over 2 s means a scan held the game thread; pause, and stop after three.
    const auto cost = std::chrono::duration_cast<std::chrono::milliseconds>(Clock::now() - started).count();
    if (cost > 2000) {
        ++c.slow_ticks;
        c.next_tick = Clock::now() + 5s;
        c.local.status = c.w.Format("status.slow", "A capture tick took {0} ms; pausing 5 s",
                                    {std::to_string(cost)});
        if (c.slow_ticks >= 3) {
            c.enabled.store(false);
            c.local.error = c.w.Text("error.slow", "Capture stopped after repeated slow ticks");
        }
        return;
    }
    if (cost < 500) c.slow_ticks = 0;
    Directive(c, m, directive, now);
}

// ---------------------------------------------------------------------------------------------
// Game: snapshot for the window

const Json& Array(const Json& j, const char* key);

// Writes the Lua log lines added since the last snapshot to the Cabbird runtime log on disk
// (logs/cabbird-runtime.jsonl), oldest first, so a whole run can be reviewed afterwards.
void ForwardLog(Context& c, const Json& document) {
    const auto seq = document.value("logSeq", std::int64_t{0});
    const auto& lines = Array(document, "log");
    // A reloaded Lua module restarts its sequence from zero.
    const auto fresh = seq >= c.log_seq ? seq - c.log_seq : seq;
    c.log_seq = seq;
    const auto count = static_cast<std::size_t>(std::min<std::int64_t>(fresh, static_cast<std::int64_t>(lines.size())));
    for (std::size_t i = count; i-- > 0;)
        if (lines[i].is_string()) Log(c, CABBIRD_CORE_LOG_LEVEL_V1_INFO, std::string(kName) + ": " + lines[i].get<std::string>());
}

std::string CostText(const Context::Cost& cost) {
    if (cost.calls == 0) return "0";
    return std::to_string(cost.calls) + " x " + Fixed(static_cast<double>(cost.total_us) / cost.calls / 1000.0, 2) +
           " ms, max " + Fixed(static_cast<double>(cost.max_us) / 1000.0, 1) + " ms";
}

// One line a minute: how long the state machine and the window snapshot held the game thread.
void LogCost(Context& c, const azur::Managed& m) {
    Log(c, CABBIRD_CORE_LOG_LEVEL_V1_INFO, std::string(kName) + ": perf tick " + CostText(c.tick_cost) +
                                               "; snapshot " + CostText(c.snapshot_cost));
    // The Lua side's own breakdown (slowest first), to see which step holds the game thread.
    std::string report, error;
    if (azur::LuaCall(m.Context(), c.bridge, "return __azur_capture.profReport()", report, error) && !report.empty())
        Log(c, CABBIRD_CORE_LOG_LEVEL_V1_INFO, std::string(kName) + ": perf lua " + report);
    c.tick_cost = {};
    c.snapshot_cost = {};
}

void Snapshot(Context& c, const azur::Managed& m, std::int32_t world, Clock::time_point now) {
    if (!c.running) RefreshPoints(c, m, world, now);
    auto in = MakeInputs(c, world, c.running);
    std::string source = in.prefix + ContextSource(c, world, now);
    if (in.targets != "nil" || in.points != "nil")
        source += "S.setInputs(" + (in.targets == "nil" ? std::string("nil") : in.targets) + "," +
                  (in.points == "nil" ? std::string("nil") : in.points) + ",nil) ";
    source += "return S.snapshot()";
    std::string text, error;
    if (!azur::LuaCall(m.Context(), c.bridge, source, text, error)) {
        c.lua_synced = false;
        c.lua_ready = false;
        c.local.error = error;
        return;
    }
    if (text == "resend") {
        c.lua_synced = false;
        return;
    }
    Accept(c, in);
    auto document = Json::parse(text, nullptr, false);
    if (!document.is_object()) return;
    ForwardLog(c, document);
    std::string records;
    if (azur::LuaCall(m.Context(), c.bridge, "return __azur_capture.exportSpecialRecords()", records, error)) {
        Json list = Json::array();
        std::size_t start = 0;
        while (start < records.size()) {
            auto end = records.find('\n', start);
            if (end == std::string::npos) end = records.size();
            const auto line = records.substr(start, end - start);
            start = end + 1;
            std::array<std::string, 5> parts;
            std::size_t from = 0, index = 0;
            for (; index < parts.size(); ++index) {
                const auto bar = line.find('|', from);
                parts[index] = line.substr(from, bar == std::string::npos ? std::string::npos : bar - from);
                if (bar == std::string::npos) break;
                from = bar + 1;
            }
            if (index < 4) continue;
            list.push_back({{"name", parts[0]}, {"kind", parts[1]}, {"x", std::atof(parts[2].c_str())},
                            {"y", std::atof(parts[3].c_str())}, {"z", std::atof(parts[4].c_str())}});
        }
        document["specialRecords"] = std::move(list);
    }
    document["staticPoints"] = c.static_count;
    document["livePoints"] = c.live_count;
    document["pointsError"] = c.points_error;
    document["registryBall"] = c.registry_ball;
    c.local.snapshot = std::make_shared<const Json>(std::move(document));
}

// ---------------------------------------------------------------------------------------------
// Game: commands and the frame callback

void Execute(Context& c, const azur::Managed& m, const Command& command, Clock::time_point now) {
    std::string result, error;
    switch (command.kind) {
    case Kind::Scan:
        azur::LuaCall(m.Context(), c.bridge, "return __azur_capture.refreshUi()", result, error);
        c.next_points = {};
        c.next_snapshot = {};
        c.local.status = c.w.Text("status.scan", "Refreshing nearby kibo");
        break;
    case Kind::Reset:
        azur::LuaCall(m.Context(), c.bridge, "return __azur_capture.reset()", result, error);
        c.next_points = {};
        c.next_snapshot = {};
        c.local.phase = "idle";
        c.local.status.clear();
        c.local.error.clear();
        break;
    case Kind::Probe:
        if (azur::LuaCall(m.Context(), c.bridge, "return __azur_capture.probe()", result, error))
            c.local.probe = result.starts_with("ok|") ? result.substr(3) : result;
        else
            c.local.probe = error;
        c.next_snapshot = {};
        break;
    case Kind::Teleport:
        Goto(c, m, command.target, now);
        c.goto_pending = false;  // a manual jump is not a capture target
        c.local.status = c.w.Text("status.teleported", "Teleporting to the point");
        c.next_tick = now + 1500ms;
        break;
    case Kind::ClearSpecial:
        azur::LuaCall(m.Context(), c.bridge, "return __azur_capture.clearSpecialRecords()", result, error);
        c.next_snapshot = {};
        break;
    }
    if (!error.empty()) c.local.error = error;
}

CabbirdStatusV1 CABBIRD_CALL Work(void* raw, const CabbirdIl2CppApiV1* api) noexcept {
    auto& c = *static_cast<Context*>(raw);
    std::vector<Command> work;
    {
        std::scoped_lock guard(c.lock);
        work.swap(c.inbox);
        if (c.seen_revision != c.revision) {
            const bool was_skip = c.s.skipBoss != c.published.skipBoss;
            const int old_mode = c.s.mode, old_purpose = c.s.purpose;
            c.s = c.published;
            c.seen_revision = c.revision;
            if (was_skip) c.points_world = -1;
            if (old_mode != c.s.mode || old_purpose != c.s.purpose) c.kill_switch = false;
        }
    }
    try {
        if (!api || api->struct_size < sizeof(*api) || api->api_version != 1) return Status(CABBIRD_STATUS_V1_UNAVAILABLE);
        const azur::Runtime runtime(*api);
        const azur::Managed m(runtime);
        const auto now = Clock::now();
        if (!c.mover.Bound()) {
            if (now < c.next_bind) return Ok();
            try {
                c.mover.Bind(m);
            } catch (const std::exception& error) {
                c.next_bind = now + 1s;
                c.local.error = error.what();
                return Ok();
            }
        }
        if (c.ground.Active()) {
            try { c.ground.Tick(m, c.mover, c.hold); }
            catch (const std::exception& error) { c.local.error = error.what(); }
        }
        c.local.world_ready = c.mover.WorldReady(m);
        if (!c.local.world_ready) {
            if (c.running) StopCapture(c, m);
            c.local.status = c.w.Text("status.no_world", "Waiting for the big world");
            return Ok();
        }
        const auto world = c.mover.CurrentWorld(m);
        if (world != c.local.world) {
            // A new map: rebuild points right away and give the scene a moment to stream in.
            c.next_points = {};
            if (c.local.world != 0 && c.running) c.next_tick = now + 3s;
        }
        c.local.world = world;
        if (now >= c.next_position) {
            c.next_position = now + 250ms;
            try {
                c.local.position = c.mover.Position(m, c.mover.Controlled(m));
                c.local.has_position = true;
            } catch (const std::exception&) { c.local.has_position = false; }
        }
        if (!c.lua_ready) {
            try {
                ReadyLua(c, m);
            } catch (const std::exception& error) {
                c.local.error = error.what();
                return Ok();
            }
        }
        for (const auto& command : work) {
            try { Execute(c, m, command, now); }
            catch (const std::exception& error) { c.local.error = error.what(); }
        }
        const bool want = c.enabled.load() && !c.stop_request.load();
        if (want && !c.running) {
            c.running = true;
            c.next_tick = now;
            c.slow_ticks = 0;
            c.tick_cost = {};
            c.snapshot_cost = {};
            c.next_cost_log = now + 60s;
            c.local.error.clear();
        } else if (!want && c.running) {
            StopCapture(c, m);
        }
        if (c.running) {
            try { CaptureTick(c, m, world, now); }
            catch (const std::exception& error) { SetError(c, error.what(), now); }
        }
        const bool visible = NowMs() - c.drawn_at.load() < 1000;
        if (visible && now >= c.next_snapshot) {
            c.next_snapshot = now + 500ms;
            const auto started = Clock::now();
            try { Snapshot(c, m, world, now); }
            catch (const std::exception& error) { c.local.error = error.what(); }
            c.snapshot_cost.Add(std::chrono::duration_cast<std::chrono::microseconds>(Clock::now() - started).count());
        }
        if (c.running && now >= c.next_cost_log) {
            if (c.next_cost_log != Clock::time_point{}) LogCost(c, m);
            c.next_cost_log = now + 60s;
        }
        return Ok();
    } catch (...) {
        c.lua_ready = false;
        c.lua_synced = false;
        return Status(CABBIRD_STATUS_V1_FAILED);
    }
}

void CABBIRD_CALL Update(void* raw, double) noexcept {
    auto& c = *static_cast<Context*>(raw);
    try {
        c.hold.KeepSampled();
        c.hold.Maintain();
        bool pending{};
        {
            std::scoped_lock guard(c.lock);
            pending = !c.inbox.empty() || c.seen_revision != c.revision;
        }
        const bool visible = NowMs() - c.drawn_at.load() < 1000;
        if (!pending && !c.enabled.load() && !c.running && !c.ground.Active() && !visible) return;
        const auto status = c.il2cpp->with_runtime(c.il2cpp->user, Work, &c);
        if (!Succeeded(status)) c.local.has_position = false;
        c.local.running = c.running;
        std::scoped_lock guard(c.lock);
        c.view = c.local;
    } catch (...) {}
}

CabbirdStatusV1 CABBIRD_CALL CleanupWork(void* raw, const CabbirdIl2CppApiV1* api) noexcept {
    auto& c = *static_cast<Context*>(raw);
    try {
        if (!api || api->struct_size < sizeof(*api) || api->api_version != 1) return Status(CABBIRD_STATUS_V1_UNAVAILABLE);
        const azur::Runtime runtime(*api);
        const azur::Managed m(runtime);
        StopCapture(c, m);
        if (c.bridge.Bound()) {
            // The toast wrappers live in the game's Lua VM; put the game's functions back.
            std::string ignored, error;
            azur::LuaCall(m.Context(), c.bridge,
                          "local S = rawget(_G, '__azur_capture') if S and S.restoreToasts then return S.restoreToasts() end",
                          ignored, error);
        }
        return Ok();
    } catch (...) { return Status(CABBIRD_STATUS_V1_FAILED); }
}

CabbirdStatusV1 CABBIRD_CALL Cleanup(void* raw) noexcept {
    auto& c = *static_cast<Context*>(raw);
    c.enabled.store(false);
    const auto status = c.lua_ready || c.ground.Active() ? c.il2cpp->with_runtime(c.il2cpp->user, CleanupWork, &c) : Ok();
    c.hold.Release();
    return status;
}

// ---------------------------------------------------------------------------------------------
// UI

const Json& Empty() {
    static const Json value = Json::object();
    return value;
}

std::string Str(const Json& j, const char* key) {
    const auto it = j.find(key);
    return it != j.end() && it->is_string() ? it->get<std::string>() : std::string{};
}
double Num(const Json& j, const char* key) {
    const auto it = j.find(key);
    return it != j.end() && it->is_number() ? it->get<double>() : 0.0;
}
bool Flag(const Json& j, const char* key) {
    const auto it = j.find(key);
    return it != j.end() && it->is_boolean() && it->get<bool>();
}
const Json& Array(const Json& j, const char* key) {
    static const Json empty = Json::array();
    const auto it = j.find(key);
    return it != j.end() && it->is_array() ? *it : empty;
}

std::string CardName(const Context& c, std::uint32_t id) {
    for (std::size_t i = 0; i < kCardIds.size(); ++i)
        if (kCardIds[i] == id) return c.text.Text(kCardNames[i].key, kCardNames[i].english);
    return std::to_string(id);
}

void Text(Context& c, const std::string& text) { c.ui->text(c.ui->user, StringView(text)); }
void Wrapped(Context& c, const std::string& text) { c.ui->text_wrapped(c.ui->user, StringView(text)); }
bool Button(Context& c, const std::string& label, bool enabled = true) {
    return c.ui->button_enabled(c.ui->user, StringView(label), 0, 0, enabled ? 1 : 0) != 0;
}
bool Selected(Context& c, const std::string& label, bool selected) {
    const auto* ui = c.ui;
    return ui->button_selected ? ui->button_selected(ui->user, StringView(label), 0, 0, selected, 1) != 0
                               : ui->button(ui->user, StringView((selected ? "> " : "") + label), 0, 0) != 0;
}
void SameLine(Context& c) { c.ui->same_line(c.ui->user, 0, -1); }
void Check(Context& c, const std::string& label, int& value) { c.ui->checkbox(c.ui->user, StringView(label), &value); }
void Slider(Context& c, const std::string& label, float& value, float low, float high) {
    c.ui->set_next_item_width(c.ui->user, 200);
    c.ui->slider_float(c.ui->user, StringView(label), &value, low, high);
    value = std::clamp(value, low, high);
}
void SliderInt(Context& c, const std::string& label, int& value, int low, int high) {
    float temporary = static_cast<float>(value);
    Slider(c, label, temporary, static_cast<float>(low), static_cast<float>(high));
    value = static_cast<int>(std::lround(temporary));
}
void Cell(Context& c, const std::string& text) {
    c.ui->table_next_column(c.ui->user);
    Text(c, text);
}

// Adds to the capture or the kill list; a name lives in one list only.
bool AddTarget(Context& c, std::string name, bool kill) {
    while (!name.empty() && (name.back() == ' ' || name.back() == '\t')) name.pop_back();
    while (!name.empty() && (name.front() == ' ' || name.front() == '\t')) name.erase(name.begin());
    if (name.empty() || name.size() > kNameBytes) return false;
    auto& targets = kill ? c.settings.killTargets : c.settings.targets;
    auto& other = kill ? c.settings.targets : c.settings.killTargets;
    if (std::find(targets.begin(), targets.end(), name) != targets.end() || targets.size() >= kMaximumTargets)
        return false;
    std::erase(other, name);
    targets.push_back(std::move(name));
    return true;
}
bool Listed(const Context& c, const std::string& name) {
    const auto& s = c.settings;
    return std::find(s.targets.begin(), s.targets.end(), name) != s.targets.end() ||
           std::find(s.killTargets.begin(), s.killTargets.end(), name) != s.killTargets.end();
}

std::string PhaseLabel(Context& c, const std::string& phase) {
    if (phase == "travel") return c.w.Text("phase.travel", "Travelling");
    if (phase == "busy") return c.w.Text("phase.busy", "Working");
    if (phase == "rescan") return c.w.Text("phase.rescan", "Rescanning");
    if (phase == "wait") return c.w.Text("phase.wait", "Waiting for the respawn");
    return c.w.Text("phase.idle", "Idle");
}

float WindowWidth(Context& c) {
    float width{}, height{};
    if (c.ui->get_window_size) c.ui->get_window_size(c.ui->user, &width, &height);
    return width;
}

// Fixed top area (Gemini 04): start/stop + state, traversal modes, route summary, conflict note,
// target and card, counters, error.
void DrawHeader(Context& c, const Json& snap) {
    const auto& v = c.shown;
    auto& s = c.settings;
    const float width = WindowWidth(c);
    const auto stops = std::count_if(s.spots.begin(), s.spots.end(), [&](const Spot& spot) { return spot.scene == v.world; });
    const bool spotMode = Traversal(s.mode) == 5;
    const bool listsEmpty = s.targets.empty() && s.killTargets.empty();
    std::string blocked;
    if (!v.world_ready) blocked = c.w.Text("status.no_world", "Waiting for the big world");
    else if (spotMode && stops == 0) blocked = c.w.Text("route.no_stops", "▲ This map has no stops yet: plan them in the Route tab");
    else if (spotMode && listsEmpty) blocked = c.w.Text("targets.none", "▲ Add kibo to capture or kill in the Targets tab");
    if (c.enabled_ui) {
        if (Button(c, c.w.Text("button.stop", "Stop") + "##run")) c.enabled_ui = false;
    } else if (Button(c, c.w.Text("button.start", "Start") + "##run", blocked.empty())) {
        c.enabled_ui = true;
    }
    if (width >= 460) SameLine(c);
    Wrapped(c, std::string(c.enabled_ui ? "● " : "○ ") + "【" + PhaseLabel(c, v.phase) + "】" +
                   (v.world_ready ? v.status : std::string{}));
    // Traversal: nearby / whole map / dex unfinished / route (recorded points).
    const std::array<std::string, 4> names{c.w.Text("mode.near", "Nearby"), c.w.Text("mode.map", "Whole map"),
                                           c.w.Text("mode.dex", "Dex unfinished"), c.w.Text("mode.route", "Route")};
    constexpr std::array<int, 4> modes{0, 1, 2, 5};
    if (c.ui->begin_table(c.ui->user, StringView("modes"), 4, 0, 0, 0)) {
        c.ui->table_next_row(c.ui->user);
        for (std::size_t i = 0; i < modes.size(); ++i) {
            c.ui->table_next_column(c.ui->user);
            if (Selected(c, names[i] + "##mode" + std::to_string(i), Traversal(s.mode) == modes[i])) s.mode = modes[i];
        }
        c.ui->end_table(c.ui->user);
    }
    if (spotMode)
        Text(c, c.w.Format("route.summary", "Route on map {0}: {1} stops", {std::to_string(v.world), std::to_string(stops)}));
    if (!blocked.empty() && !c.enabled_ui) Wrapped(c, blocked);
    Wrapped(c, c.w.Text("warning.exclusive_route", "▲ Do not run Kibo / RarityScan capture, SS_KiboRoute or a kill aura at the same time"));
    // Target and card.
    const auto& target = snap.contains("target") && snap["target"].is_object() ? snap["target"] : Empty();
    const auto targetText = target.empty() ? c.w.Text("overview.no_target", "Target: none")
                                           : c.w.Format("overview.target", "Target: {0}  dex {1}",
                                                        {Display(c, Str(target, "name")),
                                                         target.contains("dex") && target["dex"].is_number()
                                                             ? std::to_string(target["dex"].get<int>()) : std::string("?")});
    const auto ball = static_cast<std::uint32_t>(Num(snap, "ball"));
    const auto cardText = c.w.Format("header.card", "Card: {0} x{1}",
                                     {ball ? CardName(c, ball) : c.w.Text("overview.no_ball", "none"),
                                      std::to_string(static_cast<int>(Num(snap, "ballCount")))});
    if (width >= 460) Wrapped(c, targetText + "  |  " + cardText);
    else { Wrapped(c, targetText); Wrapped(c, cardText); }
    // Counters: attempts / ok / failed / kills, 4 columns or 2x2 in a narrow window.
    const auto& stats = snap.contains("stats") && snap["stats"].is_object() ? snap["stats"] : Empty();
    const std::array<std::string, 4> cells{
        c.w.Format("stat.attempt", "Attempts {0}", {std::to_string(static_cast<int>(Num(stats, "attempt")))}),
        c.w.Format("stat.ok", "Caught {0}", {std::to_string(static_cast<int>(Num(stats, "ok")))}),
        c.w.Format("stat.fail", "Failed {0}", {std::to_string(static_cast<int>(Num(stats, "fail")))}),
        c.w.Format("stat.kill", "Killed {0}", {std::to_string(static_cast<int>(Num(snap, "killCount")))})};
    const int columns = width >= 440 ? 4 : 2;
    if (c.ui->begin_table(c.ui->user, StringView("header-stats"), columns, 0, 0, 0)) {
        for (std::size_t i = 0; i < cells.size(); ++i) {
            if (i % static_cast<std::size_t>(columns) == 0) c.ui->table_next_row(c.ui->user);
            c.ui->table_next_column(c.ui->user);
            Text(c, cells[i]);
        }
        c.ui->end_table(c.ui->user);
    }
    const int released = static_cast<int>(Num(stats, "released")), crafted = static_cast<int>(Num(stats, "crafted"));
    if (released > 0 || crafted > 0)
        Text(c, c.w.Format("stat.upkeep", "Released {0}  cards crafted {1}", {std::to_string(released), std::to_string(crafted)}));
    if (!v.error.empty()) Wrapped(c, "! " + v.error);
    c.ui->separator(c.ui->user);
}

void DrawOverview(Context& c, const Json& snap) {
    const auto& target = snap.contains("target") && snap["target"].is_object() ? snap["target"] : Empty();
    if (!target.empty()) {
        const auto dex = target.contains("dex") && target["dex"].is_number() ? std::to_string(target["dex"].get<int>()) : "?";
        Text(c, c.w.Format("overview.target", "Target: {0}  dex {1}", {Display(c, Str(target, "name")), dex}));
    } else {
        Text(c, c.w.Text("overview.no_target", "Target: none"));
    }
    const auto ball = static_cast<std::uint32_t>(Num(snap, "ball"));
    Text(c, c.w.Format("overview.ball", "Card: {0} x{1} ({2})",
                       {ball ? CardName(c, ball) : c.w.Text("overview.no_ball", "none"),
                        std::to_string(static_cast<int>(Num(snap, "ballCount"))), Str(snap, "ballSource")}));
    const auto& stats = snap.contains("stats") && snap["stats"].is_object() ? snap["stats"] : Empty();
    Text(c, c.w.Format("overview.stats", "Attempts {0}  ok {1}  failed {2}  kills {3}  teleports {4}",
                       {std::to_string(static_cast<int>(Num(stats, "attempt"))),
                        std::to_string(static_cast<int>(Num(stats, "ok"))),
                        std::to_string(static_cast<int>(Num(stats, "fail"))),
                        std::to_string(static_cast<int>(Num(snap, "killCount"))),
                        std::to_string(static_cast<int>(Num(snap, "tpCount")))}));
    if (!Str(stats, "last").empty()) Wrapped(c, c.w.Format("overview.last", "Last: {0}", {Str(stats, "last")}));
    if (!Str(snap, "special").empty()) Text(c, c.w.Format("overview.special", "Specials: {0}", {Str(snap, "special")}));
    Text(c, c.w.Format("overview.protocol", "Protocol: {0}", {Str(snap, "capStage")}));
    if (!Str(snap, "capError").empty()) Wrapped(c, "! " + Str(snap, "capError"));
    Text(c, c.w.Format("overview.points", "Map {0}: {1} spawn points, {2} loaded kibo",
                       {std::to_string(c.shown.world), std::to_string(static_cast<int>(Num(snap, "staticPoints"))),
                        std::to_string(static_cast<int>(Num(snap, "livePoints")))}));
    if (!Str(snap, "pointsError").empty()) Wrapped(c, "! " + Str(snap, "pointsError"));
    if (!Str(snap, "scanError").empty()) Wrapped(c, "! " + Str(snap, "scanError"));
    c.ui->separator(c.ui->user);
    if (Button(c, c.w.Text("action.scan", "Refresh nearby"))) c.outbox.push_back({Kind::Scan});
    SameLine(c);
    if (Button(c, c.w.Text("action.reset", "Reset visits and counters"))) c.outbox.push_back({Kind::Reset});
    SameLine(c);
    if (Button(c, c.w.Text("action.probe", "Diagnose dex and cards"))) c.outbox.push_back({Kind::Probe});
}

void DrawTargets(Context& c) {
    auto& s = c.settings;
    Wrapped(c, c.w.Text("targets.hint", "Capture list: captured. Kill list: killed. Shiny and special kibo are always "
                                        "captured. Names match by substring"));
    // One table per list: name, move to the other list, remove.
    const auto list = [&](std::vector<std::string>& names, bool kill) {
        Text(c, kill ? c.w.Format("targets.kill_count", "Kill list ({0}/{1})",
                                  {std::to_string(names.size()), std::to_string(kMaximumTargets)})
                     : c.w.Format("targets.capture_count", "Capture list ({0}/{1})",
                                  {std::to_string(names.size()), std::to_string(kMaximumTargets)}));
        SameLine(c);
        const std::string tag = kill ? "k" : "c";
        if (Button(c, c.w.Text("targets.clear", "Clear") + "##clear" + tag, !names.empty())) names.clear();
        if (names.empty() || !c.ui->begin_table(c.ui->user, StringView("targets-" + tag), 3, 0, 0, 0)) return;
        for (std::size_t i = 0; i < names.size(); ++i) {
            c.ui->table_next_row(c.ui->user);
            Cell(c, Display(c, names[i]));
            c.ui->table_next_column(c.ui->user);
            const auto move = kill ? c.w.Text("targets.to_capture", "To capture") : c.w.Text("targets.to_kill", "To kill");
            if (Button(c, move + "##m" + tag + std::to_string(i))) {
                const auto name = names[i];
                if (AddTarget(c, name, !kill)) break;
            }
            c.ui->table_next_column(c.ui->user);
            if (Button(c, c.w.Text("targets.remove", "Remove") + "##r" + tag + std::to_string(i))) {
                names.erase(names.begin() + static_cast<std::ptrdiff_t>(i));
                break;
            }
        }
        c.ui->end_table(c.ui->user);
    };
    list(s.targets, false);
    list(s.killTargets, true);
    c.ui->separator(c.ui->user);
    Text(c, c.w.Text("targets.add_to", "Add to"));
    SameLine(c);
    if (Selected(c, c.w.Text("targets.add_capture", "Capture list") + "##addc", !c.add_kill)) c.add_kill = false;
    SameLine(c);
    if (Selected(c, c.w.Text("targets.add_kill", "Kill list") + "##addk", c.add_kill)) c.add_kill = true;
    auto& targets = c.add_kill ? s.killTargets : s.targets;
    c.ui->separator(c.ui->user);
    c.ui->set_next_item_width(c.ui->user, 200);
    c.ui->input_text(c.ui->user, StringView(c.w.Text("targets.manual", "Name") + "##manual"), c.manual.data(),
                     c.manual.size(), 0);
    SameLine(c);
    if (Button(c, c.w.Text("targets.add", "Add") + "##manual") && AddTarget(c, c.manual.data(), c.add_kill))
        c.manual.fill(0);
    c.ui->separator(c.ui->user);
    Text(c, c.w.Text("targets.catalog", "Kibo of this map"));
    if (c.families_world != c.shown.world) {
        c.families = c.catalog.Families(c.shown.world, azur::kKiboWild | azur::kKiboFixed | azur::kKiboRandom |
                                                           azur::kKiboBoss);
        c.families_world = c.shown.world;
    }
    c.ui->set_next_item_width(c.ui->user, 200);
    c.ui->input_text(c.ui->user, StringView(c.w.Text("targets.filter", "Search") + "##filter"), c.filter.data(),
                     c.filter.size(), 0);
    const std::string_view filter = c.filter.data();
    if (c.ui->begin_child(c.ui->user, StringView("families"), 0, 220, 0)) {
        for (const auto& row : c.families) {
            const auto name = row.name_zh + (row.name_ja.empty() ? "" : " (" + row.name_ja + ")");
            if (!filter.empty() && name.find(filter) == std::string::npos) continue;
            const auto key = row.name_ja.empty() ? row.name_zh : row.name_ja;
            const bool chosen = std::find(targets.begin(), targets.end(), key) != targets.end();
            if (Button(c, c.w.Text("targets.add", "Add") + "##f" + std::to_string(row.family), !chosen)) AddTarget(c, key, c.add_kill);
            SameLine(c);
            Text(c, "#" + std::to_string(row.family) + " " + name + "  x" + std::to_string(row.count));
        }
    }
    c.ui->end_child(c.ui->user);
}

void DrawNearby(Context& c, const Json& snap) {
    if (Button(c, c.w.Text("action.scan", "Refresh nearby"))) c.outbox.push_back({Kind::Scan});
    const auto& nearby = Array(snap, "near");
    if (nearby.empty()) Text(c, c.w.Text("near.empty", "No kibo nearby"));
    else if (c.ui->begin_table(c.ui->user, StringView("near"), 7, 0, 0, 0)) {
        c.ui->table_next_row(c.ui->user);
        Cell(c, c.w.Text("near.name", "Name"));
        Cell(c, c.w.Text("near.distance", "Distance"));
        Cell(c, c.w.Text("near.dex", "Dex"));
        Cell(c, c.w.Text("near.hp", "HP"));
        Cell(c, c.w.Text("near.flags", "Flags"));
        Cell(c, c.w.Text("near.done", "Done"));
        Cell(c, "");
        int index = 0;
        for (const auto& row : nearby) {
            if (!row.is_object()) continue;
            c.ui->table_next_row(c.ui->user);
            const auto name = Str(row, "name");
            Cell(c, Display(c, name));
            Cell(c, Fixed(Num(row, "dist"), 0) + "m");
            Cell(c, row.contains("dex") && row["dex"].is_number() ? std::to_string(row["dex"].get<int>()) : "?");
            const double total = Num(row, "totalHp");
            Cell(c, total > 0 ? Fixed(100.0 * Num(row, "hp") / total, 0) + "%" : "-");
            std::string flags;
            if (Flag(row, "boss")) flags += c.w.Text("near.boss", "Boss") + " ";
            if (!Flag(row, "catchable")) flags += c.w.Text("near.not_catchable", "Not catchable");
            Cell(c, flags);
            Cell(c, Flag(row, "visited") ? c.w.Text("yes", "Yes") : "");
            c.ui->table_next_column(c.ui->user);
            if (Button(c, c.w.Text("near.add_capture", "Capture") + "##nc" + std::to_string(index),
                       !Listed(c, name) && !name.empty()))
                AddTarget(c, name, false);
            SameLine(c);
            if (Button(c, c.w.Text("near.add_kill", "Kill") + "##nk" + std::to_string(index++),
                       !Listed(c, name) && !name.empty()))
                AddTarget(c, name, true);
        }
        c.ui->end_table(c.ui->user);
    }
    c.ui->separator(c.ui->user);
    Text(c, c.w.Text("points.title", "Nearest spawn points"));
    const auto& points = Array(snap, "pointList");
    if (!points.empty() && c.ui->begin_table(c.ui->user, StringView("points"), 3, 0, 0, 0)) {
        for (const auto& row : points) {
            if (!row.is_object()) continue;
            c.ui->table_next_row(c.ui->user);
            Cell(c, Display(c, Str(row, "name")));
            Cell(c, Fixed(Num(row, "dist"), 0) + "m");
            Cell(c, Flag(row, "visited") ? c.w.Text("points.visited", "Visited") : "");
        }
        c.ui->end_table(c.ui->user);
    }
}

std::string KindLabel(Context& c, std::uint32_t kind) {
    switch (kind) {
    case azur::kKiboWild: return c.w.Text("route.kind.wild", "wild");
    case azur::kKiboFixed: return c.w.Text("route.kind.fixed", "enemy");
    case azur::kKiboRandom: return c.w.Text("route.kind.random", "random enemy");
    default: return c.w.Text("route.kind.boss", "boss");
    }
}

// Route tab (azur.route-capture): plans the recorded points of this map from the spawn catalog.
void DrawRoutePlanner(Context& c) {
    const auto* ui = c.ui;
    auto& s = c.settings;
    const auto& v = c.shown;
    if (s.routeFamilies.empty() && s.routeFamily >= 0) s.routeFamilies.push_back(s.routeFamily);
    s.routeFamily = -1;
    Text(c, c.w.Text("route.step1", "Step 1: choose what to plan"));
    const std::array<std::string, 3> modes{c.w.Text("route.mode.family", "By family"),
                                           c.w.Text("route.mode.element", "By element"),
                                           c.w.Text("route.mode.all", "Whole map")};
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
    if (s.routeMode == 0) {
        int line = s.routeLine;
        Check(c, c.w.Text("route.line", "Whole evolution line (without leader forms and bosses)"), line);
        if ((line != 0) != (s.routeLine != 0)) s.routeFamilies.clear();
        s.routeLine = line ? 1 : 0;
        if (c.route_families_world != v.world || c.route_families_kinds != s.routeKinds ||
            c.route_families_line != s.routeLine) {
            c.route_families = c.catalog.Families(v.world, static_cast<std::uint32_t>(s.routeKinds), s.routeLine != 0);
            c.route_families_world = v.world;
            c.route_families_kinds = s.routeKinds;
            c.route_families_line = s.routeLine;
        }
        ui->set_next_item_width(ui->user, -1);
        ui->input_text(ui->user, StringView("##route-filter"), c.route_filter.data(), c.route_filter.size(), 0);
        const std::string_view filter = c.route_filter.data();
        // Several families / evolution lines can be ticked; the ones on this map count.
        std::size_t ticked = 0;
        for (const auto& row : c.route_families)
            if (std::find(s.routeFamilies.begin(), s.routeFamilies.end(), row.family) != s.routeFamilies.end()) ++ticked;
        Text(c, s.routeLine ? c.w.Format("route.picked_lines", "{0} evolution lines picked (several allowed)",
                                         {std::to_string(ticked)})
                            : c.w.Format("route.picked_families", "{0} families picked (several allowed)",
                                         {std::to_string(ticked)}));
        SameLine(c);
        if (Button(c, c.w.Text("route.pick_clear", "Clear picks") + "##route-clear", !s.routeFamilies.empty()))
            s.routeFamilies.clear();
        if (ui->begin_child(ui->user, StringView("route-families"), 0, 180, 0)) {
            for (const auto& row : c.route_families) {
                const auto name = row.name_zh + (row.name_ja.empty() ? "" : " (" + row.name_ja + ")");
                if (!filter.empty() && name.find(filter) == std::string::npos &&
                    std::to_string(row.family).find(filter) == std::string::npos)
                    continue;
                const auto found = std::find(s.routeFamilies.begin(), s.routeFamilies.end(), row.family);
                int on = found != s.routeFamilies.end();
                const auto label = "#" + std::to_string(row.family) + " " + name + "  x" + std::to_string(row.count) +
                                   "##rf" + std::to_string(row.family);
                Check(c, label, on);
                if (on && found == s.routeFamilies.end() && s.routeFamilies.size() < kMaximumRouteFamilies)
                    s.routeFamilies.push_back(row.family);
                else if (!on && found != s.routeFamilies.end())
                    s.routeFamilies.erase(found);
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
    } else {
        Wrapped(c, c.w.Text("route.all_hint", "Every spawn point of the ticked kinds on this map"));
    }
    std::vector<std::size_t> selected;
    if (v.has_position && v.world_ready) {
        if (s.routeMode == 0) {
            for (const auto family : s.routeFamilies) {
                auto part = c.catalog.Select(v.world, static_cast<std::uint32_t>(s.routeKinds), family, -1, s.routeLine != 0);
                selected.insert(selected.end(), part.begin(), part.end());
            }
            std::sort(selected.begin(), selected.end());
            selected.erase(std::unique(selected.begin(), selected.end()), selected.end());
        } else {
            selected = c.catalog.Select(v.world, static_cast<std::uint32_t>(s.routeKinds), -1,
                                        s.routeMode == 1 ? s.routeElement : -1, false);
        }
    }
    Text(c, c.w.Format("route.matches", "{0} points on this map", {std::to_string(selected.size())}));
    ui->separator(ui->user);

    Text(c, c.w.Text("route.step2", "Step 2: build this map's stops"));
    Check(c, c.w.Text("route.set_targets", "Also put these kibo on a list (40 names at most)"), s.routeTargets);
    if (s.routeTargets) {
        Text(c, c.w.Text("route.action", "Put them on"));
        SameLine(c);
        if (Selected(c, c.w.Text("targets.add_capture", "Capture list") + "##ra0", s.routeAction == 0)) s.routeAction = 0;
        SameLine(c);
        if (Selected(c, c.w.Text("targets.add_kill", "Kill list") + "##ra1", s.routeAction == 1)) s.routeAction = 1;
    }
    Wrapped(c, c.w.Text("route.overwrite", "▲ Replaces this map's stops (other maps are kept; 500 stops in total)"));
    const bool running = c.enabled_ui;
    if (running) Wrapped(c, c.w.Text("route.stop_first", "Stop capturing before planning the stops again"));
    else if (selected.empty() && v.world_ready)
        Wrapped(c, c.w.Text("route.no_points", "The current choice has no spawn points on this map"));
    ui->set_next_item_width(ui->user, -1);
    if (Button(c, c.w.Text("route.plan", "Plan from here (replaces this map's stops)"), !selected.empty() && !running)) {
        auto& spots = s.spots;
        std::erase_if(spots, [&](const Spot& spot) { return spot.scene == v.world; });
        std::vector<std::string> names;
        for (const auto index : c.catalog.Route(selected, v.position)) {
            if (spots.size() >= kMaximumSpots) break;
            const auto& point = c.catalog.Points()[index];
            spots.push_back({v.world, point.position.x, point.position.y, point.position.z});
            const auto& name = point.name_ja.empty() ? point.name_zh : point.name_ja;
            if (!name.empty() && name.size() <= kNameBytes && std::find(names.begin(), names.end(), name) == names.end())
                names.push_back(name);
        }
        const auto planned = std::to_string(std::count_if(spots.begin(), spots.end(),
                                                          [&](const Spot& spot) { return spot.scene == v.world; }));
        if (!s.routeTargets) {
            c.route_message = c.w.Format("route.result_unchanged", "Planned {0} stops; the lists are unchanged", {planned});
        } else if (names.size() > kMaximumTargets) {
            c.route_message = c.w.Format("route.result_too_many",
                                         "Planned {0} stops; over 40 kibo, so the lists are unchanged", {planned});
        } else {
            // The planned kibo replace the chosen list and leave the other one.
            auto& chosen = s.routeAction == 1 ? s.killTargets : s.targets;
            auto& other = s.routeAction == 1 ? s.targets : s.killTargets;
            chosen = names;
            for (const auto& name : names) std::erase(other, name);
            c.route_message = s.routeAction == 1
                ? c.w.Format("route.result_kill", "Planned {0} stops; the kill list now has {1} kibo",
                             {planned, std::to_string(names.size())})
                : c.w.Format("route.result_synced", "Planned {0} stops; the capture list now has {1} kibo",
                             {planned, std::to_string(names.size())});
        }
    }
    if (!c.route_message.empty()) Wrapped(c, c.route_message);
    ui->separator(ui->user);

    Text(c, c.w.Text("route.step3", "Step 3: start"));
    Wrapped(c, c.w.Text("route.hint", "Press Start at the top: it walks the stops in order, captures the targets near "
                                      "each one and waits for the respawn after a round"));
    ui->separator(ui->user);
}

void DrawSpots(Context& c) {
    const auto& v = c.shown;
    auto& spots = c.settings.spots;
    const auto count = std::count_if(spots.begin(), spots.end(), [&](const Spot& s) { return s.scene == v.world; });
    Text(c, c.w.Format("spots.count", "Map {0}: {1} recorded points", {std::to_string(v.world), std::to_string(count)}));
    if (Button(c, c.w.Text("spots.record", "Record current position"), v.has_position && v.world_ready &&
                                                                           spots.size() < kMaximumSpots))
        spots.push_back({v.world, v.position.x, v.position.y, v.position.z});
    SameLine(c);
    if (Button(c, c.w.Text("spots.clear", "Clear this map"), count > 0 && !c.enabled_ui))
        std::erase_if(spots, [&](const Spot& s) { return s.scene == v.world; });
    if (count == 0) return;
    // Design 04: the stop list scrolls inside a fixed-height child so the buttons stay in view.
    const bool child = c.ui->begin_child(c.ui->user, StringView("spots-child"), 0, 180, 0);
    if (!child || !c.ui->begin_table(c.ui->user, StringView("spots"), 4, 0, 0, 0)) {
        c.ui->end_child(c.ui->user);
        return;
    }
    int number = 0;
    for (std::size_t i = 0; i < spots.size(); ++i) {
        const auto& spot = spots[i];
        if (spot.scene != v.world) continue;
        c.ui->table_next_row(c.ui->user);
        Cell(c, std::to_string(++number));
        Cell(c, Fixed(spot.x, 1) + ", " + Fixed(spot.y, 1) + ", " + Fixed(spot.z, 1));
        c.ui->table_next_column(c.ui->user);
        if (Button(c, c.w.Text("spots.go", "Teleport") + "##sg" + std::to_string(i)))
            c.outbox.push_back({Kind::Teleport, {static_cast<float>(spot.x), static_cast<float>(spot.y), static_cast<float>(spot.z)}});
        c.ui->table_next_column(c.ui->user);
        if (Button(c, c.w.Text("spots.delete", "Delete") + "##sd" + std::to_string(i))) {
            spots.erase(spots.begin() + static_cast<std::ptrdiff_t>(i));
            break;
        }
    }
    c.ui->end_table(c.ui->user);
    c.ui->end_child(c.ui->user);
}

void DrawSettings(Context& c, const Json& snap) {
    auto& s = c.settings;
    const auto spotGroup = [&] {
        Text(c, c.w.Text("group.route", "Route and respawn (route mode)"));
        std::uint32_t respawn = static_cast<std::uint32_t>(s.respawnSeconds);
        c.ui->set_next_item_width(c.ui->user, 160);
        c.ui->input_uint32(c.ui->user, StringView(c.w.Text("set.respawn_seconds", "Respawn interval, counted from the start of each round (s)")),
                           &respawn, 30, 60);
        s.respawnSeconds = static_cast<int>(std::min<std::uint32_t>(respawn, 7200));
        SliderInt(c, c.w.Text("set.spot_settle_seconds", "Wait for kibo to load after arriving (s, all modes)"), s.spotSettleSeconds, 2, 60);
        Slider(c, c.w.Text("set.spot_land_seconds", "Landing time before judging a stop (s, raise on slower PCs)"),
               s.spotLandSeconds, 0, 15);
        Slider(c, c.w.Text("set.scan_budget_ms", "Scan time per step (ms, lower if the game stutters)"),
               s.scanBudgetMs, 0.5, 10);
        Slider(c, c.w.Text("set.scan_gap_seconds", "Pause between two scans (s, raise if the game stutters)"),
               s.scanGapSeconds, 0, 5);
        SliderInt(c, c.w.Text("set.spot_radius", "Point scan radius (m)"), s.spotRadius, 5, 500);
        Check(c, c.w.Text("set.resume_timer", "Keep the round countdown when stopped"), s.resumeTimer);
        Wrapped(c, c.w.Text("set.spot_hint", "Stops already loaded around you are skipped when nothing is alive there; "
                                             "a stop empty for 3 rounds in a row is treated as a bad point"));
        c.ui->separator(c.ui->user);
    };
    spotGroup();
    Text(c, c.w.Text("group.search", "Search and teleport"));
    Slider(c, c.w.Text("set.radius", "Search radius (m)"), s.radius, 5, 120);
    Slider(c, c.w.Text("set.tp_delay", "Wait after teleport (s)"), s.tpDelay, 0, 15);
    Slider(c, c.w.Text("set.cap_delay", "Delay between captures (s)"), s.capDelay, 0, 60);
    {
        std::uint32_t limit = static_cast<std::uint32_t>(s.captureLimit);
        c.ui->set_next_item_width(c.ui->user, 160);
        c.ui->input_uint32(c.ui->user, StringView(c.w.Text("set.capture_limit", "Captures per run before stopping (0 = no limit)")),
                           &limit, 1, 10);
        s.captureLimit = static_cast<int>(std::min<std::uint32_t>(limit, 9999));
    }
    SliderInt(c, c.w.Text("set.wait_seconds", "Protocol reply timeout (s)"), s.waitSeconds, 1, 30);
    Check(c, c.w.Text("set.skip_air", "Skip airborne kibo (height difference over 12 m)"), s.skipAir);
    Check(c, c.w.Text("set.point_once", "Mark a point visited as soon as it is reached"), s.pointOnce);
    Check(c, c.w.Text("set.live_points", "Also use loaded kibo as points"), s.livePoints);
    c.ui->separator(c.ui->user);

    Text(c, c.w.Text("group.cards", "Star knot cards"));
    std::unordered_map<std::uint32_t, int> counts;
    for (const auto& row : Array(snap, "balls"))
        if (row.is_object()) counts[static_cast<std::uint32_t>(Num(row, "id"))] = static_cast<int>(Num(row, "count"));
    const auto label = [&](std::size_t i) {
        const auto found = counts.find(kCardIds[i]);
        return CardName(c, kCardIds[i]) + (found != counts.end() ? " x" + std::to_string(found->second) : "");
    };
    Text(c, c.w.Text("set.ball", "Card to use"));
    if (Selected(c, c.w.Text("set.ball_auto", "Automatic") + "##ball", s.ball == 0)) s.ball = 0;
    for (std::size_t i = 0; i < kCardIds.size(); ++i) {
        if (i % 3 != 2) SameLine(c);
        if (Selected(c, label(i) + "##ball" + std::to_string(i), s.ball == kCardIds[i])) s.ball = kCardIds[i];
    }
    Text(c, c.w.Text("set.allowed", "Cards automatic choice may use (none ticked = all)"));
    for (std::size_t i = 0; i < kCardIds.size(); ++i) {
        if (i % 3) SameLine(c);
        int on = (s.allowedBalls >> i) & 1u;
        Check(c, CardName(c, kCardIds[i]) + "##allow" + std::to_string(i), on);
        s.allowedBalls = on ? (s.allowedBalls | (1u << i)) : (s.allowedBalls & ~(1u << i));
    }
    c.ui->separator(c.ui->user);

    Text(c, c.w.Text("group.filter", "Capture filters"));
    Check(c, c.w.Text("set.skip_boss", "Never capture bosses"), s.skipBoss);
    Check(c, c.w.Text("set.allow_unknown", "Try when the dex count is unknown"), s.allowUnknown);
    Check(c, c.w.Text("set.require_catchable", "Only submit when the client says catchable"), s.requireCatchable);
    Check(c, c.w.Text("set.skip_special", "Record specials only (no capture, no kill)"), s.skipSpecial);
    Check(c, c.w.Text("set.map_unfilled", "Whole map: also capture unfinished dex entries"), s.mapUnfilled);
    Check(c, c.w.Text("set.weaken_boss", "Weaken bosses first"), s.weakenBoss);
    Text(c, c.w.Text("set.hp_percent", "Weaken to HP (%)"));
    c.ui->set_next_item_width(c.ui->user, -1);
    c.ui->slider_float(c.ui->user, StringView("##hp-percent"), &s.hpPercent, 5, 60);
    s.hpPercent = std::clamp(s.hpPercent, 5.f, 60.f);
    Wrapped(c, c.w.Text("purpose.capture_hint", "A kibo that keeps failing capture is given up, never killed"));
    c.ui->separator(c.ui->user);
    Text(c, c.w.Text("group.kill", "▲ Kill (destructive)"));
    Wrapped(c, c.w.Text("purpose.kill_hint", "Kibo on the kill list are killed; shiny and special ones are never killed"));
    Check(c, c.w.Text("set.kill_others", "Whole map: kill non-target, dex-full or non-special kibo"), s.killOthers);
    if (s.killOthers)
        Check(c, c.w.Text("set.kill_skip_unfilled", "Kill only kibo whose dex entry is full"), s.killSkipUnfilled);
    SliderInt(c, c.w.Text("set.kill_hits", "Hits per kill attack (higher deals more damage per attack)"), s.killHits, 1, 64);
    c.ui->separator(c.ui->user);


    Text(c, c.w.Text("group.upkeep", "Release and card crafting"));
    Check(c, c.w.Text("set.release_weak", "Release ordinary kibo caught this run"), s.releaseWeak);
    Wrapped(c, c.w.Text("set.release_hint",
                        "Only new non-special kibo with no S+ aptitude are released; this cannot be undone"));
    Check(c, c.w.Text("set.craft_auto", "Craft star knot cards when they run low"), s.craftAuto);
    if (s.craftAuto) {
        Text(c, c.w.Text("set.craft_item", "Card to craft"));
        for (std::size_t i = 0; i < kCraftCards.size(); ++i) {
            if (i) SameLine(c);
            if (Selected(c, CardName(c, kCraftCards[i]) + "##craft" + std::to_string(i), s.craftItem == kCraftCards[i]))
                s.craftItem = kCraftCards[i];
        }
        std::uint32_t below = static_cast<std::uint32_t>(s.craftBelow);
        c.ui->set_next_item_width(c.ui->user, 160);
        c.ui->input_uint32(c.ui->user, StringView(c.w.Text("set.craft_below", "Craft when fewer than this many are left (fills up to it)")),
                           &below, 10, 50);
        s.craftBelow = static_cast<int>(std::clamp<std::uint32_t>(below, 1, 9999));
    }
    c.ui->separator(c.ui->user);

    Text(c, c.w.Text("group.other", "Other"));
    Check(c, c.w.Text("set.mute_toasts", "Mute game toast popups while capturing"), s.muteToasts);
    Check(c, c.w.Text("set.hide_damage_text", "Hide damage numbers while running (restored on stop)"), s.hideDamageText);
}

void DrawRecords(Context& c, const Json& snap) {
    const auto& history = Array(snap, "history");
    Text(c, c.w.Text("records.history", "Capture history"));
    if (!history.empty() && c.ui->begin_child(c.ui->user, StringView("history"), 0, 180, 0)) {
        if (c.ui->begin_table(c.ui->user, StringView("history-table"), 5, 0, 0, 0)) {
            for (const auto& row : history) {
                c.ui->table_next_row(c.ui->user);
                if (!row.is_object()) {
                    Cell(c, row.is_string() ? row.get<std::string>() : "");
                    continue;
                }
                Cell(c, Str(row, "t"));
                Cell(c, Display(c, Str(row, "name")));
                Cell(c, std::to_string(static_cast<int>(Num(row, "before"))) + " -> " +
                            std::to_string(static_cast<int>(Num(row, "after"))));
                Cell(c, Flag(row, "ok") ? c.w.Text("records.ok", "OK") : c.w.Text("records.failed", "Failed"));
                Cell(c, Str(row, "ballName") + " " + Str(row, "special"));
            }
            c.ui->end_table(c.ui->user);
        }
    }
    if (!history.empty()) c.ui->end_child(c.ui->user);
    c.ui->separator(c.ui->user);

    const auto& specials = Array(snap, "specialRecords");
    Text(c, c.w.Format("records.specials", "Recorded specials ({0})", {std::to_string(specials.size())}));
    if (Button(c, c.w.Text("records.clear_specials", "Clear"), !specials.empty())) c.outbox.push_back({Kind::ClearSpecial});
    if (!specials.empty() && c.ui->begin_table(c.ui->user, StringView("specials"), 4, 0, 0, 0)) {
        int index = 0;
        for (const auto& row : specials) {
            c.ui->table_next_row(c.ui->user);
            Cell(c, Display(c, Str(row, "name")));
            Cell(c, Str(row, "kind"));
            const azur::Vec3 p{static_cast<float>(Num(row, "x")), static_cast<float>(Num(row, "y")),
                               static_cast<float>(Num(row, "z"))};
            Cell(c, Fixed(p.x, 0) + ", " + Fixed(p.y, 0) + ", " + Fixed(p.z, 0));
            c.ui->table_next_column(c.ui->user);
            if (Button(c, c.w.Text("spots.go", "Teleport") + "##sp" + std::to_string(index++)))
                c.outbox.push_back({Kind::Teleport, p});
        }
        c.ui->end_table(c.ui->user);
    }
    c.ui->separator(c.ui->user);

    Text(c, c.w.Text("records.log", "Log"));
    if (c.ui->begin_child(c.ui->user, StringView("log"), 0, 160, 0)) {
        for (const auto& line : Array(snap, "log"))
            if (line.is_string()) Wrapped(c, line.get<std::string>());
        for (const auto& line : Array(snap, "tpLog"))
            if (line.is_string()) Wrapped(c, line.get<std::string>());
    }
    c.ui->end_child(c.ui->user);
    if (!c.shown.probe.empty()) {
        Text(c, c.w.Text("records.probe", "Diagnosis"));
        Wrapped(c, c.shown.probe);
    }
}

void DrawContent(Context& c) {
    {
        std::unique_lock guard(c.lock, std::try_to_lock);
        if (guard) c.shown = c.view;
    }
    // 0.2.0 "kill purpose": its name list was a kill list.
    if (c.settings.purpose == 1) {
        if (c.settings.killTargets.empty()) c.settings.killTargets.swap(c.settings.targets);
        c.settings.purpose = 0;
        c.settings.mode = Traversal(c.settings.mode);
    }
    const auto snapshot = c.shown.snapshot;
    const Json& snap = snapshot ? *snapshot : Empty();
    DrawHeader(c, snap);
    if (!c.ui->begin_tab_bar(c.ui->user, StringView("capture-tabs"), 0)) return;
    const auto tab = [&](const std::string& label, auto&& body) {
        if (c.ui->begin_tab_item(c.ui->user, StringView(label), nullptr, 0, 1)) {
            body();
            c.ui->end_tab_item(c.ui->user);
        }
    };
    tab(c.w.Text("tab.overview", "Overview"), [&] { DrawOverview(c, snap); });
    tab(c.w.Text("tab.route", "Route"), [&] {
        DrawRoutePlanner(c);
        DrawSpots(c);
    });
    tab(c.w.Text("tab.targets", "Targets"), [&] { DrawTargets(c); });
    tab(c.w.Text("tab.nearby", "Nearby"), [&] { DrawNearby(c, snap); });
    tab(c.w.Text("tab.settings", "Settings"), [&] { DrawSettings(c, snap); });
    tab(c.w.Text("tab.records", "Records"), [&] { DrawRecords(c, snap); });
    c.ui->end_tab_bar(c.ui->user);
}

void CABBIRD_CALL Draw(void* raw, const CabbirdUiServiceV1*) noexcept {
    auto& c = *static_cast<Context*>(raw);
    try {
        CabbirdWindowStateV1 state{sizeof(state)};
        if (!c.window.id || !Succeeded(c.windows->state(c.windows->user, c.window, &state)) || !state.open) return;
        std::int32_t visible{};
        if (!Succeeded(c.windows->begin(c.windows->user, c.window, 0, &visible))) return;
        struct EndWindow {
            Context& c;
            ~EndWindow() { static_cast<void>(c.windows->end(c.windows->user, c.window)); }
        } end{c};
        if (!visible) return;
        c.drawn_at.store(NowMs());
        const auto before = c.settings;
        if (c.stop_request.exchange(false)) c.enabled_ui = false;
        DrawContent(c);
        c.enabled.store(c.enabled_ui);
        if (!c.outbox.empty() || c.settings != before) {
            if (!Valid(c.settings)) c.settings = before;
            std::scoped_lock guard(c.lock);
            c.inbox.insert(c.inbox.end(), c.outbox.begin(), c.outbox.end());
            if (c.settings != before) {
                c.published = c.settings;
                ++c.revision;
            }
        }
        c.outbox.clear();
        if (c.settings != before && !c.config.Queue(Json(c.settings)))
            Log(c, CABBIRD_CORE_LOG_LEVEL_V1_WARNING, "azur.capture settings could not be queued for saving");
    } catch (...) {}
}

// ---------------------------------------------------------------------------------------------
// Lifecycle

CabbirdStatusV1 CABBIRD_CALL Load(const CabbirdHostApiV1* host, void** output) noexcept {
    if (!host || !output) return Status(CABBIRD_STATUS_V1_INVALID_ARGUMENT);
    *output = nullptr;
    try {
        auto c = std::make_unique<Context>(host);
        c->ui = Query<CabbirdUiServiceV1>(host, CABBIRD_UI_SERVICE_V1_ID);
        c->core = Query<CabbirdCoreServiceV1>(host, CABBIRD_CORE_SERVICE_V1_ID);
        c->il2cpp = Query<CabbirdIl2CppServiceV1>(host, CABBIRD_IL2CPP_SERVICE_V1_ID);
        c->windows = Query<CabbirdWindowServiceV1>(host, CABBIRD_WINDOW_SERVICE_V1_ID);
        c->lifecycle = Query<CabbirdGameLifecycleServiceV1>(host, CABBIRD_GAME_LIFECYCLE_SERVICE_V1_ID);
        c->hold.player = Query<CabbirdUnityPlayerServiceV1>(host, CABBIRD_UNITY_PLAYER_SERVICE_V1_ID);
        c->hold.motion = Query<CabbirdUnityPlayerMotionServiceV1>(host, CABBIRD_UNITY_PLAYER_MOTION_SERVICE_V1_ID);
        const auto* ui = c->ui;
        if (!ui || !ui->text || !ui->text_wrapped || !ui->button || !ui->button_enabled || !ui->checkbox ||
            !ui->slider_float || !ui->input_text || !ui->input_uint32 || !ui->separator || !ui->same_line ||
            !ui->begin_child || !ui->end_child || !ui->begin_table || !ui->table_next_row || !ui->table_next_column ||
            !ui->end_table || !ui->begin_tab_bar || !ui->begin_tab_item || !ui->end_tab_item || !ui->end_tab_bar ||
            !ui->set_next_item_width || !c->il2cpp || !c->il2cpp->with_runtime || !c->windows ||
            !c->windows->register_window || !c->windows->release_window || !c->windows->state || !c->windows->begin ||
            !c->windows->end || !c->lifecycle || !c->lifecycle->register_stop_cleanup ||
            !c->lifecycle->unregister_stop_cleanup || !c->hold.player || !c->hold.player->snapshot || !c->hold.motion ||
            !c->hold.motion->acquire || !c->hold.motion->release)
            return Status(CABBIRD_STATUS_V1_UNAVAILABLE);

        if (auto profile = LoadProfile(Host(host), "compatibility.profile.json",
                                       {"ap", "GameAssembly.dll", "il2cpp", kContract})) {
            try {
                c->collision_mask = static_cast<std::int32_t>(profile.value().Value("collisionMask", 0x7fffffff));
            } catch (const std::exception& error) {
                Log(*c, CABBIRD_CORE_LOG_LEVEL_V1_WARNING, std::string("azur.capture profile: ") + error.what());
            }
        } else {
            Log(*c, CABBIRD_CORE_LOG_LEVEL_V1_WARNING, "azur.capture profile unavailable: " + profile.error());
        }

        const auto status = c->config.Bind(host, kConfigId, Schema());
        if (!Succeeded(status)) return status;
        try {
            if (const auto json = c->config.Read()) {
                auto loaded = json->get<Settings>();
                if (Valid(loaded)) c->settings = std::move(loaded);
            }
        } catch (...) {}
        c->published = c->settings;
        if (!c->catalog.Load()) Log(*c, CABBIRD_CORE_LOG_LEVEL_V1_WARNING, "azur.capture kibo point table is empty");
        for (const auto& p : c->catalog.Points())
            if (!p.name_ja.empty() && !p.name_zh.empty()) {
                c->zh_of_ja.emplace(p.name_ja, p.name_zh);
                c->ja_of_zh.emplace(p.name_zh, p.name_ja);
            }
        for (const auto& p : c->catalog.Points()) {
            if (p.species <= 0) continue;
            for (const auto* name : {&p.name_ja, &p.name_zh}) {
                if (name->empty()) continue;
                auto& list = c->species_of_name[*name];
                if (std::find(list.begin(), list.end(), p.species) == list.end()) list.push_back(p.species);
            }
        }
        c->token = std::to_string(GetTickCount64());
        c->title = c->w.Text("window.title", kRoute ? "SS_RouteCapture" : "SS_Capture");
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
        spec.initial_width = 540;
        spec.initial_height = 660;
        spec.minimum_width = 380;
        spec.minimum_height = 320;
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
          StringView(kId), StringView(kName), StringView("Azur"), StringView(kVersion),
          Load, Start, Stop, Unload, Update, Draw};
    return Ok();
}
