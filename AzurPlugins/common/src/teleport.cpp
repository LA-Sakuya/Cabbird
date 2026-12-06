#include "azur/teleport.hpp"

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <Windows.h>

#include <algorithm>
#include <cmath>
#include <string_view>

namespace azur {
namespace {
constexpr auto BW = "Lens.Gameplay.Modules.BigWorld";
constexpr auto MW = "Lens.Gameplay.Modules.BigWorld.CharacterMovement";
constexpr auto AZ = "Lens.Gameplay.Modules.Azur";
constexpr auto PM = "Azur.Gameplay.PlayerModule";
constexpr auto kVector3 = "UnityEngine.Vector3";
constexpr auto kBool = "System.Boolean";
constexpr auto kInt = "System.Int32";
constexpr auto kFloat = "System.Single";
// Original EPosLedgerSource argument used by Kibo's Position(), not an address or layout.
constexpr std::int32_t kLedgerSource = 128;

bool Finite(Vec3 p) { return std::isfinite(p.x) && std::isfinite(p.y) && std::isfinite(p.z); }
bool GroundValid(Vec3 p, Vec3 origin, float max_horizontal_squared = 400.f) {
    const float x = p.x - origin.x, z = p.z - origin.z;
    return Finite(p) && p.y > -500 && p.y < 2000 && x * x + z * z < max_horizontal_squared;
}
Vec3 Landing(Vec3 target, Vec3 sampled, bool known_height, bool immediate) {
    if (known_height) {
        target.y = (std::fabs(sampled.y - target.y) > 3.f || sampled.y < target.y - .5f) ? target.y + .55f
                                                                                       : sampled.y + .35f;
        return target;
    }
    sampled.y += immediate ? .45f : .55f;
    return sampled;
}
}  // namespace

// ---------------------------------------------------------------------------------------------
// Mover (Kibo movement.cpp)

void Mover::Bind(const Managed& m) {
    if (bound_) return;
    auto* entity = m.RequireClass(BW, "Entity");
    entity_data_ = m.RequireField(entity, "data", "Lens.Gameplay.Modules.BigWorld.BaseData");
    auto* manager = m.RequireClass(BW, "EntityManager");
    manager_instance_ = m.RequireStaticReference(manager, "p_instance");
    handle_entity_ = m.RequireField(m.RequireClass(BW, "EntityHandle"), "<entity>k__BackingField",
                                    "Lens.Gameplay.Modules.BigWorld.Entity");
    alive_class_ = m.RequireClass(BW, "AliveEntity");
    auto* movement = m.RequireClass(MW, "CharacterMovement");
    auto* data = m.RequireClass(BW, "BaseData");
    auto* world = m.RequireClass(AZ, "AzurWorld");
    world_created_ = m.RequireField(world, "<WorldCreated>k__BackingField", kBool);
    world_exiting_ = m.RequireField(world, "<IsExiting>k__BackingField", kBool);
    world_instance_ = m.RequireField(world, "m_Instance", "Lens.Gameplay.Modules.Azur.AzurWorld");
    world_player_ = m.RequireField(world, "<playerMgr>k__BackingField", "Azur.Gameplay.PlayerModule.PlayerManager");
    auto* nav = m.RequireClass(BW, "NavMeshManager");
    controlling_ = m.RequireMethod(manager, "get_ControllingEntity", {}, "Lens.Gameplay.Modules.BigWorld.EntityHandle", true);
    entity_movement_ = m.RequireMethod(alive_class_, "get_characterMovement", {},
                                       "Lens.Gameplay.Modules.BigWorld.CharacterMovement.CharacterMovement");
    position_ = m.RequireMethod(movement, "get_position", {}, kVector3);
    set_position_ = m.RequireMethod(movement, "SetPosition", {kVector3, kBool}, "System.Void");
    set_velocity_ = m.RequireMethod(movement, "set_velocity", {kVector3}, "System.Void");
    clear_forces_ = m.RequireMethod(movement, "ClearAccumulatedForces", {}, "System.Void");
    get_interpolation_ = m.RequireMethod(movement, "get_interpolation", {}, "UnityEngine.RigidbodyInterpolation");
    set_interpolation_ = m.RequireMethod(movement, "set_interpolation", {"UnityEngine.RigidbodyInterpolation"}, "System.Void");
    data_position_ = m.RequireMethod(data, "SetPosition", {kVector3}, "System.Void");
    position_manager_ = m.RequireMethod(world, "get_positionMgr", {}, "Azur.Gameplay.PlayerModule.PositionManager", true);
    ledger_set_ = m.RequireMethod(m.RequireClass(PM, "PositionManager"), "Set",
                                  {"Azur.Gameplay.PlayerModule.EPosLedgerSource", kVector3}, "System.Void");
    sample_ = m.RequireMethod(nav, "SamplePosition", {kVector3, "UnityEngine.Vector3&", kFloat, kInt}, kBool, true);
    vertical_ = m.RequireMethod(nav, "VerticalSamplePosition", {kVector3, "UnityEngine.Vector3&", kInt, kInt, kFloat},
                                kBool, true);
    proxy_center_ = m.RequireMethod(world, "get_proxyCenter", {}, "Azur.Gameplay.World.Proxy.ProxyManager", true);
    world_id_ = m.RequireMethod(m.RequireClass("Azur.Gameplay.World.Proxy", "ProxyManager"), "get_curWorldId", {}, kInt);
    bound_ = true;
}

bool Mover::WorldReady(const Managed& m) const {
    if (!bound_) return false;
    const auto& api = m.Api();
    bool created{}, exiting{};
    Object *instance{}, *player{};
    api.il2cpp_field_static_get_value(world_created_, &created);
    api.il2cpp_field_static_get_value(world_exiting_, &exiting);
    api.il2cpp_field_static_get_value(world_instance_, &instance);
    api.il2cpp_field_static_get_value(world_player_, &player);
    return created && !exiting && instance != nullptr && player != nullptr;
}

Player Mover::Controlled(const Managed& m) const {
    Require(bound_, "Teleport metadata is not bound");
    Require(WorldReady(m), "The world is not loaded yet");
    // The getter dereferences the manager singleton; never call it before the world exists.
    Object* manager{};
    m.Api().il2cpp_field_static_get_value(manager_instance_, &manager);
    Require(manager != nullptr, "The world is not loaded yet");
    auto* handle = m.Call(controlling_);
    Require(handle != nullptr && m.TypeOf(handle) == "Lens.Gameplay.Modules.BigWorld.EntityHandle",
            "No controlled player in the loaded world");
    // field_get_value applies the boxed value-type field offset itself.
    auto* entity = m.Read<Object*>(handle, handle_entity_);
    Require(entity != nullptr && m.DerivesFrom(entity, alive_class_), "Controlled entity is unavailable");
    auto* data = m.Read<Object*>(entity, entity_data_);
    auto* movement = m.Call(entity_movement_, entity);
    Require(data != nullptr && movement != nullptr, "Controlled character data or movement is unavailable");
    return {entity, data, movement};
}

Vec3 Mover::Position(const Managed& m, const Player& player) const {
    const auto p = m.Call<Vec3>(position_, kVector3, player.movement);
    Require(Finite(p), "Current position is not finite");
    return p;
}

void Mover::Place(const Managed& m, const Player& player, Vec3 target) const {
    Require(Finite(target), "Coordinates must be finite");
    auto interpolation = m.Call<std::int32_t>(get_interpolation_, "UnityEngine.RigidbodyInterpolation", player.movement);
    std::int32_t none{};
    Vec3 zero{};
    bool update_ground = false;
    m.Call(set_interpolation_, player.movement, {&none});
    try {
        m.Call(set_velocity_, player.movement, {&zero});
        m.Call(clear_forces_, player.movement);
        m.Call(set_position_, player.movement, {&target, &update_ground});
        auto* manager = m.Call(position_manager_);
        Require(manager != nullptr, "Position manager is unavailable");
        std::int32_t source = kLedgerSource;
        m.Call(ledger_set_, manager, {&source, &target});
        m.Call(data_position_, player.data, {&target});
    } catch (...) {
        m.Call(set_interpolation_, player.movement, {&interpolation});
        throw;
    }
    m.Call(set_interpolation_, player.movement, {&interpolation});
}

Vec3 Mover::SnapDestination(const Managed& m, const Player& player, Vec3 configured) const {
    Require(std::isfinite(configured.x) && std::isfinite(configured.z), "Coordinates must be finite");
    // Kibo 0x180011ab0: configured X/Z at the current Y, SamplePosition radius 500, then
    // VerticalSamplePosition from current Y+300 (20 steps of 0.5).
    const float y = Position(m, player).y;
    Vec3 origin{configured.x, y, configured.z}, sampled = origin;
    float radius = 500.f;
    std::int32_t areas = -1;
    try {
        if (m.Call<bool>(sample_, kBool, nullptr, {&origin, &sampled, &radius, &areas}) && std::isfinite(sampled.y))
            return sampled;
    } catch (const ManagedError&) {}
    origin.y += 300.f;
    sampled = origin;
    std::int32_t depth = 20;
    float step = .5f;
    try {
        if (m.Call<bool>(vertical_, kBool, nullptr, {&origin, &sampled, &areas, &depth, &step}) &&
            std::isfinite(sampled.y))
            return sampled;
    } catch (const ManagedError&) {}
    return {configured.x, y, configured.z};
}

std::int32_t Mover::CurrentWorld(const Managed& m) const {
    auto* proxy = m.Call(proxy_center_);
    Require(proxy != nullptr, "World proxy is unavailable");
    return m.Call<std::int32_t>(world_id_, kInt, proxy);
}

// ---------------------------------------------------------------------------------------------
// GroundTeleporter (Kibo world_map.cpp GroundTeleport / Tick)

void GroundTeleporter::Bind(const Managed& m, std::int32_t collision_mask) {
    if (bound_) return;
    auto* world = m.RequireClass(AZ, "AzurWorld");
    auto* manager = m.RequireClass(PM, "PositionManager");
    auto* component = m.RequireClass(PM, "MyPlayerPositionComponent");
    auto* nav = m.RequireClass(BW, "NavMeshManager");
    auto* scene = m.RequireClass("Lens.Gameplay.Managers.WorldScene", "WorldSceneManager");
    position_manager_ = m.RequireMethod(world, "get_positionMgr", {}, "Azur.Gameplay.PlayerModule.PositionManager", true);
    controller_ = m.RequireField(manager, "m_Controller", "Azur.Gameplay.PlayerModule.PositionController");
    manager_check_ = m.RequireMethod(manager, "CheckPlayerPos", {kBool}, "System.Void");
    my_component_ = m.RequireMethod(m.RequireClass(PM, "PositionController"), "get_MyPlayer", {},
                                    "Azur.Gameplay.PlayerModule.MyPlayerPositionComponent");
    check_ = m.RequireField(component, "m_check", kBool);
    component_check_ = m.RequireMethod(component, "CheckPlayerPos", {kBool}, "System.Void");
    vertical_nav_ = m.RequireMethod(nav, "VerticalSamplePositionNavmesh", {kVector3, kFloat, "UnityEngine.Vector3&"}, kBool, true);
    vertical_ = m.RequireMethod(nav, "VerticalSamplePosition", {kVector3, "UnityEngine.Vector3&", kInt, kInt, kFloat}, kBool, true);
    sample_ = m.RequireMethod(nav, "SamplePosition", {kVector3, "UnityEngine.Vector3&", kFloat, kInt}, kBool, true);
    align_ = m.RequireMethod(nav, "AlignCollisionPosition", {kVector3, kInt}, kVector3, true);
    nearest_nav_ = m.RequireMethod(scene, "FindNearestNavGroundPoint", {kVector3, "UnityEngine.Vector3&", kFloat, kFloat}, kBool, true);
    height_ = m.RequireMethod(scene, "GetPositionHeightIgnoreWaterDepth", {kVector3}, kFloat, true);
    collision_mask_ = collision_mask;
    bound_ = true;
}

Object* GroundTeleporter::CurrentComponent(const Managed& m) const {
    auto* manager = m.Call(position_manager_);
    Require(manager != nullptr, "Position manager is unavailable");
    auto* controller = m.Read<Object*>(manager, controller_);
    Require(controller != nullptr, "Position controller is unavailable");
    auto* component = m.Call(my_component_, controller);
    Require(component != nullptr, "Player position component is unavailable");
    return component;
}

void GroundTeleporter::AcquireChecks(const Managed& m, const Mover& mover, PositionHold& hold) {
    if (transfer_.checks_owned) return;
    auto* manager = m.Call(position_manager_);
    Require(manager != nullptr, "Position manager is unavailable");
    auto* component = CurrentComponent(m);
    const auto& api = m.Api();
    transfer_.component_root = api.il2cpp_gchandle_new(component, false);
    Require(transfer_.component_root != nullptr, "Cannot retain the player position component");
    transfer_.component = component;
    transfer_.original_check = m.Read<bool>(component, check_);
    transfer_.checks_owned = true;
    try {
        hold.Acquire();
        bool off = false;
        m.Call(manager_check_, manager, {&off});
        transfer_.world = mover.CurrentWorld(m);
    } catch (...) {
        RestoreChecks(m, hold);
        throw;
    }
}

void GroundTeleporter::RestoreChecks(const Managed& m, PositionHold& hold) {
    transfer_.active = false;
    if (exploration_hold_) return;  // The independently owned exploration scope remains active.
    hold.Release();
    if (!transfer_.checks_owned) return;
    transfer_.checks_owned = false;
    const auto& api = m.Api();
    // Restore the exact component captured before the transfer, even after a world switch.
    auto* component = transfer_.component_root ? api.il2cpp_gchandle_get_target(transfer_.component_root) : nullptr;
    if (transfer_.component_root) api.il2cpp_gchandle_free(transfer_.component_root);
    transfer_.component_root = nullptr;
    transfer_.component = nullptr;
    if (component) {
        bool original = transfer_.original_check;
        m.Call(component_check_, component, {&original});
    }
}

bool GroundTeleporter::HeightHint(const Managed& m, float x, float z, float& output) const {
    Vec3 origin{x, 0, z};
    const auto value = m.Call<float>(height_, kFloat, nullptr, {&origin});
    if (!std::isfinite(value) || value <= -500 || value >= 2000) return false;
    output = value;
    return true;
}

bool GroundTeleporter::Collision(const Managed& m, Vec3 from, float bottom, Vec3& out) const {
    if (from.y - bottom <= 0.1f) return false;
    if (from.y - bottom <= 14.f) {
        for (float y = from.y; y > bottom; y -= 1.2f) {
            Vec3 probe{from.x, y, from.z};
            std::int32_t mask = collision_mask_;
            const auto result = m.Call<Vec3>(align_, kVector3, nullptr, {&probe, &mask});
            if (GroundValid(result, from, 16.f) && result.y < y - 0.005f && result.y >= bottom) {
                out = result;
                return true;
            }
        }
    }
    std::int32_t area = -1;
    std::int32_t depth = std::clamp(static_cast<std::int32_t>(std::ceil(from.y - bottom)), 2, 120);
    float step = .5f;
    Vec3 result = from;
    if (m.Call<bool>(vertical_, kBool, nullptr, {&from, &result, &area, &depth, &step}) &&
        GroundValid(result, from, 16.f) && result.y >= bottom && result.y < from.y - .005f) {
        out = result;
        return true;
    }
    return false;
}

bool GroundTeleporter::Surface(const Managed& m, Vec3 target, float search, bool hint_known, float hint,
                               Vec3& out) const {
    Vec3 origin{target.x, 0, target.z}, result = target;
    if (m.Call<bool>(vertical_nav_, kBool, nullptr, {&origin, &search, &result}) && GroundValid(result, target)) {
        out = result;
        return true;
    }
    origin = {target.x, hint_known ? hint : target.y, target.z};
    result = origin;
    float radius = 18.f, precision = 1.5f;
    if (m.Call<bool>(nearest_nav_, kBool, nullptr, {&origin, &result, &radius, &precision}) &&
        GroundValid(result, target)) {
        out = result;
        return true;
    }
    std::int32_t all_areas = -1;
    result = origin;
    if (m.Call<bool>(sample_, kBool, nullptr, {&origin, &result, &search, &all_areas}) && GroundValid(result, target)) {
        out = result;
        return true;
    }
    return false;
}

bool GroundTeleporter::Sample(const Managed& m, Vec3 target, bool known_height, float search,
                              bool require_collision, Vec3& out) const {
    if (known_height) {
        if (Collision(m, target, target.y - 3.f, out)) return true;
        if (!require_collision) {
            out = target;
            return true;
        }
        return false;
    }
    float hint{};
    const bool hinted = HeightHint(m, target.x, target.z, hint);
    Vec3 surface = target;
    if (Surface(m, target, search, hinted, hint, surface)) {
        if (Collision(m, surface, surface.y - 2.4f, out)) return true;
        if (!require_collision) {
            out = surface;
            return true;
        }
    } else if (hinted) {
        surface = {target.x, hint, target.z};
        if (Collision(m, surface, hint - 3.6f, out)) return true;
        if (!require_collision) {
            out = surface;
            return true;
        }
    } else if (Collision(m, target, target.y - 60.f, out)) {
        return true;
    }
    return false;
}

void GroundTeleporter::Start(const Managed& m, const Mover& mover, PositionHold& hold, Vec3 target, bool has_height,
                             float search_height) {
    Require(bound_, "Ground teleport metadata is not bound");
    Require(!transfer_.active, "A ground teleport is already pending");
    if (transfer_.checks_owned) RestoreChecks(m, hold);
    landed_ = false;
    Require(std::isfinite(target.x) && std::isfinite(target.z) && std::fabs(target.x) <= 50000 &&
                std::fabs(target.z) <= 50000,
            "Teleport coordinates are invalid");
    const auto player = mover.Controlled(m);
    if (!std::isfinite(target.y) || std::fabs(target.y) > 5000) has_height = false;
    if (!has_height) target.y = mover.Position(m, player).y;
    const float search = std::isfinite(search_height) && search_height > 1 && search_height < 2000 ? search_height : 200.f;
    Vec3 sampled = target;
    if (Sample(m, target, has_height, search, true, sampled)) {
        mover.Place(m, player, Landing(target, sampled, has_height, true));
        landed_ = true;
        return;
    }
    AcquireChecks(m, mover, hold);
    try {
        float hold_y{};
        if (has_height) {
            hold_y = target.y + 1.2f;
        } else {
            float hint{};
            const bool known = HeightHint(m, target.x, target.z, hint);
            if (Surface(m, target, search, known, hint, sampled)) hold_y = sampled.y + 3.f;
            else hold_y = known ? hint + 25.f : std::clamp(target.y + 40.f, 80.f, 180.f);
        }
        transfer_.target = target;
        transfer_.hold = {target.x, hold_y, target.z};
        transfer_.has_height = has_height;
        transfer_.search_height = search;
        transfer_.started = GetTickCount64();
        transfer_.frame = 0;
        transfer_.active = true;
        mover.Place(m, player, transfer_.hold);
    } catch (...) {
        RestoreChecks(m, hold);
        throw;
    }
}

void GroundTeleporter::Tick(const Managed& m, const Mover& mover, PositionHold& hold) {
    if (!transfer_.active && !exploration_hold_) return;
    try {
        if (!mover.WorldReady(m) || CurrentComponent(m) != transfer_.component ||
            mover.CurrentWorld(m) != transfer_.world) {
            exploration_hold_ = false;
            RestoreChecks(m, hold);
            return;
        }
        if (!transfer_.active) return;
        const auto player = mover.Controlled(m);
        Vec3 sampled = transfer_.target;
        if (GetTickCount64() - transfer_.started > 3500) {
            Vec3 probe = transfer_.target;
            if (!transfer_.has_height) probe.y = transfer_.hold.y;  // Kibo 0x70A30 probes from the hold height.
            if (Sample(m, probe, transfer_.has_height, transfer_.search_height, false, sampled)) {
                if (transfer_.has_height) sampled = transfer_.target;
                sampled.y += .55f;
                mover.Place(m, player, sampled);
                landed_ = true;
            }
            RestoreChecks(m, hold);
            return;
        }
        ++transfer_.frame;
        if (transfer_.frame % 3 == 0 &&
            Sample(m, transfer_.target, transfer_.has_height, transfer_.search_height, true, sampled)) {
            mover.Place(m, player, Landing(transfer_.target, sampled, transfer_.has_height, false));
            landed_ = true;
            RestoreChecks(m, hold);
            return;
        }
        mover.Place(m, player, transfer_.hold);
    } catch (...) {
        exploration_hold_ = false;
        try { RestoreChecks(m, hold); } catch (...) {}
        throw;
    }
}

void GroundTeleporter::Cancel(const Managed& m, PositionHold& hold) {
    if (!transfer_.active && !transfer_.checks_owned) return;
    RestoreChecks(m, hold);
}

void GroundTeleporter::SetNoRepatriation(const Managed& m, const Mover& mover, PositionHold& hold, bool enabled) {
    Require(bound_, "Ground teleport metadata is not bound");
    if (enabled) {
        AcquireChecks(m, mover, hold);
        exploration_hold_ = true;
        return;
    }
    exploration_hold_ = false;
    if (!transfer_.active) RestoreChecks(m, hold);
}

void GroundTeleporter::Reset(PositionHold& hold) noexcept {
    hold.Release();
    transfer_ = {};
    bound_ = false;
    exploration_hold_ = false;
}

// ---------------------------------------------------------------------------------------------
// MapCursor (Kibo world_map.cpp MapAction)

void MapCursor::Bind(const Managed& m) {
    if (bound_) return;
    auto* ui = m.RequireClass("Azur.Gameplay.UI", "UIManager");
    shown_ = m.RequireMethod(ui, "IsPageShowed", {"System.String"}, kBool, true);
    page_ = m.RequireMethod(ui, "GetPage", {"System.String"}, "Azur.Gameplay.UI.Page", true);
    close_ = m.RequireMethod(ui, "Close", {"System.String", "Azur.Gameplay.UI.UIOptions", "System.Action", kBool},
                             "System.Void", true);
    page_class_ = m.RequireClass("Lens.Gameplay.UI", "PageBigMap");
    map_rect_ = m.RequireField(page_class_, "m_imgMap", "UnityEngine.RectTransform");
    map_data_ = m.RequireField(page_class_, "mapData", "Lens.Gameplay.UI.Map.MapBuilderData");
    auto* data = m.RequireClass("Lens.Gameplay.UI.Map", "MapBuilderData");
    scene_ = m.RequireField(data, "sceneId", kInt);
    matrix_ = m.RequireField(data, "l2WMatrix", "UnityEngine.Matrix4x4");
    area_id_ = m.RequireMethod(data, "get_areaId", {}, kInt);
    local_to_world_ = m.FindMethod(data, "LocalToWorld", {kVector3}, kVector3);
    camera_ = m.RequireMethod(m.RequireClass("Lens.Framework.Managers", "CameraManager"), "get_uiCamera", {},
                              "UnityEngine.Camera", true);
    auto* screen = m.RequireClass("UnityEngine", "Screen");
    screen_width_ = m.RequireMethod(screen, "get_width", {}, kInt, true);
    screen_height_ = m.RequireMethod(screen, "get_height", {}, kInt, true);
    screen_local_ = m.RequireMethod(m.RequireClass("UnityEngine", "RectTransformUtility"),
                                    "ScreenPointToLocalPointInRectangle",
                                    {"UnityEngine.RectTransform", "UnityEngine.Vector2", "UnityEngine.Camera",
                                     "UnityEngine.Vector2&"},
                                    kBool, true);
    area_data_ = m.RequireMethod(m.RequireClass("Azur.Gameplay.Table", "TDWorldAreaTable"), "GetData", {kInt, kBool},
                                 "Azur.Gameplay.Table.TDWorldArea", true);
    area_height_ = m.RequireMethod(m.RequireClass("Azur.Gameplay.Table", "TDWorldArea"), "get_height", {}, kFloat);
    bound_ = true;
}

void MapCursor::Resolve(const Managed& m, const Mover& mover, bool close_map, Vec3& destination, float& search) const {
    Require(bound_, "Map teleport metadata is not bound");
    auto* name = m.NewString("pageBigMap");  // Game page identifier, not UI copy.
    Require(m.Call<bool>(shown_, kBool, nullptr, {name}), "Open the world map first");
    auto* page = m.Call(page_, nullptr, {name});
    Require(page != nullptr && m.Api().il2cpp_object_get_class(page) == page_class_, "Map page class does not match");
    auto* data = m.Read<Object*>(page, map_data_);
    auto* rect = m.Read<Object*>(page, map_rect_);
    Require(data != nullptr && rect != nullptr, "Map page data is unavailable");
    const auto scene = m.Read<std::int32_t>(data, scene_);
    const auto current = mover.CurrentWorld(m);
    Require(scene > 0 && current > 0 && scene == current, "The open map belongs to a different world");

    Object* camera{};
    try { camera = m.Call(camera_); } catch (const ManagedError&) { /* Overlay maps accept a null camera. */ }

    // The cursor is converted against the Unity player window. Cabbird's standalone overlay is a
    // second top-level window in this process, so "any window of ours" is not enough.
    HWND window = GetForegroundWindow();
    if (window) window = GetAncestor(window, GA_ROOT);
    DWORD pid{};
    wchar_t window_class[32]{};
    GetWindowThreadProcessId(window, &pid);
    Require(window != nullptr && pid == GetCurrentProcessId() && GetClassNameW(window, window_class, 32) > 0 &&
                std::wstring_view(window_class) == L"UnityWndClass",
            "The game window must be in the foreground");
    POINT point{};
    RECT client{};
    Require(GetCursorPos(&point) && ScreenToClient(window, &point) && GetClientRect(window, &client),
            "Cannot read the cursor position");
    const auto width = client.right - client.left, height = client.bottom - client.top;
    Require(width > 0 && height > 0 && point.x >= 0 && point.y >= 0 && point.x <= width && point.y <= height,
            "The cursor is outside the game window");
    const auto screen_width = m.Call<std::int32_t>(screen_width_, kInt);
    const auto screen_height = m.Call<std::int32_t>(screen_height_, kInt);
    Require(screen_width > 0 && screen_height > 0, "Unity screen size is unavailable");
    Vec2 cursor{static_cast<float>(point.x) * screen_width / width,
                static_cast<float>(height - point.y) * screen_height / height};
    Vec2 local{};
    Require(m.Call<bool>(screen_local_, kBool, nullptr, {rect, &cursor, camera, &local}),
            "Cannot project the cursor onto the map");

    bool projected = false;
    if (local_to_world_) {
        Vec3 input{local.x, local.y, 0};
        try {
            destination = m.Call<Vec3>(local_to_world_, kVector3, data, {&input});
            projected = Finite(destination);
        } catch (const ManagedError&) { /* Kibo falls back to the map matrix. */ }
    }
    if (!projected) {
        const auto matrix = m.Read<Matrix4>(data, matrix_);
        const auto* c = matrix.columns;
        destination = {c[0] * local.x + c[8] * local.y + c[12], c[1] * local.x + c[9] * local.y + c[13],
                       c[2] * local.x + c[10] * local.y + c[14]};
    }
    Require(Finite(destination) && std::fabs(destination.x) <= 50000 && std::fabs(destination.z) <= 50000,
            "Map destination is invalid");

    search = 200.f;
    auto area = m.Call<std::int32_t>(area_id_, kInt, data);
    if (area > 0) {
        try {
            bool print_error = false;
            if (auto* row = m.Call(area_data_, nullptr, {&area, &print_error})) {
                const float value = m.Call<float>(area_height_, kFloat, row);
                if (std::isfinite(value) && value > 1 && value < 2000) search = value;
            }
        } catch (const ManagedError&) { /* Kibo uses 200 when the area table fails. */ }
    }
    if (close_map) {
        bool ignore_animation = true;
        try { m.Call(close_, nullptr, {name, nullptr, nullptr, &ignore_animation}); }
        catch (const ManagedError&) { /* Closing the page is best-effort, as in Kibo. */ }
    }
}

}  // namespace azur
