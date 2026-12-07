// Azur Auto Mill: turns crops into the stone mill's (製粉所) flours, pastes and sauces.
// Recipes come from the game's own production list of the mill (multi-quality recipes only, so the
// salt made from ore is left out); a crop of one quality makes the product of the same quality.
// Two modes: a manual target per crop (units of product), or every crop the black/white list allows.
// The mill queue is filled one order at a time (common/lua/mill.lua) and finished output is collected.
// The item tab lists the home items in the bag with their ids.
#include "azur/embedded_data.hpp"
#include "azur/lua_bridge.hpp"
#include "azur/lua_modules.hpp"
#include "azur/managed.hpp"
#include "cabbird/plugin_support/spatial.hpp"
#include "cabbird/sdk/services/il2cpp.h"

#include <algorithm>
#include <array>
#include <charconv>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <ctime>
#include <deque>
#include <map>
#include <memory>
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

constexpr std::string_view kId = "azur.auto-mill", kName = "SS_AutoMill", kVersion = "0.1.2";
constexpr std::string_view kConfigId = "auto-mill-settings", kWindowId = "azur-auto-mill", kLogTag = "azur.auto-mill";
constexpr std::size_t kFilterCapacity = 64;
constexpr std::size_t kLogLines = 60;
constexpr std::size_t kMaximumEntries = 256;
constexpr std::int64_t kMaximumItem = 99999999, kMaximumUnits = 100000, kMaximumReserve = 100000;
constexpr int kLongestSleep = 600;  // seconds; a run re-checks the mill at least this often

struct Range2 {
    float low, high;
};
constexpr Range2 kInterval{1.f, 30.f}, kConfirmWait{2.f, 30.f};

// ---------------------------------------------------------------------------------------------
// Settings

struct QueueEntry {
    int crop{};
    int units{};
    bool operator==(const QueueEntry&) const = default;
};
NLOHMANN_DEFINE_TYPE_NON_INTRUSIVE_WITH_DEFAULT(QueueEntry, crop, units)

struct Settings {
    int mode{0};      // 0 manual targets, 1 black/white list
    int listMode{0};  // 0 blacklist (process everything not listed), 1 whitelist (only listed)
    std::vector<int> listed;
    std::vector<QueueEntry> queue;
    int reserve{0};   // crops of each kind always kept
    int autoCollect{1};
    int keepWatching{1};  // list mode: keep running and process new harvests
    float interval{2.f};     // seconds between two checks of the mill
    float confirmWait{5.f};  // seconds an order may take before it counts as refused
    bool operator==(const Settings&) const = default;
};
NLOHMANN_DEFINE_TYPE_NON_INTRUSIVE_WITH_DEFAULT(Settings, mode, listMode, listed, queue, reserve, autoCollect,
                                                keepWatching, interval, confirmWait)

Json IntegerSchema(std::int64_t low, std::int64_t high) {
    return {{"type", "integer"}, {"minimum", low}, {"maximum", high}};
}

Json Schema() {
    const Json entry = ObjectSchema({{"crop", IntegerSchema(1, kMaximumItem)}, {"units", IntegerSchema(1, kMaximumUnits)}});
    return ObjectSchema({{"mode", IntegerSchema(0, 1)}, {"listMode", IntegerSchema(0, 1)},
                         {"listed", {{"type", "array"}, {"maxItems", kMaximumEntries}, {"items", IntegerSchema(1, kMaximumItem)}}},
                         {"queue", {{"type", "array"}, {"maxItems", kMaximumEntries}, {"items", entry}}},
                         {"reserve", IntegerSchema(0, kMaximumReserve)}, {"autoCollect", ToggleSchema()},
                         {"keepWatching", ToggleSchema()}, {"interval", NumberSchema(kInterval.low, kInterval.high)},
                         {"confirmWait", NumberSchema(kConfirmWait.low, kConfirmWait.high)}});
}

