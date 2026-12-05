#pragma once

#include "NativeWorldClusterPolicy.h"
#include "NativeLightHierarchyPolicy.h"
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

    // Append a stackless preorder hierarchy and a disjoint frontier of
    // subtrees, one traversal per lane. Header words previously reserved
    // remain offsets in uint32 words, not bytes.
    inline bool AppendHierarchy(std::vector<uint32_t>& table, const LightHierarchy::Publication& publication)
    {
        if (table.size()<kMaskHeaderWords || table.size()>UINT32_MAX) return false;
        struct Frontier { const LightHierarchy::Subtree* tree; uint32_t node; };
        std::vector<Frontier> frontier;
        for (const auto& tree : {publication.prepared,publication.dynamic})
            if (tree && !tree->nodes.empty()) frontier.push_back({tree.get(),0u});
        if (frontier.empty()) return false;
        // Split the largest remaining subtree until every lane has work or
        // all subtrees are leaves. Preorder makes each range contiguous.
        while (frontier.size()<64) {
            size_t best=frontier.size(); uint32_t largest=0;
            for (size_t i=0;i<frontier.size();++i) {
                const auto& f=frontier[i]; const auto& node=f.tree->nodes[f.node];
                if (!node.Leaf() && node.right-node.left>largest) {
                    largest=node.right-node.left; best=i;
                }
            }
            if (best==frontier.size()) break;
            const auto f=frontier[best]; const auto& node=f.tree->nodes[f.node];
            frontier[best]={f.tree,node.left};
            frontier.insert(frontier.begin()+best+1,{f.tree,node.right});
        }
        std::vector<uint32_t> packed;
        std::vector<std::array<uint32_t,2>> ranges;
        const auto append=[&](auto&& self,const LightHierarchy::Subtree& tree,uint32_t index)->void {
            const auto& node=tree.nodes[index];
            const size_t start=packed.size();
            for(float v:node.lower) packed.push_back(std::bit_cast<uint32_t>(v));
            packed.push_back(std::bit_cast<uint32_t>(node.radius));
            for(float v:node.upper) packed.push_back(std::bit_cast<uint32_t>(v));
            packed.push_back(0);
            if(node.Leaf()) packed[start+7]=0x80000000u|node.inventoryIndex;
            else {
                self(self,tree,node.left); self(self,tree,node.right);
                packed[start+7]=uint32_t(packed.size()/8u);
            }
        };
        for(const auto& f:frontier) {
            const uint32_t first=uint32_t(packed.size()/8u);
            append(append,*f.tree,f.node);
            ranges.push_back({first,uint32_t(packed.size()/8u)});
        }
        if(table.size()+ranges.size()*2ull+packed.size()>UINT32_MAX/4u)return false;
        table[3]=uint32_t(table.size());
        table[7]=uint32_t(ranges.size());
        for(const auto& range:ranges)table.insert(table.end(),range.begin(),range.end());
        table[11]=uint32_t(table.size());
        table[15]=uint32_t(packed.size()/8u);
        table.insert(table.end(),packed.begin(),packed.end());
        return true;
    }
}
