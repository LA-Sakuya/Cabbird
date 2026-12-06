#pragma once
// Player teleport ported from Kibo (movement.cpp coordinate teleport, world_map.cpp ground and
// map-cursor teleport). Kibo's PlayerToOutStuck hook has no JP evidence, so the "do not drag
// the player back while terrain streams in" part is supplied by a PositionHold (Cabbird's
// player-motion HOLD_POSITION) together with the game's own CheckPlayerPos(false).
// All members run on the Game domain inside with_runtime and throw azur::ManagedError.
#include "azur/managed.hpp"

#include <cstdint>

namespace azur {

struct Player {
    Object* entity{};
    Object* data{};
    Object* movement{};
};

class PositionHold {
public:
    virtual ~PositionHold() = default;
    virtual void Acquire() = 0;           // throws when the hold cannot be taken
    virtual void Release() noexcept = 0;  // idempotent
};

class Mover final {
public:
    void Bind(const Managed& m);
    bool Bound() const noexcept { return bound_; }
    void Reset() noexcept { *this = {}; }

    // Kibo Il2cpp::GameplayReady: the world is created, not exiting, and has its player manager.
    bool WorldReady(const Managed& m) const;
    Player Controlled(const Managed& m) const;
    Vec3 Position(const Managed& m, const Player& player) const;
    // Kibo Position(): exact placement with interpolation off and forces cleared.
    void Place(const Managed& m, const Player& player, Vec3 target) const;
    // Kibo ManualDestination(snap=true): NavMesh sample at the current height, then a vertical scan.
    Vec3 SnapDestination(const Managed& m, const Player& player, Vec3 configured) const;
    std::int32_t CurrentWorld(const Managed& m) const;

private:
    bool bound_{};
    Class* alive_class_{};
    // EntityHandle is a value type: its methods are never invoked. The entity is read from the
    // boxed handle's backing field, as Cabbird's live-verified player binding does.
    Field *manager_instance_{}, *handle_entity_{}, *entity_data_{};
    Field *world_created_{}, *world_exiting_{}, *world_instance_{}, *world_player_{};
    const Method *controlling_{}, *entity_movement_{};
    const Method *position_{}, *set_position_{}, *set_velocity_{}, *clear_forces_{};
    const Method *get_interpolation_{}, *set_interpolation_{}, *data_position_{};
    const Method *position_manager_{}, *ledger_set_{}, *sample_{}, *vertical_{};
    const Method *proxy_center_{}, *world_id_{};
};

class GroundTeleporter final {
public:
    // collision_mask comes from the plugin compatibility profile (Kibo map.collisionMask).
    void Bind(const Managed& m, std::int32_t collision_mask);
    bool Bound() const noexcept { return bound_; }
    bool Active() const noexcept { return transfer_.active; }
    // True when the last finished transfer placed the player on the sampled ground.
    bool Landed() const noexcept { return landed_; }

    // Kibo GroundTeleport(). Lands immediately when the target ground is already loaded,
    // otherwise holds above the target and finishes from Tick().
    void Start(const Managed& m, const Mover& mover, PositionHold& hold, Vec3 target, bool has_height,
               float search_height);
    void Tick(const Managed& m, const Mover& mover, PositionHold& hold);
    // Restores the position checks; safe to call when nothing is pending.
    void Cancel(const Managed& m, PositionHold& hold);
    // Kibo SetNoRepatriation: keeps the position checks off and the hold taken for a long-running
    // owner (auto exploration) until released, a world switch, or a controlled-character change.
    void SetNoRepatriation(const Managed& m, const Mover& mover, PositionHold& hold, bool enabled);
    bool Holding() const noexcept { return exploration_hold_; }
    // Tick() must run every frame while Active() || Holding().
    void Reset(PositionHold& hold) noexcept;

private:
    struct Transfer {
        bool active{}, has_height{}, checks_owned{}, original_check{};
        Vec3 target{}, hold{};
        float search_height{200};
        std::uint64_t started{};
        unsigned frame{};
        std::int32_t world{};
        Object* component{};
        CabbirdIl2CppGCHandleV1 component_root{};
    };

    Object* CurrentComponent(const Managed& m) const;
    void AcquireChecks(const Managed& m, const Mover& mover, PositionHold& hold);
    void RestoreChecks(const Managed& m, PositionHold& hold);
    bool HeightHint(const Managed& m, float x, float z, float& output) const;
    bool Collision(const Managed& m, Vec3 from, float bottom, Vec3& out) const;
    bool Surface(const Managed& m, Vec3 target, float search, bool hint_known, float hint, Vec3& out) const;
    bool Sample(const Managed& m, Vec3 target, bool known_height, float search, bool require_collision,
                Vec3& out) const;

    bool bound_{}, landed_{}, exploration_hold_{};
    std::int32_t collision_mask_{};
    Field *controller_{}, *check_{};
    const Method *position_manager_{}, *my_component_{}, *manager_check_{}, *component_check_{};
    const Method *vertical_nav_{}, *vertical_{}, *sample_{}, *align_{}, *nearest_nav_{}, *height_{};
    Transfer transfer_;
};

// Kibo MapAction(): converts the mouse position over the open big map into a world point.
class MapCursor final {
public:
    void Bind(const Managed& m);
    bool Bound() const noexcept { return bound_; }
    // Returns the destination and the area search height; closes the map when asked.
    void Resolve(const Managed& m, const Mover& mover, bool close_map, Vec3& destination, float& search) const;

private:
    bool bound_{};
    Class* page_class_{};
    Field *map_rect_{}, *map_data_{}, *scene_{}, *matrix_{};
    const Method *shown_{}, *page_{}, *close_{}, *camera_{}, *screen_width_{}, *screen_height_{}, *screen_local_{};
    const Method *area_id_{}, *area_data_{}, *area_height_{}, *local_to_world_{};
};

}  // namespace azur
