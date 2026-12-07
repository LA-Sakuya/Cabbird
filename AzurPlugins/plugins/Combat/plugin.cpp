// Azur Combat: Kibo's battle features (Kibo battle.cpp) as a Cabbird plugin.
//   * god mode: EntityManager.SetHeroIgnoreHurt(true), reapplied while enabled; the value the game had
//     before is restored when it is switched off
//   * stealth: one stealth counter on the controlled hero's ControlProperty, moved to the new hero on a
//     switch and re-added when the game clears it
//   * multi-hit: every hit the player lands through AliveElementSystem.OnExecuteDamageElement is
//     executed again with a pooled copy of the damage element, so the game computes and reports each
//     extra hit itself. Damage values are never changed: the client reports every hit to the server.
//   * no skill cooldown (Cabbird NoSkillCD): SkillCDManager.ClearAllSkillCoolDown on the controlled
//     character, every skill charge refilled to chargeMaxCount and SP set to maxSp
//   * kill aura: Kibo's aura.lua (__kibo_aura.pass) through the game's Lua VM, on its own interval
// The detour runs inside game code, where the IL2CPP table is unavailable, so it reaches the game
// through native entries and field offsets resolved from live metadata while binding.
#include "azur/lua_modules.hpp"
#include "azur/managed.hpp"
#include "cabbird/plugin_support/spatial.hpp"
#include "cabbird/sdk/profile.hpp"
#include "cabbird/sdk/services/game_lifecycle.h"
#include "cabbird/sdk/services/il2cpp.h"
#include "cabbird/sdk/services/interop.h"
#include "cabbird/sdk/services/unity_metadata.h"

#include <windows.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdio>
#include <cstdint>
#include <cstring>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>

namespace {
using namespace cabbird::sdk;
using namespace cabbird::plugins;
using Clock = std::chrono::steady_clock;
using Obj = azur::Object;
using MethodInfo = azur::Method;

constexpr std::string_view kContract = "azur.combat.v1";
constexpr std::uint32_t kMaximumHits = 1024;  // Kibo battle_catalog multiHitCount range
constexpr auto kApplyInterval = std::chrono::milliseconds(250);
constexpr std::string_view kBigWorld = "Lens.Gameplay.Modules.BigWorld";
constexpr std::string_view kModule = "GameAssembly.dll";

// Kibo battle_catalog / aura defaults and ranges.
constexpr float kAuraRadius[]{1.0f, 200.0f}, kAuraInterval[]{0.2f, 2.0f}, kDuelInterval[]{0.2f, 2.0f};
constexpr int kAuraTargets[]{1, 20};
constexpr int kDuelHits[]{1, 64};

struct Settings {
    int god{0};
    int stealth{0};
    int multiHit{0};
    std::uint32_t multiHitCount{3};
    int noSkillCd{0};
    int aura{0};
    float auraRadius{25.0f};
    int auraMaxTargets{8};
    float auraInterval{0.6f};
    int auraKillFlash{0};
    int auraKillColorful{0};
    int auraKeepHp{0};
    int duelKill{0};
    int duelGuard{0};
    int duelHits{24};
    float duelInterval{0.5f};
    bool operator==(const Settings&) const = default;
};
NLOHMANN_DEFINE_TYPE_NON_INTRUSIVE_WITH_DEFAULT(Settings, god, stealth, multiHit, multiHitCount, noSkillCd, aura,
                                                auraRadius, auraMaxTargets, auraInterval, auraKillFlash,
                                                auraKillColorful, auraKeepHp, duelKill, duelGuard, duelHits, duelInterval)

Json Schema() {
    return ObjectSchema({{"god", ToggleSchema()}, {"stealth", ToggleSchema()}, {"multiHit", ToggleSchema()},
                         {"multiHitCount", {{"type", "integer"}, {"minimum", 1}, {"maximum", kMaximumHits}}},
                         {"noSkillCd", ToggleSchema()}, {"aura", ToggleSchema()},
                         {"auraRadius", NumberSchema(kAuraRadius[0], kAuraRadius[1])},
                         {"auraMaxTargets", {{"type", "integer"}, {"minimum", kAuraTargets[0]}, {"maximum", kAuraTargets[1]}}},
                         {"auraInterval", NumberSchema(kAuraInterval[0], kAuraInterval[1])},
                         {"auraKillFlash", ToggleSchema()}, {"auraKillColorful", ToggleSchema()},
                         {"auraKeepHp", ToggleSchema()}, {"duelKill", ToggleSchema()}, {"duelGuard", ToggleSchema()},
                         {"duelHits", {{"type", "integer"}, {"minimum", kDuelHits[0]}, {"maximum", kDuelHits[1]}}},
                         {"duelInterval", NumberSchema(kDuelInterval[0], kDuelInterval[1])}});
}
bool Valid(const Settings& s) {
    return Toggle(s.god) && Toggle(s.stealth) && Toggle(s.multiHit) && s.multiHitCount >= 1 &&
           s.multiHitCount <= kMaximumHits && Toggle(s.noSkillCd) && Toggle(s.aura) &&
           Range(s.auraRadius, kAuraRadius[0], kAuraRadius[1]) && s.auraMaxTargets >= kAuraTargets[0] &&
           s.auraMaxTargets <= kAuraTargets[1] && Range(s.auraInterval, kAuraInterval[0], kAuraInterval[1]) &&
           Toggle(s.auraKillFlash) && Toggle(s.auraKillColorful) && Toggle(s.auraKeepHp) && Toggle(s.duelKill) && Toggle(s.duelGuard) && s.duelHits >= kDuelHits[0] && s.duelHits <= kDuelHits[1] &&
           Range(s.duelInterval, kDuelInterval[0], kDuelInterval[1]);
}

// Value types passed by pointer under the x64 IL2CPP ABI; sizes are checked against live metadata.
struct alignas(8) VerifyInfo { std::byte bytes[40]; };     // CustomBattleVerifyInfo, battleIndex first
struct alignas(8) CollisionInfo { std::byte bytes[48]; };  // Lens.Gameplay.Modules.BigWorld.CollisionInfo

using DamageFn = void (*)(Obj*, Obj*, const MethodInfo*);
using RentFn = Obj* (*)(Obj*, const MethodInfo*);
using FreeFn = void (*)(Obj*, const MethodInfo*);
using CopyFn = void (*)(Obj*, Obj**, const MethodInfo*);
using ExecutorFn = void (*)(Obj*, Obj*, Obj*, Obj*, Obj*, const MethodInfo*);
using VerifyFn = void (*)(Obj*, VerifyInfo*, const MethodInfo*);
using CollisionFn = void (*)(Obj*, CollisionInfo*, const MethodInfo*);

struct Native {
    std::uintptr_t address{};
    const MethodInfo* method{};
    template <class F> F Get() const noexcept { return reinterpret_cast<F>(address); }
};

// Everything the detour touches. Written on Game while the hook is absent, read-only afterwards.
struct DamageContract {
    std::uint32_t klass{};  // Il2CppObject class pointer, from the profile
    std::uint32_t verify_reset{};
    std::uint32_t alive_data{};
    std::array<std::uint32_t, 4> handles{};  // attacker, executor, source, creator (SetExecutor order)
    std::uint32_t verify{}, collision{}, layers{}, parent{}, critical{}, collision_type{};
    std::uint32_t executed{}, free{}, remote{}, shake{};
    std::uint32_t source_player{}, source_entity{}, attacker_entity{};
    std::uint32_t entity_id{}, player_id{}, camp{};
    std::uint32_t alive_state{}, be_kill{}, alive_property{}, hp{}, damage_index{};
    std::uintptr_t entry{};
    Native rent, release, copy, executor, set_verify, set_collision;
    azur::Class* damage_class{};
    Obj* damage_type{};
    CabbirdIl2CppGCHandleV1 type_handle{};
    std::int32_t alive_value{};
};

enum class Feature : std::size_t { God, Stealth, MultiHit, NoCd, Aura, Duel, Count };

struct Context {
    explicit Context(const CabbirdHostApiV1* host) : text(host) {}
    Localizer text;
    ConfigStore config;
    const CabbirdCoreServiceV1* core{};
    const CabbirdUiServiceV1* ui{};
    const CabbirdIl2CppServiceV1* il2cpp{};
    const CabbirdWindowServiceV1* windows{};
    const CabbirdGameLifecycleServiceV1* lifecycle{};
    const CabbirdHookServiceV1* hook{};
    const CabbirdUnityMetadataServiceV1* metadata{};
    const CabbirdUnityPlayerServiceV1* player{};
    CabbirdGenerationHandleV1 window{}, cleanup{};
    std::string title;

