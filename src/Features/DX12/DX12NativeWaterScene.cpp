#include "DX12NativeWaterScene.h"
#include "DX12Control.h"
#include "DX12GpuRetirement.h"
#include "Globals.h"
#include "Features/UnifiedWater.h"
#include "SystemMemoryBudget.h"
#include "Utils/TracyZones.h"
#include "RE/T/TESWaterSystem.h"
#include "RE/T/TESWaterObject.h"
#include "RE/T/TESWaterForm.h"
#include "RE/T/TESObjectCELL.h"
#include "RE/T/TESWorldSpace.h"
#include "RE/T/TES.h"
#include <algorithm>
#include <cstring>
#include <unordered_set>

namespace DX12Native
{
    namespace
    {
        constexpr uint64_t kSnapshotBytes=16ull*1024*1024;
        constexpr uint32_t kCacheRefreshFrames=30;
        using WaterGeometry::CellWindow;
        bool InWindow(const CellWindow& window,float x,float y,float radius)
        {
            if(!std::isfinite(x)||!std::isfinite(y)||!std::isfinite(radius)||radius<0) return false;
            return double(x)+radius>=double(window.minX)*4096 && double(x)-radius<double(int64_t(window.maxX)+1)*4096 &&
                double(y)+radius>=double(window.minY)*4096 && double(y)-radius<double(int64_t(window.maxY)+1)*4096;
        }
        uint64_t CellKey(int32_t x,int32_t y) { return (uint64_t(uint32_t(x))<<32)|uint32_t(y); }
    }

    void NativeWaterScene::Reset()
    {
        desired.store(nullptr,std::memory_order_release);
        worker.Stop();
        live.clear();tiles.clear();lastGrid.reset();cacheOwner.reset();cacheWindow.reset();
        capturedScope=0;lastCacheFrame=UINT32_MAX;cacheAvailable=false;
    }

    std::shared_ptr<const TopLevel> NativeWaterScene::Get(uint32_t scope) const
    {
        const auto request=desired.load(std::memory_order_acquire);
        if(!request || request->scope!=scope || !request->revision) return {};
        auto scene=worker.GetScene();
        if(!scene || scene->scope!=scope || scene->geometryRevision!=request->revision || !scene->acceleration ||
            !scene->producerFence || !FenceValueCompleted(true,scene->producerFence->GetCompletedValue(),scene->producerValue)) return {};
        return scene;
    }