bool Valid(const Settings& s) {
    const auto item = [](int id) { return id >= 1 && id <= kMaximumItem; };
    return (s.mode == 0 || s.mode == 1) && (s.listMode == 0 || s.listMode == 1) && s.listed.size() <= kMaximumEntries &&
           std::all_of(s.listed.begin(), s.listed.end(), item) && s.queue.size() <= kMaximumEntries &&
           std::all_of(s.queue.begin(), s.queue.end(),
                       [&](const QueueEntry& e) { return item(e.crop) && e.units >= 1 && e.units <= kMaximumUnits; }) &&
           s.reserve >= 0 && s.reserve <= kMaximumReserve && Toggle(s.autoCollect) && Toggle(s.keepWatching) &&
           Range(s.interval, kInterval.low, kInterval.high) && Range(s.confirmWait, kConfirmWait.low, kConfirmWait.high);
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

struct Crop {
    int crop{}, quality{}, have{}, out{};
    std::string crop_name, out_name;  // game names (client language)
};

struct Recipe {
    int mq{}, per{}, item{};
    bool locked{};
    std::string name;
    std::vector<Crop> crops;
};

struct Item {
    int id{}, count{}, type{};
    std::string name;
};

struct Mill {
    std::uint64_t guid{};
    int queued{}, max{}, left{}, done{};
    bool ready{};
};

enum class Kind { Start, Stop, Refresh, Items };

struct Command {
    Kind kind{};
    Settings settings;  // Start: the settings of this run
};

struct Shared {
    bool running{};
    std::vector<Recipe> recipes;
    std::vector<Item> items;
    std::vector<Mill> mills;
    std::map<int, int> remaining;  // manual mode: crop -> units still to order
    std::uint64_t ordered{}, collects{};
    std::string error;
    std::deque<std::string> log;
    std::uint64_t version{};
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
    CabbirdGenerationHandleV1 window{};
    std::string title;
    std::unordered_map<int, std::pair<std::string, std::string>> names;  // id -> (zh, ja), immutable after Load

    // Render-owned.
    Settings settings;
    std::array<char, kFilterCapacity> filter{};
    std::vector<Command> outbox;
    Shared shown;
    Clock::time_point next_refresh{}, next_items{};
    bool items_tab{};

    // Shared; render only try_locks.
    std::mutex lock;
    std::vector<Command> inbox;
    Shared status;

    // Game-owned.
    azur::LuaBridge bridge;
    std::vector<Command> work;
    Shared local;
    Settings run;
    bool running{};
    Clock::time_point next_tick{};
};

void Log(Context& c, std::uint32_t level, std::string_view message) noexcept {
    if (!c.core || !c.core->log) return;
    try { c.core->log(c.core->user, level, StringView(message)); } catch (...) {}
}

std::vector<std::string_view> Split(std::string_view text, char separator) {
    std::vector<std::string_view> parts;
    for (;;) {
        const auto split = text.find(separator);
        if (split == std::string_view::npos) break;
        parts.push_back(text.substr(0, split));
        text.remove_prefix(split + 1);
    }
    parts.push_back(text);
    return parts;
}
// The parts point into `text`: a temporary would leave them dangling.
std::vector<std::string_view> Split(std::string&&, char) = delete;

std::int64_t Number(std::string_view text) {
    std::int64_t value{};
    std::from_chars(text.data(), text.data() + text.size(), value);
    return value;
}

int Int(std::string_view text) { return static_cast<int>(Number(text)); }

// Rest of a '|' line from field `index` on (names may not contain '|', but stay safe).
std::string Tail(const std::vector<std::string_view>& parts, std::size_t index) {
    std::string out;
    for (std::size_t i = index; i < parts.size(); ++i) {
        if (i > index) out += '|';
        out += parts[i];
    }
    return out;
}

std::string Name(const Context& c, int id, const std::string& fallback) {
    const auto it = c.names.find(id);
    if (it == c.names.end()) return fallback.empty() ? std::to_string(id) : fallback;
    const auto& [zh, ja] = it->second;
    if (zh.empty()) return ja;
    return zh;
}

std::string FullName(const Context& c, int id, const std::string& fallback) {
    const auto it = c.names.find(id);
    if (it == c.names.end()) return fallback.empty() ? std::to_string(id) : fallback;
    const auto& [zh, ja] = it->second;
    if (zh.empty() || ja.empty() || zh == ja) return zh.empty() ? ja : zh;
    return zh + " / " + ja;
}

// ---------------------------------------------------------------------------------------------
// Game domain

void Note(Context& c, std::string line) {
    const auto now = std::time(nullptr);
    std::tm local{};
    char stamp[16]{};
    if (localtime_s(&local, &now) == 0 && std::strftime(stamp, sizeof(stamp), "%H:%M:%S  ", &local) > 0)
        line.insert(0, stamp);
    c.local.log.push_back(std::move(line));
    while (c.local.log.size() > kLogLines) c.local.log.pop_front();
}

void ReadyLua(Context& c, const azur::Runtime& runtime) {
    std::string error;
    azur::Require(c.bridge.Bind(runtime, error), error);
    azur::Require(c.bridge.Started(runtime, error), error.empty() ? "Lua runtime has not started" : error);
    azur::Require(azur::EnsureLuaModule(runtime, c.bridge, azur::LuaModule::Mill, error), error);
}

std::string Lua(Context& c, const azur::Runtime& runtime, const std::string& source) {
    std::string result, error;
    azur::Require(azur::LuaCall(runtime, c.bridge, source, result, error), error);
    if (result.starts_with("ERR|")) azur::Fail(result.substr(4));
    return result;
}

void ReadRecipes(Context& c, const azur::Runtime& runtime) {
    std::vector<Recipe> recipes;
    const auto text = Lua(c, runtime, "return __azur_mill.recipes()");
    for (const auto line : Split(text, '\n')) {
        const auto parts = Split(line, '|');
        if (parts.size() >= 6 && parts[0] == "R") {
            recipes.push_back({Int(parts[1]), Int(parts[3]), Int(parts[4]), parts[2] == "1", Tail(parts, 5), {}});
        } else if (parts.size() >= 8 && parts[0] == "C" && !recipes.empty() && recipes.back().mq == Int(parts[1])) {
            recipes.back().crops.push_back({Int(parts[3]), Int(parts[2]), Int(parts[4]), Int(parts[5]),
                                            std::string(parts[6]), Tail(parts, 7)});
        }
    }
    c.local.recipes = std::move(recipes);
}

void ReadMills(Context& c, const azur::Runtime& runtime) {
    std::vector<Mill> mills;
    const auto text = Lua(c, runtime, "return __azur_mill.status()");
    for (const auto line : Split(text, '\n')) {
        const auto parts = Split(line, '|');
        if (parts.size() < 7 || parts[0] != "M") continue;
        mills.push_back({static_cast<std::uint64_t>(Number(parts[1])), Int(parts[2]), Int(parts[3]), Int(parts[5]),
                         Int(parts[6]), parts[4] == "1"});
    }
    c.local.mills = std::move(mills);
}

void ReadItems(Context& c, const azur::Runtime& runtime) {
    std::vector<Item> items;
    const auto text = Lua(c, runtime, "return __azur_mill.items()");
    for (const auto line : Split(text, '\n')) {
        const auto parts = Split(line, '|');
        if (parts.size() < 4) continue;
        items.push_back({Int(parts[0]), Int(parts[1]), Int(parts[2]), Tail(parts, 3)});
    }
    std::sort(items.begin(), items.end(),
              [](const Item& a, const Item& b) { return a.type != b.type ? a.type < b.type : a.id < b.id; });
    c.local.items = std::move(items);
}

const Crop* FindCrop(const Shared& s, int crop) {
    for (const auto& recipe : s.recipes)
        for (const auto& entry : recipe.crops)
            if (entry.crop == crop) return &entry;
    return nullptr;
}

std::string CropLabel(Context& c, int crop) {
    const auto* entry = FindCrop(c.local, crop);
    return Name(c, crop, entry ? entry->crop_name : std::string{});
}

std::string ProductLabel(Context& c, int crop) {
    const auto* entry = FindCrop(c.local, crop);
    return entry ? Name(c, entry->out, entry->out_name) : std::string{"?"};
}

bool Listed(const Settings& s, int crop) {
    return std::find(s.listed.begin(), s.listed.end(), crop) != s.listed.end();
}

// "crop:units,..." in table order; units -1 = as many as the stock allows.
std::string Jobs(Context& c) {
    std::string jobs;
    for (const auto& recipe : c.local.recipes) {
        if (recipe.locked) continue;
        for (const auto& entry : recipe.crops) {
            int units = 0;
            if (c.run.mode == 0) {
                const auto it = c.local.remaining.find(entry.crop);
                units = it == c.local.remaining.end() ? 0 : it->second;
            } else {
                units = Listed(c.run, entry.crop) == (c.run.listMode == 1) ? -1 : 0;
            }
            if (units == 0) continue;
            if (!jobs.empty()) jobs += ',';
            jobs += std::to_string(entry.crop) + ":" + std::to_string(units);
        }
    }
    return jobs;
}

void Halt(Context& c, std::string message) {
    c.running = false;
    if (!message.empty()) Note(c, std::move(message));
}

void Start(Context& c, const azur::Runtime& runtime, const Settings& settings) {
    c.run = settings;
    Lua(c, runtime, "return __azur_mill.reset()");
    ReadRecipes(c, runtime);
    c.local.remaining.clear();
    if (c.run.mode == 0)
        for (const auto& entry : c.run.queue)
            if (entry.units > 0) c.local.remaining[entry.crop] += entry.units;
    c.local.ordered = c.local.collects = 0;
    c.running = true;
    c.next_tick = {};
    Note(c, c.run.mode == 0 ? c.w.Text("log.start_queue", "Started: manual targets")
                            : c.w.Text("log.start_list", "Started: black/white list"));
}

void Tick(Context& c, const azur::Runtime& runtime) {
    const auto jobs = Jobs(c);
    char call[64];
    std::snprintf(call, sizeof(call), ", %d, %s, %.2f)", c.run.reserve, c.run.autoCollect ? "true" : "false",
                  static_cast<double>(c.run.confirmWait));
    const auto result = Lua(c, runtime, "return __azur_mill.tick(\"" + jobs + "\"" + call);
    const auto parts = Split(result, '|');
    azur::Require(parts.size() >= 8, "Unexpected mill reply: " + result);
    const auto state = parts[0];
    c.local.collects += static_cast<std::uint64_t>(std::max(0, Int(parts[1])));
    if (const int crop = Int(parts[2]); crop > 0) {
        const int units = Int(parts[3]);
        c.local.ordered += static_cast<std::uint64_t>(std::max(0, units));
        if (c.run.mode == 0) {
            auto it = c.local.remaining.find(crop);
            if (it != c.local.remaining.end() && (it->second -= units) <= 0) c.local.remaining.erase(it);
        }
        Note(c, c.w.Format("log.ordered", "Ordered {0} x{1} -> {2}",
                           {CropLabel(c, crop), std::to_string(units), ProductLabel(c, crop)}));
    }
    if (const int crop = Int(parts[4]); crop > 0)
        Note(c, c.w.Format("log.refused", "The mill did not take the order for {0}, skipped this run",
                           {CropLabel(c, crop)}));
    ReadRecipes(c, runtime);
    ReadMills(c, runtime);
    if (state == "nomill") {
        Halt(c, c.w.Text("log.no_mill", "Stopped: no stone mill in the home"));
        return;
    }
    // Nothing to order until the mill finishes: sleep until then (output is collected in one go).
    if (const int sleep = std::min(Int(parts[7]), kLongestSleep); sleep > 0)
        c.next_tick = std::max(c.next_tick, Clock::now() + std::chrono::seconds(sleep) + 500ms);
    if (state != "idle") return;
    int left = 0, done = 0;
    for (const auto& mill : c.local.mills) {
        left += mill.left;
        done += mill.done;
    }
    if (left > 0 || (c.run.autoCollect && done > 0)) return;  // the queue is still working
    if (c.run.mode == 1) {
        if (!c.run.keepWatching) Halt(c, c.w.Text("log.done_list", "Finished: nothing left to process"));
        return;
    }
    Halt(c, c.local.remaining.empty() ? c.w.Text("log.done_queue", "Finished: every target is done")
                                      : c.w.Text("log.short", "Stopped: not enough crops for the remaining targets"));
}

void Execute(Context& c, const azur::Runtime& runtime, const Command& command) {
    switch (command.kind) {
    case Kind::Start:
        Start(c, runtime, command.settings);
        ReadMills(c, runtime);
        return;
    case Kind::Stop:
        if (c.running) Halt(c, c.w.Text("log.stopped", "Stopped"));
        return;
    case Kind::Refresh:
        ReadRecipes(c, runtime);
        ReadMills(c, runtime);
        return;
    case Kind::Items:
        ReadItems(c, runtime);
        return;
    }
}

CabbirdStatusV1 CABBIRD_CALL Work(void* raw, const CabbirdIl2CppApiV1* api) noexcept {
    auto& c = *static_cast<Context*>(raw);
    try {
        if (!api || api->struct_size < sizeof(*api) || api->api_version != 1) return Status(CABBIRD_STATUS_V1_UNAVAILABLE);
        const azur::Runtime runtime(*api);
        const auto now = Clock::now();
        try {
            ReadyLua(c, runtime);
            for (const auto& command : c.work) Execute(c, runtime, command);
            if (c.running && now >= c.next_tick) {
                c.next_tick = now + std::chrono::duration_cast<Clock::duration>(std::chrono::duration<float>(c.run.interval));
                Tick(c, runtime);
            }
            c.local.error.clear();
        } catch (const std::exception& error) {
            c.local.error = error.what();
            Log(c, CABBIRD_CORE_LOG_LEVEL_V1_WARNING, std::string(kLogTag) + " " + error.what());
            if (c.running) c.next_tick = now + 3s;
        }
        c.work.clear();
        c.local.running = c.running;
        ++c.local.version;
        return Ok();
    } catch (...) {
        c.work.clear();
        return Status(CABBIRD_STATUS_V1_FAILED);
    }
}

void CABBIRD_CALL Update(void* raw, double) noexcept {
    auto& c = *static_cast<Context*>(raw);
    try {
        {
            std::scoped_lock guard(c.lock);
            c.work.insert(c.work.end(), c.inbox.begin(), c.inbox.end());
            c.inbox.clear();
        }
        if (c.work.empty() && !(c.running && Clock::now() >= c.next_tick)) return;
        static_cast<void>(c.il2cpp->with_runtime(c.il2cpp->user, Work, &c));
        std::scoped_lock guard(c.lock);
        c.status = c.local;
    } catch (...) {}
}

// ---------------------------------------------------------------------------------------------
// Render domain

void Send(Context& c, Kind kind) { c.outbox.push_back({kind, c.settings}); }

void Exchange(Context& c) {
    std::unique_lock guard(c.lock, std::try_to_lock);
    if (!guard) return;
    c.inbox.insert(c.inbox.end(), c.outbox.begin(), c.outbox.end());
    c.outbox.clear();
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
    c.ui->set_next_item_width(c.ui->user, 160);
    c.ui->slider_float(c.ui->user, StringView(label), &value, range.low, range.high);
    value = std::clamp(value, range.low, range.high);
}
bool Column(Context& c) { return c.ui->table_next_column(c.ui->user) != 0; }

std::string TypeName(Context& c, int type) {
    switch (type) {
    case 300: return c.w.Text("type.300", "Wood");
    case 301: return c.w.Text("type.301", "Stone");
    case 302: return c.w.Text("type.302", "Material");
    case 303: return c.w.Text("type.303", "Ore");
    case 305: return c.w.Text("type.305", "Crop");
    case 306: return c.w.Text("type.306", "Fruit");
    case 307: return c.w.Text("type.307", "Herb");
    case 308: return c.w.Text("type.308", "Meat, egg and milk");
    case 309: return c.w.Text("type.309", "Fish");
    case 310: return c.w.Text("type.310", "Seed");
    case 311: return c.w.Text("type.311", "Particle");
    case 312: return c.w.Text("type.312", "Card material");
    case 313: return c.w.Text("type.313", "Leather and cloth");
    case 314: return c.w.Text("type.314", "Flower");
    case 315: return c.w.Text("type.315", "Craft");
    case 317: return c.w.Text("type.317", "Cooking intermediate");
    case 350: return c.w.Text("type.350", "Industrial intermediate");
    case 351: return c.w.Text("type.351", "Brick");
    case 353: return c.w.Text("type.353", "Ingot");
    case 355: return c.w.Text("type.355", "Dish");
    case 358: return c.w.Text("type.358", "Golden crop");
    case 360: return c.w.Text("type.360", "Cooking material");
    default: return c.w.Format("type.other", "Type {0}", {std::to_string(type)});
    }
}

int Target(const Settings& s, int crop) {
    for (const auto& entry : s.queue)
        if (entry.crop == crop) return entry.units;
    return 0;
}

void SetTarget(Settings& s, int crop, int units) {
    const auto it = std::find_if(s.queue.begin(), s.queue.end(), [&](const QueueEntry& e) { return e.crop == crop; });
    if (units <= 0) {
        if (it != s.queue.end()) s.queue.erase(it);
    } else if (it != s.queue.end()) {
        it->units = units;
    } else if (s.queue.size() < kMaximumEntries) {
        s.queue.push_back({crop, units});
    }
}

int Possible(const Settings& s, const Recipe& recipe, const Crop& crop) {
    return recipe.per > 0 ? std::max(0, (crop.have - s.reserve) / recipe.per) : 0;
}

void DrawHeader(Context& c) {
    auto& s = c.settings;
    const bool running = c.shown.running;
    if (running) {
        if (Button(c, c.w.Text("action.stop", "Stop"))) Send(c, Kind::Stop);
    } else if (Button(c, c.w.Text("action.start", "Start"), !c.shown.recipes.empty())) {
        Send(c, Kind::Start);
    }
    SameLine(c);
    Text(c, running ? c.w.Format("status.running", "Running, {0} ordered, collected {1} times",
                                 {std::to_string(c.shown.ordered), std::to_string(c.shown.collects)})
                    : c.w.Text("status.idle", "Stopped"));
    for (const auto& mill : c.shown.mills)
        Text(c, c.w.Format("status.mill", "Mill queue {0}/{1}, {2} in production, {3} ready",
                           {std::to_string(mill.queued), std::to_string(mill.max), std::to_string(mill.left),
                            std::to_string(mill.done)}));
    if (!c.shown.error.empty()) Wrapped(c, c.w.Format("status.error", "Error: {0}", {c.shown.error}));
    if (running) return;  // the run keeps the settings it started with

    if (Selected(c, c.w.Text("mode.queue", "Manual targets"), s.mode == 0)) s.mode = 0;
    SameLine(c);
    if (Selected(c, c.w.Text("mode.list", "Black/white list"), s.mode == 1)) s.mode = 1;
    if (s.mode == 1) {
        if (Selected(c, c.w.Text("list.black", "Blacklist: skip listed crops"), s.listMode == 0)) s.listMode = 0;
        SameLine(c);
        if (Selected(c, c.w.Text("list.white", "Whitelist: only listed crops"), s.listMode == 1)) s.listMode = 1;
    }
}

void DrawMill(Context& c) {
    auto& s = c.settings;
    const auto* ui = c.ui;
    const bool editable = !c.shown.running;
    if (c.shown.recipes.empty()) {
        Text(c, c.w.Text("mill.loading", "Reading the mill recipes"));
        return;
    }
    if (editable) {
        if (s.mode == 0) {
            if (Button(c, c.w.Text("action.fill", "Fill from stock"))) {
                for (const auto& recipe : c.shown.recipes)
                    if (!recipe.locked)
                        for (const auto& crop : recipe.crops) SetTarget(s, crop.crop, Possible(s, recipe, crop));
            }
            SameLine(c);
            if (Button(c, c.w.Text("action.clear_targets", "Clear targets"))) s.queue.clear();
        } else if (Button(c, c.w.Text("action.clear_list", "Clear list"))) {
            s.listed.clear();
        }
    }
    const bool manual = s.mode == 0;
    const int columns = manual ? 5 : 4;
    if (!ui->begin_table(ui->user, StringView("mill-recipes"), columns, CABBIRD_UI_TABLE_V1_SIZING_STRETCH_PROP, 0, 0))
        return;
    ui->table_next_row(ui->user);
    if (Column(c)) Text(c, c.w.Text("col.crop", "Crop -> product"));
    if (Column(c)) Text(c, c.w.Text("col.stock", "Stock"));
    if (Column(c)) Text(c, c.w.Text("col.possible", "Possible"));
    if (Column(c)) Text(c, manual ? c.w.Text("col.target", "Target") : c.w.Text("col.listed", "Listed"));
    if (manual && Column(c)) Text(c, c.w.Text("col.left", "Left"));
    for (const auto& recipe : c.shown.recipes) {
        for (const auto& crop : recipe.crops) {
            ui->table_next_row(ui->user);
            if (Column(c)) Text(c, Name(c, crop.crop, crop.crop_name) + " -> " + Name(c, crop.out, crop.out_name));
            if (Column(c)) Text(c, std::to_string(crop.have));
            if (Column(c)) Text(c, std::to_string(Possible(s, recipe, crop)));
            if (Column(c)) {
                const std::string id = "##" + std::to_string(crop.crop);
                if (recipe.locked) {
                    Text(c, c.w.Text("mill.locked", "Locked"));
                } else if (!editable) {
                    Text(c, manual ? std::to_string(Target(s, crop.crop))
                                   : (Listed(s, crop.crop) ? c.w.Text("mill.yes", "Yes") : std::string{"-"}));
                } else if (manual) {
                    std::uint32_t units = static_cast<std::uint32_t>(Target(s, crop.crop));
                    ui->set_next_item_width(ui->user, -1);
                    if (ui->input_uint32(ui->user, StringView(id), &units, 1, 10))
                        SetTarget(s, crop.crop, static_cast<int>(std::min<std::uint32_t>(units, kMaximumUnits)));
                } else {
                    int value = Listed(s, crop.crop) ? 1 : 0;
                    if (ui->checkbox(ui->user, StringView(id), &value)) {
                        if (value && !Listed(s, crop.crop) && s.listed.size() < kMaximumEntries) s.listed.push_back(crop.crop);
                        if (!value) std::erase(s.listed, crop.crop);
                    }
                }
            }
            if (manual && Column(c)) {
                const auto it = c.shown.remaining.find(crop.crop);
                Text(c, c.shown.running && it != c.shown.remaining.end() ? std::to_string(it->second) : std::string{"-"});
            }
        }
    }
    ui->end_table(ui->user);
}

void DrawOptions(Context& c) {
    auto& s = c.settings;
    const auto* ui = c.ui;
    std::uint32_t reserve = static_cast<std::uint32_t>(s.reserve);
    ui->set_next_item_width(ui->user, 160);
    if (ui->input_uint32(ui->user, StringView(c.w.Text("option.reserve", "Keep of each crop")), &reserve, 1, 10))
        s.reserve = static_cast<int>(std::min<std::uint32_t>(reserve, kMaximumReserve));
    Check(c, c.w.Text("option.collect", "Collect finished products"), s.autoCollect);
    if (s.mode == 1) Check(c, c.w.Text("option.watch", "Keep running for new harvests"), s.keepWatching);
    Slider(c, c.w.Text("option.interval", "Check interval (s)"), s.interval, kInterval);
    Slider(c, c.w.Text("option.confirm", "Order confirm wait (s)"), s.confirmWait, kConfirmWait);
}

void DrawItems(Context& c) {
    const auto* ui = c.ui;
    c.items_tab = true;
    if (Button(c, c.w.Text("action.refresh", "Refresh"))) {
        Send(c, Kind::Items);
        c.next_items = Clock::now() + 5s;
    }
    SameLine(c);
    ui->set_next_item_width(ui->user, -1);
    ui->input_text(ui->user, StringView("##filter"), c.filter.data(), c.filter.size(), 0);
    const std::string_view filter(c.filter.data());
    if (!ui->begin_child(ui->user, StringView("mill-items"), 0, 0, 0)) {
        ui->end_child(ui->user);
        return;
    }
    if (ui->begin_table(ui->user, StringView("mill-item-table"), 4, CABBIRD_UI_TABLE_V1_SIZING_STRETCH_PROP, 0, 0)) {
        ui->table_next_row(ui->user);
        if (Column(c)) Text(c, c.w.Text("col.id", "ID"));
        if (Column(c)) Text(c, c.w.Text("col.name", "Name"));
        if (Column(c)) Text(c, c.w.Text("col.type", "Type"));
        if (Column(c)) Text(c, c.w.Text("col.count", "Count"));
        for (const auto& item : c.shown.items) {
            const auto id = std::to_string(item.id);
            const auto name = FullName(c, item.id, item.name);
            const auto type = TypeName(c, item.type);
            if (!filter.empty() && !ui->filter_match(ui->user, StringView(filter), StringView(id + " " + name + " " + type)))
                continue;
            ui->table_next_row(ui->user);
            if (Column(c)) Text(c, id);
            if (Column(c)) Text(c, name);
            if (Column(c)) Text(c, type);
            if (Column(c)) Text(c, std::to_string(item.count));
        }
        ui->end_table(ui->user);
    }
    ui->end_child(ui->user);
}

void DrawLog(Context& c) {
    if (!c.ui->begin_child(c.ui->user, StringView("mill-log"), 0, 0, 0)) {
        c.ui->end_child(c.ui->user);
        return;
    }
    for (auto it = c.shown.log.rbegin(); it != c.shown.log.rend(); ++it) Wrapped(c, *it);
    c.ui->end_child(c.ui->user);
}

void DrawContent(Context& c) {
    const auto* ui = c.ui;
    const auto now = Clock::now();
    if (now >= c.next_refresh) {
        c.next_refresh = now + 3s;
        Send(c, Kind::Refresh);
    }
    if (c.items_tab && now >= c.next_items) {
        c.next_items = now + 5s;
        Send(c, Kind::Items);
    }
    c.items_tab = false;
    DrawHeader(c);
    ui->separator(ui->user);
    if (!ui->begin_tab_bar(ui->user, StringView("mill-tabs"), 0)) return;
    const auto tab = [&](const std::string& label, auto&& body) {
        if (ui->begin_tab_item(ui->user, StringView(label), nullptr, 0, 1)) {
            body();
            ui->end_tab_item(ui->user);
        }
    };
    tab(c.w.Text("tab.mill", "Mill"), [&] { DrawMill(c); });
    tab(c.w.Text("tab.options", "Options"), [&] { DrawOptions(c); });
    tab(c.w.Text("tab.items", "Home items"), [&] { DrawItems(c); });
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
        if (!c.config.Queue(Json(c.settings)))
            Log(c, CABBIRD_CORE_LOG_LEVEL_V1_WARNING, std::string(kLogTag) + " settings could not be queued for saving");
    } catch (...) {}
}

