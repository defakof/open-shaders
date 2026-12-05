#pragma once

#include "NativeWorldClusterPolicy.h"
#include <bit>
#include <limits>

namespace DX12Native::WorldClusters
{
    // Header and cell masks share one immutable byte-address SRV. Each bit
    // addresses the original ordered direct-light record (including spots).
    inline constexpr uint32_t kMaskHeaderWords = 16;
    inline constexpr uint32_t kMaskMaxLights = 2048;

    inline std::vector<uint32_t> BuildMaskTable(const Grid& grid, std::span<const Sphere> spheres)
    {
        if (spheres.empty() || spheres.size() > kMaskMaxLights || !GridCovers(grid, spheres))
            return {};
        const uint32_t words = (uint32_t(spheres.size()) + 31u) / 32u;
        std::vector<uint32_t> output(kMaskHeaderWords + size_t(grid.Count()) * words);
        output[0] = 1u;
        output[1] = uint32_t(spheres.size());
        output[2] = words;
        for (uint32_t axis = 0; axis < 3; ++axis) {
            output[4 + axis] = std::bit_cast<uint32_t>(grid.origin[axis]);
            output[8 + axis] = std::bit_cast<uint32_t>(grid.extent[axis]);
            output[12 + axis] = grid.size[axis];
        }
        // Conservative sphere AABBs: a cell can over-admit an emitter but
        // never omit one. Exact sphere tests remain in the native shader.
        for (uint32_t i = 0; i < spheres.size(); ++i) {
            const auto& sphere = spheres[i];
            std::array<uint32_t, 3> lo{}, hi{};
            for (uint32_t axis = 0; axis < 3; ++axis) {
                const double origin = grid.origin[axis], extent = grid.extent[axis];
                const double lower = std::floor((double(sphere.center[axis]) - sphere.radius - origin) / extent) - 1;
                const double upper = std::floor((double(sphere.center[axis]) + sphere.radius - origin) / extent) + 1;
                lo[axis] = uint32_t(std::clamp(lower, 0.0, double(grid.size[axis] - 1)));
                hi[axis] = uint32_t(std::clamp(upper, 0.0, double(grid.size[axis] - 1)));
            }
            const uint32_t word = i / 32u, bit = 1u << (i % 32u);
            for (uint32_t z = lo[2]; z <= hi[2]; ++z)
                for (uint32_t y = lo[1]; y <= hi[1]; ++y)
                    for (uint32_t x = lo[0]; x <= hi[0]; ++x) {
                        const uint32_t cell = x + grid.size[0] * (y + grid.size[1] * z);
                        output[kMaskHeaderWords + size_t(cell) * words + word] |= bit;
                    }
        }
        return output;
    }
}
