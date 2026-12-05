#include "DX12NativeWaterScene.h"
#include "DX12Control.h"
#include "DX12GpuRetirement.h"
#include "DX12TaskScheduler.h"
#include "Globals.h"
#include "Features/UnifiedWater.h"
#include "SystemMemoryBudget.h"
#include "Utils/TracyZones.h"
#include "Utils/Game.h"
#include "RE/T/TESWaterSystem.h"
#include "RE/T/TESWaterObject.h"
#include "RE/T/TESWaterForm.h"
#include "RE/T/TESObjectCELL.h"
#include "RE/T/TESWorldSpace.h"
#include "RE/T/TES.h"
#include <algorithm>
#include <cstring>
#include <unordered_set>
#include <map>
#include <tuple>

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
    }

    void NativeWaterScene::Reset()
    {
        desired.store(nullptr,std::memory_order_release);
        worker.Stop();
        live.clear();tiles.reset();publishedTiles.reset();lastGrid.reset();cacheOwner.reset();
        cachedSource.reset();preparedSource.reset();preparedAttached.clear();prepareJob.reset();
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

    bool NativeWaterScene::PrepareWorldTiles(const AttachedCells& attached)
    {
        if(prepareJob && prepareJob->finished.load(std::memory_order_acquire)) {
            if(prepareJob->source==cachedSource && prepareJob->attached==attached && prepareJob->result) {
                tiles=std::move(prepareJob->result);
                preparedSource=cachedSource;preparedAttached=attached;
            }
            prepareJob.reset();
        }
        if(!cachedSource) {
            tiles.reset();preparedSource.reset();preparedAttached.clear();
            return true;
        }
        if(preparedSource==cachedSource && preparedAttached==attached && tiles) return true;
        if(prepareJob) return false;
        auto scheduler=DX12::GetTaskScheduler();
        if(!scheduler) return false;
        auto job=std::make_shared<PrepareJob>();
        job->source=cachedSource;job->attached=attached;
        const auto previous=tiles;
        const auto ids=tileIDs;
        if(!scheduler->TrySubmit(DX12::TaskLane::ScenePrepare,[job,previous,ids]() {
            try {
                using Key=std::tuple<int32_t,int32_t,uint32_t,uint32_t,uint32_t,float>;
                auto key=[](WaterGeometry::CellRectangle r,uint32_t form,float height) {
                    return Key{r.x,r.y,r.width,r.height,form,height};
                };
                std::map<Key,std::shared_ptr<const DX12::Shape>> existing;
                if(previous) for(const auto& tile:*previous)
                    existing.emplace(key(tile.rect,tile.formID,tile.height),tile.shape);
                auto next=std::make_shared<PreparedTiles>();
                next->reserve(job->source->size());
                for(const auto& source:*job->source) {
                    std::vector<WaterGeometry::CellRectangle> rectangles{{source.x,source.y,source.size,source.size}};
                    for(const auto& [x,y]:job->attached) WaterGeometry::RemoveCell(rectangles,x,y);
                    for(const auto rect:rectangles) {
                        auto found=existing.find(key(rect,source.formID,source.height));
                        if(found!=existing.end()) {
                            next->push_back({rect,source.formID,source.height,found->second});continue;
                        }
                        auto transform=WaterGeometry::PlaneTransform(rect,source.height);
                        if(!transform) continue;
                        auto shape=std::make_shared<DX12::Shape>();
                        // Cached planes and registered meshes own distinct IDs.
                        shape->identity=(1ull<<63)|(ids->fetch_add(1,std::memory_order_relaxed)+1);
                        shape->proceduralWater=true;shape->waterFormID=source.formID;
                        shape->positions={{0,0,0},{1,0,0},{0,1,0},{1,1,0}};
                        shape->indices={0,1,2,2,1,3};shape->transform=*transform;
                        shape->SealMeshKey();
                        next->push_back({rect,source.formID,source.height,std::move(shape)});
                    }
                }
                job->result=std::move(next);
            } catch(const std::exception& e) {
                logger::debug("[NativeWater] world plane preparation deferred: {}",e.what());
            } catch(...) {}
            job->finished.store(true,std::memory_order_release);
        })) return false;
        prepareJob=std::move(job);
        return false;
    }

    void NativeWaterScene::Update(const DX12::Grid& grid,ID3D11Device* device,ID3D11DeviceContext* context,uint32_t frame)
    {
        ZoneScopedN("DX12::WaterScene::Capture");
        if(!device || !context || !globals::features::dx12Control.WantsMaterialPreparation() ||
            !globals::game::player || !globals::game::tes || grid.requested.empty() || !grid.requested.front().scope) return;
        const auto location=Util::GetPlayerSpatialLocation();
        if(!location || !location->cell || !location->cell->IsAttached()) return;
        const auto* cell=location->cell;
        const bool interior=cell->IsInteriorCell();
        const auto* world=interior?nullptr:location->worldspace;
        const uint32_t scope=grid.requested.front().scope;
        if((interior?cell->GetFormID():(world?world->GetFormID():0u))!=scope) {Reset();return;}
        if(capturedScope!=scope) {Reset();capturedScope=scope;}
        const auto window=WaterGeometry::Window(grid.requested.front().x,grid.requested.front().y,grid.size);
        if(!interior && !window) return;
        try {
            // Refresh only on immutable cache replacement. The heavy plane
            // subdivision and shape creation run on the native CPU pool.
            if(!interior && (lastCacheFrame==UINT32_MAX || frame-lastCacheFrame>=kCacheRefreshFrames)) {
                auto source=globals::features::unifiedWater.GetNativeWorldWaterTiles(world,cacheOwner);
                if(source.cache!=cacheOwner) {
                    cachedSource=source.available?std::make_shared<const CachedSource>(std::move(source.tiles)):nullptr;
                    cacheOwner=std::move(source.cache);
                }
                cacheAvailable=source.available;lastCacheFrame=frame;
            }
            AttachedCells attached;
            auto liveWindow=window;
            if(!interior) if(const auto* cells=globals::game::tes->gridCells) {
                for(uint32_t x=0;x<cells->length;++x)
                    for(uint32_t y=0;y<cells->length;++y) {
                        auto* current=cells->GetCell(x,y);
                        if(!current || !current->IsAttached() || !current->IsExteriorCell()) continue;
                        if(const auto* coords=current->GetCoordinates()) {
                            attached.emplace(coords->cellX,coords->cellY);
                            liveWindow->minX=std::min(liveWindow->minX,int32_t(coords->cellX));
                            liveWindow->minY=std::min(liveWindow->minY,int32_t(coords->cellY));
                            liveWindow->maxX=std::max(liveWindow->maxX,int32_t(coords->cellX));
                            liveWindow->maxY=std::max(liveWindow->maxY,int32_t(coords->cellY));
                        }
                    }
            }
            const bool prepared=PrepareWorldTiles(attached);
            bool liveChanged=false;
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
                        (!interior && !InWindow(*liveWindow,tri->worldBound.center.x,tri->worldBound.center.y,tri->worldBound.radius))) continue;
                    const auto& rt=tri->GetGeometryRuntimeData();
                    const auto* renderer=rt.rendererData;
                    const auto count=tri->GetTrishapeRuntimeData();
                    auto desc=rt.vertexDesc;
                    const auto stride=desc.GetSize();
                    if(rt.skinInstance || !renderer || !renderer->rawVertexData || !renderer->rawIndexData ||
                        !desc.HasFlag(RE::BSGraphics::Vertex::VF_VERTEX) || stride<16 || stride>256 ||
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
                    liveChanged=true;
                    live.insert_or_assign(tri,Live{RE::NiPointer<RE::BSTriShape>(tri),vertices,indices,
                        count.vertexCount,indexCount,stride,form,transform,std::move(shape)});
                    seen.insert(tri);
                }
            }
            liveChanged|=std::erase_if(live,[&](const auto& pair){return !seen.contains(pair.first);})!=0;
            // Do not publish cached planes with stale attached-cell holes.
            if(!prepared) {if(liveChanged) lastGrid.reset();desired.store(nullptr,std::memory_order_release);return;}
            const uint32_t cached=tiles?uint32_t(tiles->size()):0u;
            if(!cached && live.empty()) {
                if(lastGrid) {worker.Reset();lastGrid.reset();}
                publishedTiles.reset();
                desired.store(std::make_shared<const Desired>(Desired{scope,0,interior,cached,uint32_t(live.size()),rejected,cacheAvailable}),std::memory_order_release);
                return;
            }
            if(!lastGrid || liveChanged || publishedTiles!=tiles) {
                std::vector<std::shared_ptr<const DX12::Shape>> shapes;
                shapes.reserve(cached+live.size());
                if(tiles) for(const auto& tile:*tiles) shapes.push_back(tile.shape);
                for(const auto& [_,entry]:live) shapes.push_back(entry.shape);
                std::ranges::sort(shapes,{},[](const auto& shape){return shape->identity;});
                auto next=std::make_shared<DX12::Grid>();
                next->size=grid.size;next->wholeCell=interior;
                next->requested.front()=grid.requested.front();
                next->geometryRevision=++nextRevision;
                auto tile=std::make_shared<DX12::Tile>();
                tile->key=next->requested.front();
                tile->shapes=std::move(shapes);
                next->resident.front()=std::move(tile);
                lastGrid=std::move(next);publishedTiles=tiles;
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