// ---------------------------------------------------------------------------------------------
// Lifecycle

void LoadNames(Context& c) {
    for (const auto line : Split(azur::data_sources::home_items, '\n')) {
        const auto parts = Split(line, '\t');
        if (parts.size() < 4) continue;
        c.names.emplace(Int(parts[0]), std::make_pair(std::string(parts[2]), std::string(parts[3])));
    }
}

CabbirdStatusV1 CABBIRD_CALL Load(const CabbirdHostApiV1* host, void** output) noexcept {
    if (!host || !output) return Status(CABBIRD_STATUS_V1_INVALID_ARGUMENT);
    *output = nullptr;
    try {
        auto c = std::make_unique<Context>(host);
        c->core = Query<CabbirdCoreServiceV1>(host, CABBIRD_CORE_SERVICE_V1_ID);
        c->ui = Query<CabbirdUiServiceV1>(host, CABBIRD_UI_SERVICE_V1_ID);
        c->il2cpp = Query<CabbirdIl2CppServiceV1>(host, CABBIRD_IL2CPP_SERVICE_V1_ID);
        c->windows = Query<CabbirdWindowServiceV1>(host, CABBIRD_WINDOW_SERVICE_V1_ID);
        const auto* ui = c->ui;
        if (!ui || !ui->text || !ui->text_wrapped || !ui->button || !ui->button_enabled || !ui->checkbox ||
            !ui->input_text || !ui->input_uint32 || !ui->same_line || !ui->separator || !ui->slider_float ||
            !ui->begin_child || !ui->end_child || !ui->begin_table || !ui->table_next_row || !ui->table_next_column ||
            !ui->end_table || !ui->filter_match || !ui->begin_tab_bar || !ui->begin_tab_item || !ui->end_tab_item ||
            !ui->end_tab_bar || !ui->set_next_item_width || !c->il2cpp || !c->il2cpp->with_runtime || !c->windows ||
            !c->windows->register_window || !c->windows->release_window || !c->windows->state || !c->windows->begin ||
            !c->windows->end)
            return Status(CABBIRD_STATUS_V1_UNAVAILABLE);
        const auto status = c->config.Bind(host, kConfigId, Schema());
        if (!Succeeded(status)) return status;
        try {
            if (const auto json = c->config.Read()) {
                auto loaded = json->get<Settings>();
                if (Valid(loaded)) c->settings = std::move(loaded);
            }
        } catch (...) {}
        LoadNames(*c);
        c->title = c->text.Text("window.title", "SS_AutoMill");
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
        spec.initial_width = 520;
        spec.initial_height = 600;
        spec.minimum_width = 360;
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
        if (c.window.id) {
            const auto status = c.windows->release_window(c.windows->user, c.window);
            if (Succeeded(status) || status.code == CABBIRD_STATUS_V1_NOT_FOUND) c.window = {};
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