    // Render-owned.
    Settings settings;
    std::array<std::string, static_cast<std::size_t>(Feature::Count)> shown_errors;

    // Render -> Game.
    std::atomic<bool> god{}, stealth{}, multi{};
    std::atomic<std::uint32_t> hits{3};
    std::atomic<bool> no_cd{}, aura{}, aura_flash{}, aura_colorful{}, aura_keep{};
    std::atomic<float> aura_radius{25.0f};
    std::atomic<int> aura_targets{8}, aura_interval_ms{600};
    std::atomic<bool> duel{}, duel_guard{};
    std::atomic<int> duel_interval_ms{500}, duel_max_hits{24};

    // Game -> Render, guarded by `lock`; render only try_locks.
    std::mutex lock;
    std::array<std::string, static_cast<std::size_t>(Feature::Count)> errors;
    std::atomic<std::uint64_t> extra_hits{};
    std::atomic<std::uint64_t> aura_hits{}, aura_kills{}, aura_skipped{}, aura_passes{};
    enum class DuelState : int { Idle, Wait, Run };
    std::atomic<DuelState> duel_state{DuelState::Idle};
    std::atomic<std::uint64_t> duel_hits{}, duel_targets{};

    // Game-owned.
    Clock::time_point next_apply{};
    bool bound{};
    const MethodInfo *set_ignore{}, *get_ignore{}, *hero_get{}, *control_get{}, *stealth_add{}, *stealth_remove{};
    azur::Field *handle_entity{}, *entity_data{}, *control_property{}, *stealth_counter{};
    azur::Class* alive_class{};
    bool god_saved{}, god_original{};
    CabbirdIl2CppGCHandleV1 stealth_handle{};
    std::optional<Profile> profile;
    bool damage_native{}, damage_ready{}, damage_failed{};
    DamageContract damage;
    std::uintptr_t original{};
    CabbirdGenerationHandleV1 hook_handle{};
    std::atomic<DWORD> game_thread{};
    bool due_apply{}, due_aura{}, due_duel{}, duel_active{};
    Clock::time_point next_aura{}, next_duel{};
    azur::LuaBridge bridge;
    bool aura_active{};
    bool cd_bound{};
    const MethodInfo *clear_all{}, *skill_property_get{}, *skills_get{}, *alive_property_get{}, *max_sp_get{},
        *set_sp{}, *charge_set{};
    azur::Field* charge_max{};
    azur::Class *cool_down_class{}, *skill_property_class{};
};

std::atomic<Context*> g_context{};
// Multi-hit re-entry depth. Only the game thread passes the hook's thread check before Depth is
// taken, so one counter suffices; Cabbird rejects plugin images that declare static TLS.
std::atomic<int> g_depth{};

void Log(Context& c, std::uint32_t level, std::string_view message) noexcept {
    if (!c.core || !c.core->log) return;
    try { c.core->log(c.core->user, level, StringView(message)); } catch (...) {}
}

std::string Detail(CabbirdStatusV1 status) {
    std::string text = "status " + std::to_string(status.code);
    if (status.message.data && status.message.size) text += ": " + std::string(status.message.data, status.message.size);
    return text;
}

void Report(Context& c, Feature feature, std::string error) {
    auto& slot = c.errors[static_cast<std::size_t>(feature)];
    {
        std::scoped_lock guard(c.lock);
        if (slot == error) return;
        slot = error;
    }
    if (!error.empty()) Log(c, CABBIRD_CORE_LOG_LEVEL_V1_WARNING, "azur.combat: " + error);
}

template <class F>
void Step(Context& c, Feature feature, F&& body) {
    try {
        body();
        Report(c, feature, {});
    } catch (const std::exception& error) { Report(c, feature, error.what()); }
}

template <class T>
T& At(Obj* object, std::uint32_t offset) noexcept {
    return *reinterpret_cast<T*>(reinterpret_cast<std::byte*>(object) + offset);
}

// ---------------------------------------------------------------------------------------------
// God mode and stealth (Game, inside with_runtime)

void BindManaged(Context& c, const azur::Managed& m) {
    if (c.bound) return;
    const std::string bw(kBigWorld);
    auto* manager = m.RequireClass(bw, "EntityManager");
    auto* handle = m.RequireClass(bw, "EntityHandle");
    auto* entity = m.RequireClass(bw, "Entity");
    auto* control = m.RequireClass(bw, "ControlProperty");
    const auto handle_type = bw + ".EntityHandle";
    c.alive_class = m.RequireClass(bw, "AliveData");
    c.set_ignore = m.RequireMethod(manager, "SetHeroIgnoreHurt", {"System.Boolean"}, "System.Void", true);
    c.get_ignore = m.RequireMethod(manager, "get_IsHeroIgnoreHurt", {}, "System.Boolean", true);
    c.hero_get = m.RequireMethod(manager, "get_ControllingHeroEntity", {}, handle_type, true);
    c.control_get = m.RequireMethod(manager, "get_ControllingEntity", {}, handle_type, true);
    c.stealth_add = m.RequireMethod(control, "AddStealthCounter", {}, "System.Void");
    c.stealth_remove = m.RequireMethod(control, "RemoveStealthCounter", {}, "System.Void");
    c.handle_entity = m.RequireField(handle, "<entity>k__BackingField", bw + ".Entity");
    c.entity_data = m.RequireField(entity, "data", bw + ".BaseData");
    c.control_property = m.RequireField(c.alive_class, "<controlProperty>k__BackingField", bw + ".ControlProperty");
    c.stealth_counter = m.RequireField(control, "m_stealthCounter", "System.Int32");
    c.bound = true;
}

// Kibo ControlledData: the controlling hero, else the controlling entity.
Obj* ControlledData(Context& c, const azur::Managed& m) {
    auto* handle = m.Call(c.hero_get);
    if (!handle) handle = m.Call(c.control_get);
    auto* entity = handle ? m.Read<Obj*>(handle, c.handle_entity) : nullptr;
    auto* data = entity ? m.Read<Obj*>(entity, c.entity_data) : nullptr;
    return m.DerivesFrom(data, c.alive_class) ? data : nullptr;
}

void ApplyGod(Context& c, const azur::Managed& m, bool want) {
    if (want) {
        if (!c.god_saved) {
            c.god_original = m.Call<bool>(c.get_ignore, "System.Boolean");
            c.god_saved = true;
        }
        bool on = true;
        m.Call(c.set_ignore, nullptr, {&on});
    } else if (c.god_saved) {
        bool value = c.god_original;
        m.Call(c.set_ignore, nullptr, {&value});
        c.god_saved = false;
    }
}

void DropStealth(Context& c, const azur::Managed& m) {
    if (!c.stealth_handle) return;
    const auto& api = m.Api();
    auto* held = api.il2cpp_gchandle_get_target(c.stealth_handle);
    api.il2cpp_gchandle_free(c.stealth_handle);
    c.stealth_handle = nullptr;
    if (held) m.Call(c.stealth_remove, held);
}

void ApplyStealth(Context& c, const azur::Managed& m, bool want) {
    if (!want) return DropStealth(c, m);
    auto* data = ControlledData(c, m);
    auto* control = data ? m.Read<Obj*>(data, c.control_property) : nullptr;
    if (!control) return;
    const auto& api = m.Api();
    auto* held = c.stealth_handle ? api.il2cpp_gchandle_get_target(c.stealth_handle) : nullptr;
    if (held != control) {
        DropStealth(c, m);
        m.Call(c.stealth_add, control);
        c.stealth_handle = api.il2cpp_gchandle_new(control, false);
    } else if (m.Read<std::int32_t>(control, c.stealth_counter) <= 0) {
        m.Call(c.stealth_add, control);
    }
}

// ---------------------------------------------------------------------------------------------
// No skill cooldown (Cabbird NoSkillCD, JP dump): cooldowns, charges and SP of the controlled character

void BindCooldown(Context& c, const azur::Managed& m) {
    if (c.cd_bound) return;
    const std::string bw(kBigWorld);
    auto* manager = m.RequireClass(bw, "SkillCDManager");
    auto* alive_property = m.RequireClass(bw, "AliveProperty");
    c.skill_property_class = m.RequireClass(bw, "SkillProperty");
    c.cool_down_class = m.RequireClass(bw, "CoolDown");
    c.clear_all = m.RequireMethod(manager, "ClearAllSkillCoolDown", {bw + ".AliveData"}, "System.Void", true);
    c.skill_property_get = m.RequireMethod(c.alive_class, "get_skillProperty", {}, bw + ".SkillProperty");
    c.alive_property_get = m.RequireMethod(c.alive_class, "get_aliveProperty", {}, bw + ".AliveProperty");
    c.max_sp_get = m.RequireMethod(alive_property, "get_maxSp", {}, "System.Single");
    c.set_sp = m.RequireMethod(alive_property, "SetSp", {"System.Single", "System.Boolean"}, "System.Void");
    c.charge_set = m.RequireMethod(c.cool_down_class, "set_currentChargeCount", {"System.Int32"}, "System.Void");
    c.charge_max = m.RequireField(c.cool_down_class, "chargeMaxCount", "System.Int32");
    // List<SkillProperty.Skill>: the generic name is not stable across dumps, so match by name and arity.
    c.skills_get = m.Api().il2cpp_class_get_method_from_name(c.skill_property_class, "get_skills", 0);
    azur::Require(c.skills_get != nullptr, "SkillProperty.get_skills is unavailable");
    c.cd_bound = true;
}

void FillCharges(Context& c, const azur::Managed& m, Obj* data) {
    auto* property = m.Call(c.skill_property_get, data);
    auto* skills = property ? m.Call(c.skills_get, property) : nullptr;
    if (!skills) return;
    const auto& api = m.Api();
    const auto& runtime = m.Context();
    auto* list = api.il2cpp_object_get_class(skills);
    const auto* count_get = runtime.FindMethodBySignature(list, "get_Count", {});
    const auto* item_get = runtime.FindMethodBySignature(list, "get_Item", {"System.Int32"});
    azur::Require(count_get && item_get, "The skill list has no Count/Item");
    const auto count = m.Call<std::int32_t>(count_get, "System.Int32", skills);
    if (count <= 0 || count > 64) return;
    const MethodInfo* cool_down_get{};
    for (std::int32_t i = 0; i < count; ++i) {
        auto* skill = m.Call(item_get, skills, {&i});
        if (!skill) continue;
        if (!cool_down_get)
            cool_down_get = runtime.FindMethod(api.il2cpp_object_get_class(skill), "get_coolDown", 0);
        azur::Require(cool_down_get != nullptr, "Skill.get_coolDown is unavailable");
        auto* cool_down = m.Call(cool_down_get, skill);
        if (!m.DerivesFrom(cool_down, c.cool_down_class)) continue;
        auto charges = m.Read<std::int32_t>(cool_down, c.charge_max);
        if (charges > 0) m.Call(c.charge_set, cool_down, {&charges});
    }
}

void ApplyNoCooldown(Context& c, const azur::Managed& m) {
    BindCooldown(c, m);
    auto* data = ControlledData(c, m);
    if (!data) return;
    m.Call(c.clear_all, nullptr, {data});
    FillCharges(c, m, data);
    if (auto* alive = m.Call(c.alive_property_get, data)) {
        auto sp = m.Call<float>(c.max_sp_get, "System.Single", alive);
        bool from_server = true;  // as NoSkillCD: the client accepts the value without a request
        if (sp > 0.0f) m.Call(c.set_sp, alive, {&sp, &from_server});
    }
}

// ---------------------------------------------------------------------------------------------
// Kill aura (Kibo aura.lua: "hit|dead|shinySkipped|error")

void AuraPass(Context& c, const azur::Managed& m) {
    std::string error, result;
    azur::Require(c.bridge.Bind(m.Context(), error), error);
    azur::Require(c.bridge.Started(m.Context(), error), error.empty() ? "Lua runtime has not started" : error);
    azur::Require(azur::EnsureLuaModule(m.Context(), c.bridge, azur::LuaModule::Aura, error), error);
    char source[160];
    std::snprintf(source, sizeof(source), "return __kibo_aura.pass(%.1f,%d,%d,%d,nil,%d)", c.aura_radius.load(),
                  c.aura_targets.load(), c.aura_flash.load() ? 1 : 0, c.aura_colorful.load() ? 1 : 0,
                  c.aura_keep.load() ? 1 : 0);
    azur::Require(azur::LuaCall(m.Context(), c.bridge, source, result, error), error);
    c.aura_active = true;
    c.aura_passes.fetch_add(1, std::memory_order_relaxed);
    std::array<std::string, 4> parts;
    std::size_t index{}, start{};
    for (std::size_t i = 0; i <= result.size() && index < parts.size(); ++i) {
        if (i == result.size() || (result[i] == '|' && index + 1 < parts.size())) {
            parts[index++] = result.substr(start, i - start);
            start = i + 1;
        }
    }
    const auto number = [](const std::string& text) -> std::uint64_t {
        try { return text.empty() ? 0 : std::stoull(text); } catch (...) { return 0; }
    };
    c.aura_hits.fetch_add(number(parts[0]), std::memory_order_relaxed);
    c.aura_kills.fetch_add(number(parts[1]), std::memory_order_relaxed);
    c.aura_skipped.store(number(parts[2]), std::memory_order_relaxed);
    azur::Require(parts[3].empty(), "aura: " + parts[3]);
}

// Kibo ring against an NPC (aura.lua __kibo_aura.duel: "idle|wait|run|error" | hits | targets | error)
void DuelPass(Context& c, const azur::Managed& m) {
    std::string error, result;
    azur::Require(c.bridge.Bind(m.Context(), error), error);
    azur::Require(c.bridge.Started(m.Context(), error), error.empty() ? "Lua runtime has not started" : error);
    azur::Require(azur::EnsureLuaModule(m.Context(), c.bridge, azur::LuaModule::Aura, error), error);
    const bool kill = c.duel.load(), guard = c.duel_guard.load();
    const std::string source = std::string("return __kibo_aura.duel(") + (kill ? "1" : "0") + "," + (guard ? "1" : "0") +
                               "," + std::to_string(c.duel_max_hits.load()) + ")";
    azur::Require(azur::LuaCall(m.Context(), c.bridge, source.c_str(), result, error), error);
    c.duel_active = kill || guard;
    std::array<std::string, 4> parts;
    std::size_t index{}, start{};
    for (std::size_t i = 0; i <= result.size() && index < parts.size(); ++i) {
        if (i == result.size() || (result[i] == '|' && index + 1 < parts.size())) {
            parts[index++] = result.substr(start, i - start);
            start = i + 1;
        }
    }
    const auto number = [](const std::string& text) -> std::uint64_t {
        try { return text.empty() ? 0 : std::stoull(text); } catch (...) { return 0; }
    };
    azur::Require(parts[0] != "error", "duel: " + parts[3]);
    c.duel_state.store(parts[0] == "run" ? Context::DuelState::Run
                       : parts[0] == "wait" ? Context::DuelState::Wait : Context::DuelState::Idle);
    c.duel_hits.fetch_add(number(parts[1]), std::memory_order_relaxed);
    c.duel_targets.fetch_add(number(parts[2]), std::memory_order_relaxed);
}

void AuraStop(Context& c, const azur::Managed& m) {
    if (!c.aura_active) return;
    c.aura_active = false;
    std::string ignored, error;
    if (c.bridge.Bound())
        azur::LuaCall(m.Context(), c.bridge, "local s = rawget(_G, '__kibo_aura') if s then return s.stop() end",
                      ignored, error);
}

// ---------------------------------------------------------------------------------------------
// Multi-hit binding

std::uint32_t Offset(Context& c, std::string_view owner, std::string_view name, std::string_view type,
                     std::uint32_t size) {
    const CabbirdUnityFieldRequestV1 request{sizeof(request), size, StringView(owner), StringView(name),
                                             StringView(type)};
    CabbirdUnityFieldResultV1 result{sizeof(result)};
    const auto status = c.metadata->resolve_instance_field(c.metadata->user, &request, &result);
    if (!Succeeded(status))
        azur::Fail("Field " + std::string(owner) + "." + std::string(name) + " unavailable (" + Detail(status) + ")");
    return result.offset;
}

std::uintptr_t Address(Context& c, bool is_static, std::string_view owner, std::string_view name,
                       std::string_view result_type, std::initializer_list<std::string_view> parameters) {
    std::array<CabbirdStringViewV1, 4> types{};
    std::size_t count{};
    for (const auto parameter : parameters) types[count++] = StringView(parameter);
    const CabbirdUnityMethodRequestV1 request{
        sizeof(request),
        static_cast<std::uint32_t>(is_static ? CABBIRD_UNITY_METHOD_V1_STATIC : CABBIRD_UNITY_METHOD_V1_INSTANCE),
        StringView(kModule), StringView(owner), StringView(name), StringView(result_type),
        count ? types.data() : nullptr, count};
    CabbirdUnityMethodResultV1 result{sizeof(result)};
    const auto status = c.metadata->resolve_method(c.metadata->user, &request, &result);
    if (!Succeeded(status) || !result.address)
        azur::Fail("Method " + std::string(owner) + "." + std::string(name) + " unavailable (" + Detail(status) + ")");
    return result.address;
}

// Game, outside with_runtime: the damage entry from the profile, cross-checked with live metadata,
// plus every native entry and field the detour uses.
void BindDamageNative(Context& c) {
    if (c.damage_native) return;
    azur::Require(c.profile.has_value(), "The combat compatibility profile is unavailable");
    auto& d = c.damage;
    const auto& profile = *c.profile;
    d.klass = static_cast<std::uint32_t>(profile.Value("objectClassOffset", 64, alignof(void*)));
    d.verify_reset = static_cast<std::uint32_t>(profile.Value("verifyResetPrefixBytes", sizeof(VerifyInfo)));
    const auto entry = ResolveProfileSymbolRva(c.core, profile, "damageEntry");
    if (!entry) azur::Fail("Damage entry does not match the profile (" + entry.error + ")");
    const std::string bw(kBigWorld);
    const auto system = bw + ".AliveElementSystem", base = bw + ".BaseElement",
               damage_base = bw + ".DamageElementBase", damage = bw + ".DamageElement",
               handle = bw + ".EntityHandle", data = bw + ".BaseData", alive = bw + ".AliveData";
    d.entry = Address(c, false, system, "OnExecuteDamageElement", "System.Void", {damage_base});
    azur::Require(d.entry == entry.address, "Damage entry disagrees with live metadata");
    d.rent.address = Address(c, true, "Lens.Framework.ClassManager", "Get", "Lens.Framework.IClass", {"System.Type"});
    d.release.address =
        Address(c, true, "Lens.Framework.ClassManager", "Free", "System.Void", {"Lens.Framework.IClass"});
    d.copy.address = Address(c, false, damage, "CopyTo", "System.Void", {bw + ".IElement&"});
    d.executor.address = Address(c, false, base, "SetExecutor", "System.Void", {handle, handle, handle, handle});
    d.set_verify.address = Address(c, false, base, "set_elementVerifyInfo", "System.Void", {"CustomBattleVerifyInfo"});
    d.set_collision.address =
        Address(c, false, damage_base, "SetCurrentCollisionInfo", "System.Void", {bw + ".CollisionInfo"});

    d.alive_data = Offset(c, system, "m_aliveData", alive, sizeof(void*));
    const char* handle_names[]{"m_attackerHandler", "m_executorHandler", "m_sourceHandler", "m_creatorHandler"};
    for (std::size_t i = 0; i < d.handles.size(); ++i) d.handles[i] = Offset(c, base, handle_names[i], handle, sizeof(void*));
    d.verify = Offset(c, base, "<elementVerifyInfo>k__BackingField", "CustomBattleVerifyInfo", sizeof(VerifyInfo));
    d.layers = Offset(c, base, "m_numberLayers", "System.Int32", 4);
    d.parent = Offset(c, base, "<parentUniqueId>k__BackingField", "System.UInt64", 8);
    d.executed = Offset(c, base, "p_executed", "System.Boolean", 1);
    d.free = Offset(c, base, "m_free", "System.Boolean", 1);
    d.remote = Offset(c, base, "<isRemote>k__BackingField", "System.Boolean", 1);
    d.source_player = Offset(c, base, "p_sourcePlayerEntityID", "System.Int32", 4);
    d.source_entity = Offset(c, base, "p_sourceEntityID", "System.Int32", 4);
    d.attacker_entity = Offset(c, base, "p_attackerEntityID", "System.Int32", 4);
    d.collision = Offset(c, damage_base, "<collisionInfo>k__BackingField", bw + ".CollisionInfo", sizeof(CollisionInfo));
    d.critical = Offset(c, damage_base, "<criticalRandom>k__BackingField", "System.Int32", 4);
    d.collision_type = Offset(c, damage_base, "collisionType", bw + ".PreciseCollisionType", 4);
    d.shake = Offset(c, damage_base, "m_useShake", "System.Boolean", 1);
    d.entity_id = Offset(c, data, "<entityId>k__BackingField", "System.Int32", 4);
    d.player_id = Offset(c, data, "<playerId>k__BackingField", "System.Int32", 4);
    d.camp = Offset(c, data, "<campType>k__BackingField", bw + ".ECampType", 4);
    d.alive_state = Offset(c, alive, "<aliveState>k__BackingField", bw + ".EEntityAliveState", 4);
    d.be_kill = Offset(c, alive, "IsBeKill", "System.Boolean", 1);
    d.alive_property = Offset(c, alive, "<aliveProperty>k__BackingField", bw + ".AliveProperty", sizeof(void*));
    d.hp = Offset(c, bw + ".AliveProperty", "m_hp", "System.Single", 4);
    d.damage_index = Offset(c, bw + ".AliveProperty", "m_totalDamageIndexValue", "System.Single", 4);
    c.damage_native = true;
}

// Game, inside with_runtime: MethodInfo identities, the pooled type and the Alive state value.
void BindDamageManaged(Context& c, const azur::Managed& m) {
    auto& d = c.damage;
    const std::string bw(kBigWorld);
    auto* pool = m.RequireClass("Lens.Framework", "ClassManager");
    auto* base = m.RequireClass(bw, "BaseElement");
    auto* damage_base = m.RequireClass(bw, "DamageElementBase");
    d.damage_class = m.RequireClass(bw, "DamageElement");
    const auto handle = bw + ".EntityHandle";
    d.rent.method = m.RequireMethod(pool, "Get", {"System.Type"}, "Lens.Framework.IClass", true);
    d.release.method = m.RequireMethod(pool, "Free", {"Lens.Framework.IClass"}, "System.Void", true);
    d.copy.method = m.RequireMethod(d.damage_class, "CopyTo", {bw + ".IElement&"}, "System.Void");
    d.executor.method = m.RequireMethod(base, "SetExecutor", {handle, handle, handle, handle}, "System.Void");
    d.set_verify.method = m.RequireMethod(base, "set_elementVerifyInfo", {"CustomBattleVerifyInfo"}, "System.Void");
    d.set_collision.method =
        m.RequireMethod(damage_base, "SetCurrentCollisionInfo", {bw + ".CollisionInfo"}, "System.Void");
    auto* state = m.RequireClass(bw, "EEntityAliveState");
    auto* alive = m.RequireField(state, "Alive", bw + ".EEntityAliveState");
    m.Api().il2cpp_field_static_get_value(alive, &d.alive_value);
    const auto& api = m.Api();
    auto* type = api.il2cpp_type_get_object(api.il2cpp_class_get_type(d.damage_class));
    azur::Require(type != nullptr, "DamageElement runtime type is not ready");
    d.type_handle = api.il2cpp_gchandle_new(type, true);
    d.damage_type = type;
    c.damage_ready = true;
}

// ---------------------------------------------------------------------------------------------
// Multi-hit detour (Game, inside game code: native entries and offsets only)

class CallbackLease {
public:
    explicit CallbackLease(const Context& c) noexcept : hook_(c.hook) {
        held_ = Succeeded(hook_->begin_callback(hook_->user, c.hook_handle, &lease_));
    }
    ~CallbackLease() {
        if (held_) static_cast<void>(hook_->end_callback(hook_->user, lease_));
    }
    explicit operator bool() const noexcept { return held_; }

private:
    const CabbirdHookServiceV1* hook_;
    CabbirdGenerationHandleV1 lease_{};
    bool held_{};
};

struct Depth {
    Depth() noexcept { g_depth.fetch_add(1, std::memory_order_relaxed); }
    ~Depth() { g_depth.fetch_sub(1, std::memory_order_relaxed); }
};

struct Controlled {
    std::int32_t entity{}, player{}, camp{};
};

bool ControlledNow(const Context& c, Controlled& out) noexcept {
    CabbirdUnityPlayerSnapshotV1 snapshot{sizeof(snapshot)};
    if (!Succeeded(c.player->snapshot(c.player->user, &snapshot)) || !(snapshot.flags & CABBIRD_UNITY_PLAYER_V1_VALID) ||
        (snapshot.flags & CABBIRD_UNITY_PLAYER_V1_IDENTITY_PROXIMITY) || !snapshot.entity_id)
        return false;
    auto* data = reinterpret_cast<Obj*>(static_cast<std::uintptr_t>(snapshot.entity_id));
    const auto& d = c.damage;
    out = {At<std::int32_t>(data, d.entity_id), At<std::int32_t>(data, d.player_id), At<std::int32_t>(data, d.camp)};
    return out.entity != 0;
}

// The hit comes from the player, a hero or a pet of the player.
bool OwnedSource(const DamageContract& d, Obj* element, const Controlled& me) noexcept {
    const auto player = At<std::int32_t>(element, d.source_player);
    if (player != 0) return player == me.entity || (me.player != 0 && player == me.player);
    return At<std::int32_t>(element, d.source_entity) == me.entity ||
           At<std::int32_t>(element, d.attacker_entity) == me.entity;
}

// Kibo Friendly(): the same entity, one of the player's own, or the same camp.
bool Friendly(const DamageContract& d, Obj* victim, const Controlled& me) noexcept {
    if (At<std::int32_t>(victim, d.entity_id) == me.entity) return true;
    if (me.player != 0 && At<std::int32_t>(victim, d.player_id) == me.player) return true;
    return me.camp != 0 && At<std::int32_t>(victim, d.camp) == me.camp;
}

bool Alive(const DamageContract& d, Obj* victim) noexcept {
    if (At<std::int32_t>(victim, d.alive_state) != d.alive_value || At<bool>(victim, d.be_kill)) return false;
    auto* alive = At<Obj*>(victim, d.alive_property);
    return alive && At<float>(alive, d.hp) + At<float>(alive, d.damage_index) > 0.0f;
}

// Per-hit inputs that CopyTo does not carry (Kibo DamageSnapshot).
struct Hit {
    std::array<Obj*, 4> handles{};
    VerifyInfo verify{};
    CollisionInfo collision{};
    std::int32_t layers{}, critical{}, collision_type{};
    std::uint64_t parent{};
};

Hit Snapshot(const DamageContract& d, Obj* element) noexcept {
    Hit hit;
    for (std::size_t i = 0; i < hit.handles.size(); ++i) hit.handles[i] = At<Obj*>(element, d.handles[i]);
    std::memcpy(&hit.verify, &At<std::byte>(element, d.verify), sizeof(hit.verify));
    std::memcpy(&hit.collision, &At<std::byte>(element, d.collision), sizeof(hit.collision));
    hit.layers = At<std::int32_t>(element, d.layers);
    hit.parent = At<std::uint64_t>(element, d.parent);
    hit.critical = At<std::int32_t>(element, d.critical);
    hit.collision_type = At<std::int32_t>(element, d.collision_type);
    return hit;
}

// Kibo Clone(): a pooled DamageElement carrying `source`'s configuration and this hit's inputs. The
// verify info keeps the hit's identity but drops its battle index, which the game assigns per report.
Obj* Clone(const DamageContract& d, Obj* source, const Hit& hit) {
    auto* rented = d.rent.Get<RentFn>()(d.damage_type, d.rent.method);
    if (!rented) return nullptr;
    try {
        azur::Require(At<azur::Class*>(rented, d.klass) == d.damage_class, "The pool returned a different element type");
        Obj* target = rented;
        d.copy.Get<CopyFn>()(source, &target, d.copy.method);
        azur::Require(target == rented, "CopyTo replaced the pooled element");
        d.executor.Get<ExecutorFn>()(rented, hit.handles[0], hit.handles[1], hit.handles[2], hit.handles[3],
                                     d.executor.method);
        auto verify = hit.verify;
        std::memset(verify.bytes, 0, d.verify_reset);
        d.set_verify.Get<VerifyFn>()(rented, &verify, d.set_verify.method);
        auto collision = hit.collision;
        d.set_collision.Get<CollisionFn>()(rented, &collision, d.set_collision.method);
        At<std::int32_t>(rented, d.layers) = hit.layers;
        At<std::uint64_t>(rented, d.parent) = hit.parent;
        At<std::int32_t>(rented, d.critical) = hit.critical;
        At<std::int32_t>(rented, d.collision_type) = hit.collision_type;
        At<bool>(rented, d.executed) = false;
        At<bool>(rented, d.free) = false;
        At<bool>(rented, d.remote) = false;
        At<bool>(rented, d.shake) = false;
        return rented;
    } catch (...) {
        d.release.Get<FreeFn>()(rented, d.release.method);
        throw;
    }
}

void DamageDetour(Obj* self, Obj* element, const MethodInfo* method) {
    auto* c = g_context.load(std::memory_order_acquire);
    if (!c) return;
    const CallbackLease lease(*c);
    if (!lease) return;
    const auto original = reinterpret_cast<DamageFn>(c->original);
    const auto count = c->hits.load(std::memory_order_relaxed);
    if (g_depth.load(std::memory_order_relaxed) || count <= 1 || !c->multi.load(std::memory_order_relaxed) || !self || !element ||
        GetCurrentThreadId() != c->game_thread.load(std::memory_order_relaxed))
        return original(self, element, method);
    bool called = false;
    try {
        const auto& d = c->damage;
        Controlled me;
        auto* victim = At<Obj*>(self, d.alive_data);
        if (At<azur::Class*>(element, d.klass) != d.damage_class || At<bool>(element, d.remote) ||
            At<bool>(element, d.free) || !victim || !ControlledNow(*c, me) || !OwnedSource(d, element, me) ||
            Friendly(d, victim, me)) {
            called = true;
            return original(self, element, method);
        }
        const auto hit = Snapshot(d, element);
        // The spare is copied before the original runs, while the element still holds this hit.
        auto* spare = Clone(d, element, hit);
        const Depth depth;
        called = true;
        original(self, element, method);
        for (std::uint32_t i = 1; i < count && spare; ++i) {
            if (!Alive(d, victim)) break;
            auto* next = i + 1 < count ? Clone(d, spare, hit) : nullptr;
            original(self, spare, method);
            c->extra_hits.fetch_add(1, std::memory_order_relaxed);
            spare = next;
        }
        if (spare) d.release.Get<FreeFn>()(spare, d.release.method);
    } catch (...) {
        if (!called) original(self, element, method);
    }
}

bool ReleaseHook(Context& c) {
    if (!c.hook_handle.id) return true;
    const auto status = c.hook->release(c.hook->user, c.hook_handle);
    if (!Succeeded(status) && status.code != CABBIRD_STATUS_V1_NOT_FOUND) return false;
    c.hook_handle = {};
    c.original = 0;
    return true;
}

void SyncHook(Context& c, bool want) {
    if (!want) {
        if (!ReleaseHook(c)) Report(c, Feature::MultiHit, "The damage hook could not be removed");
        return;
    }
    if (c.hook_handle.id || !c.damage_ready || c.damage_failed) return;
    g_context.store(&c, std::memory_order_release);
    const CabbirdHookRequestV1 request{sizeof(request), CABBIRD_HOOK_V1_FUNCTION, c.damage.entry,
                                       reinterpret_cast<void*>(&DamageDetour), StringView("azur.combat.multi-hit")};
    const auto status = c.hook->create(c.hook->user, &request, &c.original, &c.hook_handle);
    if (!Succeeded(status)) {
        c.damage_failed = true;
        c.hook_handle = {};
        Report(c, Feature::MultiHit, "The damage hook could not be installed (" + Detail(status) + ")");
    }
}

// ---------------------------------------------------------------------------------------------
// Game callbacks

CabbirdStatusV1 CABBIRD_CALL Work(void* raw, const CabbirdIl2CppApiV1* api) noexcept {
    auto& c = *static_cast<Context*>(raw);
    try {
        if (!api || api->struct_size < sizeof(*api) || api->api_version != 1) return Status(CABBIRD_STATUS_V1_UNAVAILABLE);
        const azur::Runtime runtime(*api);
        const azur::Managed m(runtime);
        const bool god = c.god.load(), stealth = c.stealth.load(), no_cd = c.no_cd.load();
        if (c.due_apply && (god || c.god_saved || stealth || c.stealth_handle || no_cd)) {
            try {
                BindManaged(c, m);
            } catch (const std::exception& error) {
                Report(c, no_cd ? Feature::NoCd : god ? Feature::God : Feature::Stealth, error.what());
                return Ok();
            }
            Step(c, Feature::God, [&] { ApplyGod(c, m, god); });
            Step(c, Feature::Stealth, [&] { ApplyStealth(c, m, stealth); });
            if (no_cd) Step(c, Feature::NoCd, [&] { ApplyNoCooldown(c, m); });
        }
        if (c.due_aura) {
            if (c.aura.load()) Step(c, Feature::Aura, [&] { AuraPass(c, m); });
            else Step(c, Feature::Aura, [&] { AuraStop(c, m); });
        }
        if (c.due_duel) Step(c, Feature::Duel, [&] { DuelPass(c, m); });
        if (c.multi.load() && c.damage_native && !c.damage_ready && !c.damage_failed) {
            try {
                BindDamageManaged(c, m);
            } catch (const std::exception& error) {
                c.damage_failed = true;
                Report(c, Feature::MultiHit, error.what());
            }
        }
        return Ok();
    } catch (...) { return Status(CABBIRD_STATUS_V1_FAILED); }
}

void CABBIRD_CALL Update(void* raw, double) noexcept {
    auto& c = *static_cast<Context*>(raw);
    try {
        c.game_thread.store(GetCurrentThreadId(), std::memory_order_relaxed);
        const bool multi = c.multi.load();
        if (multi && !c.damage_native && !c.damage_failed) {
            try {
                BindDamageNative(c);
            } catch (const std::exception& error) {
                c.damage_failed = true;
                Report(c, Feature::MultiHit, error.what());
            }
        }
        const auto now = Clock::now();
        const bool busy = c.god.load() || c.god_saved || c.stealth.load() || c.stealth_handle || c.no_cd.load() ||
                          (multi && c.damage_native && !c.damage_ready && !c.damage_failed);
        c.due_apply = busy && now >= c.next_apply;
        c.due_aura = (c.aura.load() || c.aura_active) && now >= c.next_aura;
        c.due_duel = (c.duel.load() || c.duel_guard.load() || c.duel_active) && now >= c.next_duel;
        if (c.due_apply) c.next_apply = now + kApplyInterval;
        if (c.due_aura) c.next_aura = now + std::chrono::milliseconds(c.aura_interval_ms.load());
        if (c.due_duel) c.next_duel = now + std::chrono::milliseconds(c.duel_interval_ms.load());
        if (c.due_apply || c.due_aura || c.due_duel) {
            const auto status = c.il2cpp->with_runtime(c.il2cpp->user, Work, &c);
            if (!Succeeded(status)) Log(c, CABBIRD_CORE_LOG_LEVEL_V1_WARNING, "azur.combat game callback: " + Detail(status));
        }
        SyncHook(c, multi);
    } catch (...) {}
}

CabbirdStatusV1 CABBIRD_CALL CleanupWork(void* raw, const CabbirdIl2CppApiV1* api) noexcept {
    auto& c = *static_cast<Context*>(raw);
    try {
        if (!api || api->struct_size < sizeof(*api) || api->api_version != 1) return Status(CABBIRD_STATUS_V1_UNAVAILABLE);
        const azur::Runtime runtime(*api);
        const azur::Managed m(runtime);
        if (c.bound) {
            try { ApplyGod(c, m, false); } catch (...) {}
            try { DropStealth(c, m); } catch (...) {}
        }
        try { AuraStop(c, m); } catch (...) {}
        return Ok();
    } catch (...) { return Status(CABBIRD_STATUS_V1_FAILED); }
}

// Game-domain stop cleanup: the host has removed the hook already; restore god mode and stealth.
CabbirdStatusV1 CABBIRD_CALL Cleanup(void* raw) noexcept {
    auto& c = *static_cast<Context*>(raw);
    if (!c.god_saved && !c.stealth_handle && !c.aura_active) return Ok();
    return c.il2cpp->with_runtime(c.il2cpp->user, CleanupWork, &c);
}

// ---------------------------------------------------------------------------------------------
// UI

void Publish(Context& c) {
    c.god.store(c.settings.god != 0);
    c.stealth.store(c.settings.stealth != 0);
    c.hits.store(c.settings.multiHitCount);
    c.multi.store(c.settings.multiHit != 0);
    c.no_cd.store(c.settings.noSkillCd != 0);
    c.aura_radius.store(c.settings.auraRadius);
    c.aura_targets.store(c.settings.auraMaxTargets);
    c.aura_interval_ms.store(static_cast<int>(c.settings.auraInterval * 1000.0f + 0.5f));
    c.aura_flash.store(c.settings.auraKillFlash != 0);
    c.aura_colorful.store(c.settings.auraKillColorful != 0);
    c.aura_keep.store(c.settings.auraKeepHp != 0);
    c.aura.store(c.settings.aura != 0);
    c.duel_interval_ms.store(static_cast<int>(c.settings.duelInterval * 1000.0f + 0.5f));
    c.duel.store(c.settings.duelKill != 0);
    c.duel_guard.store(c.settings.duelGuard != 0);
    c.duel_max_hits.store(c.settings.duelHits);
}

void DrawContent(Context& c) {
    const auto* ui = c.ui;
    const auto& t = c.text;
    auto& s = c.settings;
    {
        std::unique_lock guard(c.lock, std::try_to_lock);
        if (guard) c.shown_errors = c.errors;
    }
    const auto error = [&](Feature feature) {
        const auto& message = c.shown_errors[static_cast<std::size_t>(feature)];
        if (!message.empty()) ui->text_wrapped(ui->user, StringView("! " + message));
    };
    const auto wrapped = [&](const std::string& text) { ui->text_wrapped(ui->user, StringView(text)); };
    const auto text = [&](const std::string& value) { ui->text(ui->user, StringView(value)); };
    // Summary line: "● God · Stealth · Multi-hit (3) · Aura" or "○ All off".
    std::vector<std::string> on;
    if (s.god) on.push_back(t.Text("summary.god", "God"));
    if (s.stealth) on.push_back(t.Text("summary.stealth", "Stealth"));
    if (s.multiHit) on.push_back(Format(t, "summary.multi", "Multi-hit ({0})", {std::to_string(s.multiHitCount)}));
    if (s.noSkillCd) on.push_back(t.Text("summary.nocd", "No CD"));
    if (s.aura) on.push_back(t.Text("summary.aura", "Aura"));
    if (s.duelKill || s.duelGuard) on.push_back(t.Text("summary.duel", "Ring"));
    std::string summary;
    for (const auto& item : on) summary += (summary.empty() ? "● " : " · ") + item;
    wrapped(on.empty() ? t.Text("summary.off", "○ All off") : summary);
    if (ui->button_enabled(ui->user, StringView(t.Text("action.all_off", "Turn all off")), 0, 0, on.empty() ? 0 : 1)) {
        s.god = s.stealth = s.multiHit = s.noSkillCd = s.aura = s.duelKill = s.duelGuard = 0;
    }
    ui->same_line(ui->user, 0, -1);
    text(Format(t, "summary.count", "{0}/6 on", {std::to_string(on.size())}));
    ui->separator(ui->user);
    if (!ui->begin_tab_bar(ui->user, StringView("combat-tabs"), 0)) return;
    if (ui->begin_tab_item(ui->user, StringView(t.Text("tab.buffs", "Always-on buffs")), nullptr, 0, 1)) {
        ui->checkbox(ui->user, StringView(t.Text("god.enabled", "God mode")), &s.god);
        wrapped(t.Text("god.hint", "The character takes no damage; turning it off restores the game's own state"));
        error(Feature::God);
        ui->separator(ui->user);
        ui->checkbox(ui->user, StringView(t.Text("stealth.enabled", "Stealth")), &s.stealth);
        wrapped(t.Text("stealth.hint", "Monsters do not notice the player; follows character switches"));
        error(Feature::Stealth);
        ui->separator(ui->user);
        ui->checkbox(ui->user, StringView(t.Text("nocd.enabled", "No skill cooldown (full charges and energy)")),
                     &s.noSkillCd);
        wrapped(t.Text("nocd.hint", "Clears skill cooldowns and refills charges and energy (SP) every 0.25 s"));
        wrapped(t.Text("nocd.conflict", "▲ Do not run it together with Cabbird NoSkillCD"));
        error(Feature::NoCd);
        ui->end_tab_item(ui->user);
    }
    if (ui->begin_tab_item(ui->user, StringView(t.Text("tab.damage", "Damage and aura")), nullptr, 0, 1)) {
        ui->checkbox(ui->user, StringView(t.Text("multi.enabled", "Multi-hit")), &s.multiHit);
        if (s.multiHit) {
            ui->same_line(ui->user, 0, -1);
            text(Format(t, "multi.extra", "Extra hits: {0}", {std::to_string(c.extra_hits.load(std::memory_order_relaxed))}));
        }
        text(t.Text("multi.count", "Hits per attack (1-1024)"));
        ui->set_next_item_width(ui->user, 160.0f);
        ui->input_uint32(ui->user, StringView("##multi-count"), &s.multiHitCount, 1, 5);
        s.multiHitCount = std::clamp<std::uint32_t>(s.multiHitCount, 1, kMaximumHits);
        wrapped(t.Text("multi.hint", "Every hit runs N-1 more times with the same damage; the damage value itself is unchanged"));
        error(Feature::MultiHit);
        ui->separator(ui->user);
        ui->checkbox(ui->user, StringView(t.Text("aura.enabled", "Kill aura")), &s.aura);
        if (s.aura)
            wrapped(Format(t, "aura.stats", "Passes {0}  hits {1}  kills {2}  protected {3}",
                           {std::to_string(c.aura_passes.load(std::memory_order_relaxed)),
                            std::to_string(c.aura_hits.load(std::memory_order_relaxed)),
                            std::to_string(c.aura_kills.load(std::memory_order_relaxed)),
                            std::to_string(c.aura_skipped.load(std::memory_order_relaxed))}));
        wrapped(t.Text("aura.conflict", "▲ Do not run another kill aura (SS_AutoCollect, SS_KiboRoute, Kibo, KillAura) at the same time"));
        const auto slider = [&](const std::string& label, const char* id, float& value, const float (&range)[2]) {
            text(label);
            ui->set_next_item_width(ui->user, -1.0f);
            ui->slider_float(ui->user, StringView(id), &value, range[0], range[1]);
            value = std::clamp(value, range[0], range[1]);
        };
        slider(t.Text("aura.radius", "Radius (m)"), "##aura-radius", s.auraRadius, kAuraRadius);
        float targets = static_cast<float>(s.auraMaxTargets);
        const float target_range[2]{static_cast<float>(kAuraTargets[0]), static_cast<float>(kAuraTargets[1])};
        slider(t.Text("aura.targets", "Targets per pass"), "##aura-targets", targets, target_range);
        s.auraMaxTargets = static_cast<int>(targets + 0.5f);
        slider(t.Text("aura.interval", "Interval (s)"), "##aura-interval", s.auraInterval, kAuraInterval);
        ui->checkbox(ui->user, StringView(t.Text("aura.keep_hp", "Leave 1 HP (stop at 0.01% of max HP)")), &s.auraKeepHp);
        ui->separator(ui->user);
        wrapped(t.Text("aura.danger", "▲ Dangerous: rare kibo are protected by default; ticking these hits them too"));
        ui->checkbox(ui->user, StringView(t.Text("aura.kill_flash", "Also hit shiny kibo")), &s.auraKillFlash);
        ui->checkbox(ui->user, StringView(t.Text("aura.kill_colorful", "Also hit colorful or special kibo")),
                     &s.auraKillColorful);
        error(Feature::Aura);
        ui->separator(ui->user);
        ui->checkbox(ui->user, StringView(t.Text("duel.enabled", "Kibo ring vs NPC: knock out every enemy kibo on the field")),
                     &s.duelKill);
        ui->checkbox(ui->user, StringView(t.Text("duel.guard", "Kibo ring vs NPC: our kibo on the field take no damage")),
                     &s.duelGuard);
        if (s.duelKill || s.duelGuard) {
            switch (c.duel_state.load(std::memory_order_relaxed)) {
            case Context::DuelState::Idle: wrapped(t.Text("duel.idle", "Not in a kibo ring match against an NPC")); break;
            case Context::DuelState::Wait: wrapped(t.Text("duel.wait", "Waiting for the fight phase")); break;
            case Context::DuelState::Run:
                wrapped(Format(t, "duel.stats", "Hits {0}  enemies hit {1}",
                               {std::to_string(c.duel_hits.load(std::memory_order_relaxed)),
                                std::to_string(c.duel_targets.load(std::memory_order_relaxed))}));
                break;
            }
        }
        slider(t.Text("duel.interval", "Ring interval (s)"), "##duel-interval", s.duelInterval, kDuelInterval);
        float duel_hits = static_cast<float>(s.duelHits);
        const float duel_hit_range[2]{static_cast<float>(kDuelHits[0]), static_cast<float>(kDuelHits[1])};
        slider(t.Text("duel.hits", "Most hits per enemy per pass"), "##duel-hits", duel_hits, duel_hit_range);
        s.duelHits = static_cast<int>(duel_hits + 0.5f);
        error(Feature::Duel);
        ui->end_tab_item(ui->user);
    }
    ui->end_tab_bar(ui->user);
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
        const auto before = c.settings;
        DrawContent(c);
        if (c.settings == before) return;
        if (!Valid(c.settings)) {
            c.settings = before;
            return;
        }
        Publish(c);
        if (!c.config.Queue(Json(c.settings)))
            Log(c, CABBIRD_CORE_LOG_LEVEL_V1_WARNING, "azur.combat settings could not be queued for saving");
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
        c->hook = Query<CabbirdHookServiceV1>(host, CABBIRD_HOOK_SERVICE_V1_ID);
        c->metadata = Query<CabbirdUnityMetadataServiceV1>(host, CABBIRD_UNITY_METADATA_SERVICE_V1_ID);
        c->player = Query<CabbirdUnityPlayerServiceV1>(host, CABBIRD_UNITY_PLAYER_SERVICE_V1_ID);
        const auto* ui = c->ui;
        if (!c->core || !c->core->log || !c->core->read_memory || !c->core->module_base || !ui || !ui->text ||
            !ui->text_wrapped || !ui->checkbox || !ui->separator || !ui->input_uint32 || !ui->set_next_item_width ||
            !ui->slider_float ||
            !c->il2cpp || !c->il2cpp->with_runtime || !c->windows || !c->windows->register_window ||
            !c->windows->release_window || !c->windows->state || !c->windows->begin || !c->windows->end ||
            !c->lifecycle || !c->lifecycle->register_stop_cleanup || !c->lifecycle->unregister_stop_cleanup ||
            !c->hook || !c->hook->create || !c->hook->release || !c->hook->begin_callback || !c->hook->end_callback ||
            !c->metadata || !c->metadata->resolve_method || !c->metadata->resolve_instance_field || !c->player ||
            !c->player->snapshot)
            return Status(CABBIRD_STATUS_V1_UNAVAILABLE);

        if (auto profile = LoadProfile(Host(host), "compatibility.profile.json",
                                       {"ap", kModule, ".text", kContract}))
            c->profile = std::move(profile).value();
        else
            Log(*c, CABBIRD_CORE_LOG_LEVEL_V1_WARNING, "azur.combat profile unavailable: " + profile.error());

        const auto status = c->config.Bind(host, "combat-settings", Schema());
        if (!Succeeded(status)) return status;
        try {
            if (const auto json = c->config.Read()) {
                const auto loaded = json->get<Settings>();
                if (Valid(loaded)) c->settings = loaded;
            }
        } catch (...) {}
        Publish(*c);
        c->title = c->text.Text("window.title", "SS_Combat");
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
        spec.id = StringView("azur-combat");
        spec.title = StringView(c.title);
        spec.initial_width = 380;
        spec.initial_height = 420;
        spec.minimum_width = 260;
        spec.minimum_height = 140;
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
        if (!ReleaseHook(c) && Succeeded(result)) result = Status(CABBIRD_STATUS_V1_FAILED);
        g_context.store(nullptr, std::memory_order_release);
        if (c.damage.type_handle) {
            const auto status = c.il2cpp->release_handles(c.il2cpp->user, &c.damage.type_handle, 1);
            if (Succeeded(status)) c.damage.type_handle = nullptr;
            else if (Succeeded(result)) result = status;
        }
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
          StringView("azur.combat"), StringView("SS_Combat"), StringView("Azur"), StringView("0.3.7"),
          Load, Start, Stop, Unload, Update, Draw};
    return Ok();
}
