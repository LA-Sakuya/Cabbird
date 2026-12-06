#include "azur/kibo_points.hpp"

#include "azur/embedded_data.hpp"

#include <algorithm>
#include <charconv>
#include <cmath>
#include <limits>
#include <map>
#include <string_view>
#include <system_error>

namespace azur {
namespace {

std::vector<std::string_view> Fields(std::string_view line) {
    std::vector<std::string_view> fields;
    while (true) {
        const auto tab = line.find('\t');
        fields.push_back(line.substr(0, tab));
        if (tab == std::string_view::npos) break;
        line.remove_prefix(tab + 1);
    }
    return fields;
}

template <class T>
bool Number(std::string_view text, T& value) {
    const auto parsed = std::from_chars(text.data(), text.data() + text.size(), value);
    return parsed.ec == std::errc{} && parsed.ptr == text.data() + text.size();
}

std::uint32_t Kind(std::string_view code) {
    if (code == "w") return kKiboWild;
    if (code == "f") return kKiboFixed;
    if (code == "r") return kKiboRandom;
    if (code == "b") return kKiboBoss;
    return 0;
}

}  // namespace

bool KiboCatalog::Load() {
    points_.clear();
    std::string_view table = data_sources::kibo_points;
    while (!table.empty()) {
        const auto end = table.find('\n');
        const auto line = table.substr(0, end);
        table.remove_prefix(end == std::string_view::npos ? table.size() : end + 1);
        const auto f = Fields(line);
        if (f.size() != 10 && f.size() != 11) continue;
        KiboPoint point;
        point.kind = Kind(f[1]);
        if (!point.kind || !Number(f[0], point.scene) || !Number(f[2], point.position.x) ||
            !Number(f[3], point.position.y) || !Number(f[4], point.position.z) || !Number(f[5], point.species) ||
            !Number(f[6], point.family))
            continue;
        auto elements = f[7];
        while (!elements.empty()) {
            const auto comma = elements.find(',');
            int element{};
            if (Number(elements.substr(0, comma), element) && element >= 0 && element < 32)
                point.elements |= 1u << element;
            elements.remove_prefix(comma == std::string_view::npos ? elements.size() : comma + 1);
        }
        point.name_zh = f[8];
        point.name_ja = f[9];
        if (f.size() == 11 && !Number(f[10], point.line)) point.line = 0;
        points_.push_back(std::move(point));
    }
    return !points_.empty();
}

std::vector<KiboFamily> KiboCatalog::Families(std::int32_t scene, std::uint32_t kinds, bool by_line) const {
    // family -> (row, naming key): the lowest species id, or for a line the lowest codex then species.
    std::map<std::int32_t, std::pair<KiboFamily, std::int64_t>> families;
    // line -> codex -> names of the form with the lowest species id
    std::map<std::int32_t, std::map<std::int32_t, std::pair<std::string, std::string>>> line_forms;
    std::map<std::int32_t, std::int32_t> form_species;  // codex -> species naming it
    for (const auto& point : points_) {
        if (point.scene != scene || !(point.kind & kinds)) continue;
        if (by_line && (point.line <= 0 || point.kind == kKiboBoss)) continue;
        const auto key = by_line ? point.line : point.family;
        auto& [row, naming] = families[key];
        row.family = key;
        row.elements |= point.elements;
        ++row.count;
        // Name the family after its base form: lowest species id (pet table order); a line after
        // its first codex number.
        const std::int64_t rank = by_line ? static_cast<std::int64_t>(point.family) * 10000000 + point.species
                                          : point.species;
        if (by_line) {
            auto& named = form_species[point.family];
            if (named == 0 || point.species < named) {
                named = point.species;
                line_forms[key][point.family] = {point.name_zh, point.name_ja};
            }
        }
        if (naming == 0 || rank < naming) {
            naming = rank;
            row.name_zh = point.name_zh;
            row.name_ja = point.name_ja;
        }
    }
    std::vector<KiboFamily> result;
    for (auto& [family, entry] : families) {
        auto row = std::move(entry.first);
        // A line lists its forms on this map in codex order, e.g. "小浮蝶 / 浮蝶 / 幻蝶".
        if (by_line) {
            const auto& forms = line_forms[family];
            std::string zh, ja;
            for (const auto& [codex, names] : forms) {
                zh += (zh.empty() ? "" : " / ") + names.first;
                ja += (ja.empty() ? "" : " / ") + names.second;
            }
            row.name_zh = std::move(zh);
            row.name_ja = std::move(ja);
        }
        result.push_back(std::move(row));
    }
    return result;
}

std::vector<std::size_t> KiboCatalog::Select(std::int32_t scene, std::uint32_t kinds, std::int32_t family,
                                             std::int32_t element, bool by_line) const {
    std::vector<std::size_t> result;
    for (std::size_t i = 0; i < points_.size(); ++i) {
        const auto& point = points_[i];
        if (point.scene != scene || !(point.kind & kinds)) continue;
        if (by_line && (point.line <= 0 || point.kind == kKiboBoss)) continue;
        if (family >= 0 && (by_line ? point.line : point.family) != family) continue;
        if (element >= 0 && !(point.elements & (1u << element))) continue;
        result.push_back(i);
    }
    return result;
}

std::vector<std::size_t> KiboCatalog::Route(std::vector<std::size_t> indices, Vec3 start) const {
    std::vector<std::size_t> route;
    route.reserve(indices.size());
    Vec3 at = start;
    while (!indices.empty()) {
        std::size_t best = 0;
        float nearest = std::numeric_limits<float>::infinity();
        for (std::size_t i = 0; i < indices.size(); ++i) {
            const auto& p = points_[indices[i]].position;
            const float dx = p.x - at.x, dy = p.y - at.y, dz = p.z - at.z;
            const float d = dx * dx + dy * dy + dz * dz;
            if (d < nearest) {
                nearest = d;
                best = i;
            }
        }
        route.push_back(indices[best]);
        at = points_[indices[best]].position;
        indices[best] = indices.back();
        indices.pop_back();
    }
    return route;
}

}  // namespace azur