    void NativeWaterScene::Update(const DX12::Grid& grid,ID3D11Device* device,ID3D11DeviceContext* context,uint32_t frame)
    {
        ZoneScopedN("DX12::WaterScene::Capture");
        if(!device || !context || !globals::features::dx12Control.WantsMaterialPreparation() ||
            !globals::game::player || !globals::game::tes || !grid.requested.front().scope) return;
        auto* cell=globals::game::player->GetParentCell();
        if(!cell) return;
        const bool interior=cell->IsInteriorCell();
        auto* world=interior?nullptr:globals::game::tes->worldSpace;
        const uint32_t scope=grid.requested.front().scope;
        if((interior?cell->GetFormID():(world?world->GetFormID():0u))!=scope) {Reset();return;}
        if(capturedScope!=scope) {Reset();capturedScope=scope;}
        const auto window=WaterGeometry::Window(grid.requested.front().x,grid.requested.front().y,grid.size);
        if(!interior && !window) return;
        try {
            // Unified Water's nearest LOD instructions contain one tile per
            // cell and preserve authored water height/form. Refresh after cache
            // replacement without making geometry depend on a visible draw.
            if(!interior && (!cacheWindow || *cacheWindow!=*window || frame-lastCacheFrame>=kCacheRefreshFrames)) {
                auto source=globals::features::unifiedWater.GetNativeWaterTiles(world,
                    window->minX,window->minY,window->maxX,window->maxY);
                std::vector<Tile> next;
                next.reserve(source.tiles.size());
                for(const auto& tile:source.tiles) {
                    const auto old=std::ranges::find_if(tiles,[&](const Tile& previous){return previous.tile==tile;});
                    if(old!=tiles.end()) {next.push_back(*old);continue;}
                    const auto transform=WaterGeometry::PlaneTransform(tile.x,tile.y,tile.size,tile.height);
                    if(!transform) continue;
                    auto shape=std::make_shared<DX12::Shape>();
                    shape->identity=++nextID;
                    shape->proceduralWater=true;shape->waterFormID=tile.formID;
                    shape->positions={{0,0,0},{1,0,0},{0,1,0},{1,1,0}};
                    shape->indices={0,1,2,2,1,3};
                    shape->transform=*transform;
                    next.push_back({tile,std::move(shape)});
                }
                tiles=std::move(next);cacheOwner=std::move(source.cache);
                cacheAvailable=source.available;cacheWindow=window;lastCacheFrame=frame;
            }
            // Attached cells are represented by their actual registered
            // meshes (including placeable/interior/nonrectangular water).
            std::unordered_set<uint64_t> attached;
            if(!interior) if(const auto* cells=globals::game::tes->gridCells) {
                for(uint32_t x=0;x<cells->length;++x)
                    for(uint32_t y=0;y<cells->length;++y) {
                        auto* current=cells->GetCell(x,y);
                        if(!current || !current->IsAttached() || !current->IsExteriorCell()) continue;
                        if(const auto* coords=current->GetCoordinates()) attached.insert(CellKey(coords->cellX,coords->cellY));
                    }
            }
            std::unordered_set<const RE::BSTriShape*> seen;
            uint64_t acquired=0;
            uint32_t rejected=0;
            if(auto* water=RE::TESWaterSystem::GetSingleton()) {
                RE::BSSpinLockGuard guard(water->lock);
                const bool compatible=interior ? (!water->lastWaterCell || water->lastWaterCell==cell) :
                    (!water->worldSpace || water->worldSpace==world);
                if(compatible) for(const auto& entry:water->waterObjects) {
                    auto* tri=entry?entry->shape.get():nullptr;
                    if(!tri || !tri->parent || tri->AsDynamicTriShape() ||
                        (!interior && !InWindow(*window,tri->worldBound.center.x,tri->worldBound.center.y,tri->worldBound.radius))) continue;
                    const auto& rt=tri->GetGeometryRuntimeData();
                    const auto* renderer=rt.rendererData;
                    const auto count=tri->GetTrishapeRuntimeData();
                    const auto stride=rt.vertexDesc.GetSize();
                    if(rt.skinInstance || !renderer || !renderer->rawVertexData || !renderer->rawIndexData ||
                        !rt.vertexDesc.HasFlag(RE::BSGraphics::Vertex::VF_VERTEX) || stride<16 || stride>256 ||
                        !count.vertexCount || !count.triangleCount) {++rejected;continue;}
                    std::array<float,12> transform{};
                    for(uint32_t i=0;i<3;++i) for(uint32_t j=0;j<3;++j) transform[4*i+j]=tri->world.rotate.entry[i][j]*tri->world.scale;
                    transform[3]=tri->world.translate.x;transform[7]=tri->world.translate.y;transform[11]=tri->world.translate.z;
                    if(!std::ranges::all_of(transform,[](float v){return std::isfinite(v);})) {++rejected;continue;}
                    const uint32_t form=entry->waterType?entry->waterType->GetFormID():0u;
                    const uint32_t indexCount=uint32_t(count.triangleCount)*3u;
                    const auto vertices=reinterpret_cast<uintptr_t>(renderer->rawVertexData),indices=reinterpret_cast<uintptr_t>(renderer->rawIndexData);
                    const auto old=live.find(tri);
                    if(old!=live.end() && old->second.vertices==vertices && old->second.indices==indices &&
                        old->second.vertexCount==count.vertexCount && old->second.indexCount==indexCount &&
                        old->second.stride==stride && old->second.formID==form && old->second.transform==transform) {
                        seen.insert(tri);continue;
                    }
                    const uint64_t bytes=uint64_t(count.vertexCount)*sizeof(float3)+uint64_t(indexCount)*sizeof(uint32_t);
                    if(bytes>kSnapshotBytes-acquired || !DX12::HasAvailableSystemMemory(bytes)) {++rejected;continue;}
                    auto shape=std::make_shared<DX12::Shape>();
                    shape->identity=++nextID;shape->proceduralWater=true;shape->waterFormID=form;shape->transform=transform;
                    shape->positions.reserve(count.vertexCount);
                    bool valid=true;
                    for(uint32_t i=0;i<count.vertexCount;++i) {
                        float xyz[3];
                        std::memcpy(xyz,reinterpret_cast<const uint8_t*>(renderer->rawVertexData)+size_t(i)*stride,sizeof(xyz));
                        if(!std::isfinite(xyz[0])||!std::isfinite(xyz[1])||!std::isfinite(xyz[2])) {valid=false;break;}
                        shape->positions.push_back({xyz[0],xyz[1],xyz[2]});
                    }
                    if(!valid || !std::all_of(renderer->rawIndexData,renderer->rawIndexData+indexCount,
                        [&](uint16_t i){return i<count.vertexCount;})) {++rejected;continue;}
                    shape->indices.assign(renderer->rawIndexData,renderer->rawIndexData+indexCount);
                    acquired+=bytes;
                    live.insert_or_assign(tri,Live{RE::NiPointer<RE::BSTriShape>(tri),vertices,indices,
                        count.vertexCount,indexCount,stride,form,transform,std::move(shape)});
                    seen.insert(tri);
                }
            }
            std::erase_if(live,[&](const auto& pair){return !seen.contains(pair.first);});
            std::vector<std::shared_ptr<const DX12::Shape>> shapes;
            shapes.reserve(tiles.size()+live.size());
            uint32_t cached=0;
            for(const auto& tile:tiles) {
                if(attached.contains(CellKey(tile.tile.x,tile.tile.y))) continue;
                shapes.push_back(tile.shape);++cached;
            }
            for(const auto& [_,entry]:live) shapes.push_back(entry.shape);
            std::ranges::sort(shapes,{},[](const auto& shape){return shape->identity;});
            if(shapes.empty()) {
                if(lastGrid) {worker.Reset();lastGrid.reset();}
                desired.store(std::make_shared<const Desired>(Desired{scope,0,interior,cached,uint32_t(live.size()),rejected,cacheAvailable}),std::memory_order_release);
                return;
            }
            if(!lastGrid || !lastGrid->resident.front() || lastGrid->resident.front()->shapes!=shapes) {
                auto next=std::make_shared<DX12::Grid>();
                next->size=grid.size;next->wholeCell=interior;
                next->requested.front()=grid.requested.front();
                next->geometryRevision=++nextRevision;
                auto tile=std::make_shared<DX12::Tile>();
                tile->key=next->requested.front();
                tile->shapes=std::move(shapes);
                next->resident.front()=std::move(tile);
                lastGrid=std::move(next);
            }
            desired.store(std::make_shared<const Desired>(Desired{scope,lastGrid->geometryRevision,interior,cached,uint32_t(live.size()),rejected,cacheAvailable}),std::memory_order_release);
            // Reuse the native pool, mesh-key deduplication, packed BLAS,
            // compaction and fenced immutable publication. No texture recipes.
            if(worker.Start(device,context,true)) worker.Request(lastGrid);
        } catch(const std::exception& e) {
            desired.store(nullptr,std::memory_order_release);
            logger::debug("[NativeWater] scene acquisition deferred: {}",e.what());
        }
    }

    json NativeWaterScene::Diagnostics() const
    {
        const auto request=desired.load(std::memory_order_acquire);
        if(!request) return {{"active",false}};
        const auto scene=Get(request->scope);
        return {{"active",true},{"scope",request->scope},{"revision",request->revision},{"interior",request->interior},
            {"cacheAvailable",request->cacheAvailable},{"cachedTiles",request->cached},{"registeredMeshes",request->live},
            {"rejectedMeshes",request->rejected},{"published",bool(scene)},{"blasBytes",scene?scene->blasBytes:0ull},
            {"tlasBytes",scene?scene->tlasBytes:0ull}};
    }
}
