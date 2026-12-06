#pragma once
// Kibo spawn points from AzurPromiliaData (tools/gen_kibo_points.py -> common/data/kibo_points.tsv),
// embedded at build time. Pure data: no game calls, usable from any domain once loaded.
#include "azur/managed.hpp"

#include <cstdint>
#include <string>
#include <vector>

namespace azur {

enum KiboKind : std::uint32_t {
    kKiboWild = 1u << 0,    // roaming wild kibo
    kKiboFixed = 1u << 1,   // enemy form, fixed spawner
    kKiboRandom = 1u << 2,  // enemy form, random spawner
    kKiboBoss = 1u << 3,
};

struct KiboPoint {
    std::int32_t scene{};
    std::uint32_t kind{};       // one KiboKind bit
    Vec3 position{};            // y up
    std::int32_t species{};
    std::int32_t family{};      // codex number without suffix
    std::int32_t line{};        // evolution line (codex of its first form); 0 for leader forms
    std::uint32_t elements{};   // bit n = element_type n (0 none, 1 fire ... 9 dark)
    std::string name_zh, name_ja;
};

struct KiboFamily {
    std::int32_t family{};
    std::string name_zh, name_ja;
    std::uint32_t elements{};
    int count{};
};

class KiboCatalog final {
public:
    // Parses the embedded table; call once from Lifecycle. Returns false when the table is empty.
    bool Load();
    const std::vector<KiboPoint>& Points() const noexcept { return points_; }
    // Families with at least one point on `scene` of the given kinds, ordered by codex number.
    // by_line groups whole evolution lines instead (family = the line's first codex number, named
    // after its first form) and leaves out leader forms and boss points.
    std::vector<KiboFamily> Families(std::int32_t scene, std::uint32_t kinds, bool by_line = false) const;
    // Point indices on `scene` of the given kinds; family/element < 0 means "any". With by_line,
    // family is an evolution line and leader forms and boss points are left out.
    std::vector<std::size_t> Select(std::int32_t scene, std::uint32_t kinds, std::int32_t family,
                                    std::int32_t element, bool by_line = false) const;
    // Nearest-neighbour tour over `indices` starting from `start`.
    std::vector<std::size_t> Route(std::vector<std::size_t> indices, Vec3 start) const;

private:
    std::vector<KiboPoint> points_;
};

}  // namespace azur
