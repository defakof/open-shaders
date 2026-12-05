#pragma once

#include "DX12TaskScheduler.h"
#include "DX12NativeMaterialEvaluation.h"
#include "NativeWorldClusterMask.h"
#include "GraphicsBackend.h"
#include "VideoMemoryBudget.h"

#include <atomic>
#include <memory>

namespace DX12Native
{
    struct WorldLightClusterFrame
    {
        uint32_t scope = 0, lightCount = 0, preparedCount = 0;
        std::shared_ptr<const LightHierarchy::Publication> hierarchy;
        std::vector<WorldClusters::Sphere> envelopes;
        winrt::com_ptr<ID3D12Device> device;
        winrt::com_ptr<ID3D12Resource> table;
    };

    // NativeLLF owns the worker and the ordered emitter list. Its publication
    // depends only on world-space influence, not depth or the camera.
    class WorldLightClusterWorker
    {
        struct State
        {
            std::atomic<std::shared_ptr<const WorldLightClusterFrame>> latest;
            std::atomic<bool> busy{ false };
        };
        std::atomic<std::shared_ptr<State>> state;

    public:
        void Reset() { state.store(nullptr, std::memory_order_release); }

        std::shared_ptr<const WorldLightClusterFrame> Update(ID3D12Device* device, uint32_t scope,
            std::vector<WorldClusters::Sphere> observed, uint32_t preparedCount)
        {
            preparedCount=std::min(preparedCount,uint32_t(observed.size()));
            if (!device || !scope || observed.empty() || observed.size() > WorldClusters::kMaskMaxLights ||
                GraphicsBackend::NativeDeviceLost() || !std::ranges::all_of(observed, WorldClusters::Valid)) return {};
            auto current = state.load(std::memory_order_acquire);
            if (!current) {
                auto fresh = std::make_shared<State>();
                if (state.compare_exchange_strong(current, fresh, std::memory_order_acq_rel))
                    current = std::move(fresh);
                if (!current) return {};
            }
            auto previous = current->latest.load(std::memory_order_acquire);
            if (previous && (previous->scope != scope || previous->device.get() != device)) previous.reset();
            if (previous && previous->preparedCount==preparedCount && WorldClusters::EnvelopesCover(previous->envelopes, observed)) return previous;
            const auto scheduler = DX12::GetTaskScheduler();
            if (!scheduler || current->busy.exchange(true, std::memory_order_acq_rel)) return {};
            try {
                winrt::com_ptr<ID3D12Device> retained;
                retained.copy_from(device);
                if (scheduler->TrySubmit(DX12::TaskLane::Clusters, [current, scheduler, previous = std::move(previous),
                    device = std::move(retained), scope, preparedCount, observed = std::move(observed)]() {
                    try {
                        if (!GraphicsBackend::NativeDeviceLost()) {
                            auto next = std::make_shared<WorldLightClusterFrame>();
                            next->scope = scope; next->lightCount = uint32_t(observed.size()); next->device = device;
                            next->preparedCount=preparedCount;
                            const std::span<const WorldClusters::Sphere> prior = previous ?
                                std::span<const WorldClusters::Sphere>(previous->envelopes) : std::span<const WorldClusters::Sphere>{};
                            if (WorldClusters::UpdateEnvelopes(observed, prior, next->envelopes)) {
                                if (const auto grid = WorldClusters::MakeGrid(next->envelopes)) {
                                    auto words = WorldClusters::BuildMaskTable(*grid, next->envelopes);
                                    if (!words.empty()) {
                                        std::vector<LightHierarchy::Emitter> emitters;
                                        emitters.reserve(next->envelopes.size());
                                        for(uint32_t i=0;i<next->envelopes.size();++i) {
                                            const auto& sphere=next->envelopes[i];
                                            emitters.push_back({sphere.center,sphere.radius,1.0f,i,uint64_t(i)+1u});
                                        }
                                        const auto* priorHierarchy=previous?previous->hierarchy.get():nullptr;
                                        next->hierarchy=std::make_shared<const LightHierarchy::Publication>(
                                            LightHierarchy::Publish(scope,priorHierarchy?priorHierarchy->revision+1u:1u,
                                                emitters,preparedCount,priorHierarchy));
                                        WorldClusters::AppendHierarchy(words,*next->hierarchy);
                                        const auto desc = CD3DX12_RESOURCE_DESC::Buffer(uint64_t(words.size()) * sizeof(uint32_t));
                                        const auto allocation = device->GetResourceAllocationInfo(0, 1, &desc).SizeInBytes;
                                        VideoMemoryBudget budget;
                                        if (allocation && allocation != UINT64_MAX && allocation <= budget.Query(device.get(), 0).effectiveBytes) {
                                            next->table = NativeMaterialEvaluation::Table(device.get(), words);
                                            next->table->SetName(L"NativeLLF::WorldClusters");
                                            current->latest.store(std::move(next), std::memory_order_release);
                                            scheduler->RecordPublication(DX12::TaskLane::Clusters);
                                        }
                                    }
                                }
                            }
                        }
                    } catch (...) {}
                    current->busy.store(false, std::memory_order_release);
                })) return {};
            } catch (...) {}
            current->busy.store(false, std::memory_order_release);
            return {};
        }
    };
}
