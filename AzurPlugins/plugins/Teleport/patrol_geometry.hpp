// Coverage centres for the teleport patrol. Ported from Cabbird plugins/SpecialKiboMarkers/map_scan_geometry.hpp
// (AGPL-3.0-only, commit a675fd8); namespace renamed.
#pragma once
#include <algorithm>
#include <limits>
#include <vector>

namespace azur_patrol {
struct Position { float x{}, y{}, z{}; };
inline float DistanceSquared(Position a, Position b) noexcept {
    const auto x = a.x - b.x, y = a.y - b.y, z = a.z - b.z;
    return x * x + y * y + z * z;
}
inline std::vector<Position> SelectCoverageCenters(const std::vector<Position>& points, float radius) {
    std::vector<std::vector<std::size_t>> coverage(points.size());
    for (std::size_t i{}; i < points.size(); ++i) {
        coverage[i].push_back(i);
        for (auto j = i + 1; j < points.size(); ++j) {
            if (DistanceSquared(points[i], points[j]) > radius * radius) continue;
            coverage[i].push_back(j);
            coverage[j].push_back(i);
        }
    }
    std::vector<std::size_t> scores;
    scores.reserve(points.size());
    for (const auto& area : coverage) scores.push_back(area.size());
    std::vector<bool> covered(points.size());
    std::vector<Position> centers;
    auto remaining = points.size();
    while (remaining) {
        const auto best = static_cast<std::size_t>(std::max_element(scores.begin(), scores.end()) - scores.begin());
        centers.push_back(points[best]);
        for (const auto point : coverage[best]) {
            if (covered[point]) continue;
            covered[point] = true;
            --remaining;
            for (const auto candidate : coverage[point]) --scores[candidate];
        }
    }
    return centers;
}
inline void OrderCenters(std::vector<Position>& centers, Position origin) {
    for (std::size_t i{}; i < centers.size(); ++i) {
        auto best = i;
        auto distance = (std::numeric_limits<float>::max)();
        for (auto j = i; j < centers.size(); ++j) {
            const auto next = DistanceSquared(origin, centers[j]);
            if (next < distance) { distance = next; best = j; }
        }
        std::swap(centers[i], centers[best]);
        origin = centers[i];
    }
}
} // namespace azur_patrol
