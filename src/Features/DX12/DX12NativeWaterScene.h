#pragma once
#include "DX12NativeAcceleration.h"
#include "DX12NativeWaterGeometryPolicy.h"
#include "Features/UnifiedWater/WaterCache.h"
#include "RE/B/BSTriShape.h"
#include <atomic>
#include <unordered_map>
#include <set>

namespace DX12Native
{
    // Dedicated transmissive scene: never exposed via GetPublishedScene(),
    // so old 0xff opaque visibility queries cannot accidentally hit water.
    class NativeWaterScene
    {
    public:
        void Update(const DX12::Grid& grid,ID3D11Device* device,ID3D11DeviceContext* context,uint32_t frame);
        void Reset();
        std::shared_ptr<const TopLevel> Get(uint32_t scope) const;
        json Diagnostics() const;
    private:
        struct Live
        {
            RE::NiPointer<RE::BSTriShape> owner;
            uintptr_t vertices=0,indices=0;
            uint32_t vertexCount=0,indexCount=0,stride=0,formID=0;
            std::array<float,12> transform{};
            std::shared_ptr<const DX12::Shape> shape;
        };
        struct Tile { WaterGeometry::CellRectangle rect; uint32_t formID; float height; std::shared_ptr<const DX12::Shape> shape; };
        using AttachedCells=std::set<std::pair<int32_t,int32_t>>;
        using CachedSource=std::vector<WaterCache::NativeTile>;
        using PreparedTiles=std::vector<Tile>;
        struct PrepareJob
        {
            std::shared_ptr<const CachedSource> source;
            AttachedCells attached;
            std::shared_ptr<const PreparedTiles> result;
            std::atomic<bool> finished{false};
        };
        bool PrepareWorldTiles(const AttachedCells& attached);
        struct Desired { uint32_t scope=0; uint64_t revision=0; bool interior=false; uint32_t cached=0,live=0,rejected=0; bool cacheAvailable=false; };
        AccelerationWorker worker;
        std::unordered_map<const RE::BSTriShape*,Live> live;
        std::shared_ptr<const PreparedTiles> tiles,publishedTiles;
        std::shared_ptr<const CachedSource> cachedSource,preparedSource;
        AttachedCells preparedAttached;
        std::shared_ptr<PrepareJob> prepareJob;
        std::shared_ptr<std::atomic<uint64_t>> tileIDs=std::make_shared<std::atomic<uint64_t>>(0);
        std::shared_ptr<const DX12::Grid> lastGrid;
        std::shared_ptr<const void> cacheOwner;
        uint64_t nextID=0,nextRevision=0;
        uint32_t capturedScope=0,lastCacheFrame=UINT32_MAX;
        bool cacheAvailable=false;
        std::atomic<std::shared_ptr<const Desired>> desired{};
    };
}
