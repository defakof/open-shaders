#include "NativeMaterialEvaluation.h"
#include "NativeTextureSubstitutionPolicy.h"
#include "Features/DX12/DX12TaskScheduler.h"
#include "Features/DX12/DX12GpuRetirement.h"
#include "GraphicsBackend.h"
#include "Utils/TracyZones.h"

#include <chrono>
#include <mutex>
#include <tuple>

namespace DX12Native
{
    namespace
    {
        using Eval = NativeMaterialEvaluation;
        using Clock = std::chrono::steady_clock;
        constexpr auto kUnusedLifetime = std::chrono::seconds(15);
        constexpr auto kRetryDelay = std::chrono::seconds(2);
        // Bounded submitted uploads include staging allocations until their
        // copy fences retire. CPU workers never wait on a GPU fence.
        constexpr uint32_t kMaxInflight = 32;
        struct Entry
        {
            std::shared_ptr<const Eval::Texture> ready;
            std::string failure;
            Clock::time_point touched{}, retry{};
            bool pending = false;
        };
        struct Registry
        {
            std::mutex mutex, allocationGate;
            winrt::com_ptr<ID3D12Device> device;
            winrt::com_ptr<ID3D12CommandQueue> queue;
            std::unordered_map<std::string, std::shared_ptr<Entry>> entries;
            uint32_t inflight = 0;
            uint64_t admitted=0, completed=0, failures=0, readyHits=0, pendingHits=0, deferred=0, evictions=0;
            Clock::time_point lastTrim{};
            bool closing = false;
        };
        struct Service
        {
            std::mutex mutex;
            std::shared_ptr<Registry> registry;
            std::shared_ptr<std::atomic<uint64_t>> generation = std::make_shared<std::atomic<uint64_t>>(1);
        };
        Service& Residency() { static Service service; return service; }
        struct CopyBatch
        {
            winrt::com_ptr<ID3D12CommandQueue> queue;
            winrt::com_ptr<ID3D12CommandAllocator> allocator;
            winrt::com_ptr<ID3D12GraphicsCommandList> commands;
            winrt::com_ptr<ID3D12Fence> fence;
            std::vector<Eval::Upload> uploads;
        };
        void Finish(const std::shared_ptr<Registry>& registry, const std::shared_ptr<Entry>& entry,
            const std::shared_ptr<std::atomic<uint64_t>>& generation,
            std::shared_ptr<const Eval::Texture> texture, std::string failure)
        {
            std::scoped_lock lock(registry->mutex);
            if (!entry->pending) return;
            entry->pending = false;
            --registry->inflight;
            if (registry->closing) return;
            if (texture) ++registry->completed;
            else ++registry->failures;
            entry->ready = std::move(texture);
            entry->failure = std::move(failure);
            entry->touched = Clock::now();
            entry->retry = entry->touched + kRetryDelay;
            generation->fetch_add(1, std::memory_order_release);
        }
        void Load(const std::shared_ptr<Registry>& registry, const std::shared_ptr<Entry>& entry,
            const std::shared_ptr<std::atomic<uint64_t>>& generation, const std::shared_ptr<DX12::TaskScheduler>& scheduler,
            const std::string& path, bool cube)
        {
            ZoneScopedN("NativePBR::TextureResidency");
            std::shared_ptr<CopyBatch> batch;
            bool submitted = false;
            try {
                auto* d = registry->device.get();
                if (GpuRetirementFailed()) { Finish(registry,entry,generation,{},"native GPU retirement failed; restart required"); return; }
                if (GpuDeviceRemoved(d)) { Finish(registry,entry,generation,{},"native device removed"); return; }
                bool closing;
                { std::scoped_lock lock(registry->mutex); closing=registry->closing; }
                if (closing) { Finish(registry,entry,generation,{},"native texture service closed"); return; }
                VideoMemoryBudget budget;
                uint64_t remaining = budget.Query(d,0).effectiveBytes;
                bool incompatible = false;
                std::string reason;
                // Always load the physical format once; individual material
                // roles decide whether a BC4/sRGB interpretation is valid.
                auto upload = Eval::LoadTexture(d,path,remaining,reason,true,incompatible,cube,true,&registry->allocationGate);
                if (!upload) { Finish(registry,entry,generation,{},std::move(reason)); return; }
                batch=std::make_shared<CopyBatch>();
                batch->uploads.push_back(std::move(*upload));
                {
                    std::scoped_lock lock(registry->mutex);
                    if (!registry->closing) {
                        if (!registry->queue) {
                            D3D12_COMMAND_QUEUE_DESC desc{};
                            desc.Type=D3D12_COMMAND_LIST_TYPE_COPY;
                            Eval::Check(d->CreateCommandQueue(&desc,IID_PPV_ARGS(registry->queue.put())));
                            registry->queue->SetName(L"NativePBR::TextureCopyQueue");
                        }
                        batch->queue=registry->queue;
                    }
                }
                if (!batch->queue) { Finish(registry,entry,generation,{},"native texture service closed"); return; }
                Eval::Check(d->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_COPY,IID_PPV_ARGS(batch->allocator.put())));
                Eval::Check(d->CreateCommandList(0,D3D12_COMMAND_LIST_TYPE_COPY,batch->allocator.get(),nullptr,IID_PPV_ARGS(batch->commands.put())));
                Eval::Check(d->CreateFence(0,D3D12_FENCE_FLAG_NONE,IID_PPV_ARGS(batch->fence.put())));
                Eval::RecordUploads(batch->commands.get(),batch->uploads,true);
                Eval::Check(batch->commands->Close());
                ID3D12CommandList* lists[]{batch->commands.get()};
                if (GpuRetirementFailed()) { Finish(registry,entry,generation,{},"native GPU retirement failed; restart required"); return; }
                batch->queue->ExecuteCommandLists(1,lists);
                submitted=true;
                const auto signal=batch->queue->Signal(batch->fence.get(),1);
                if (FAILED(signal)) {
                    MarkGpuRetirementFailed();
                    RetireAfterFences(batch,registry->device,{FencePoint(batch->fence.get(),UINT64_MAX)});
                    Finish(registry,entry,generation,{},"native texture copy signal failed");
                    return;
                }
                auto complete=[registry,entry,generation,scheduler,batch] {
                    if (FenceValueCompleted(true,batch->fence->GetCompletedValue(),1u)) {
                        Finish(registry,entry,generation,batch->uploads.front().texture,{});
                        scheduler->RecordPublication(DX12::TaskLane::TextureResidency);
                    } else Finish(registry,entry,generation,{},"native texture copy failed");
                };
                if (!NotifyOnFence(FencePoint(batch->fence.get(),1),complete)) {
                    if (FenceValueCompleted(true,batch->fence->GetCompletedValue(),1u)) complete();
                    else {
                        RetireAfterFences(batch,registry->device,{FencePoint(batch->fence.get(),1)});
                        Finish(registry,entry,generation,{},"native texture fence registration failed");
                    }
                }
            } catch (...) {
                if (submitted && batch) {
                    MarkGpuRetirementFailed();
                    RetireAfterFences(batch,registry->device,{FencePoint(batch->fence.get(),UINT64_MAX)});
                }
                Finish(registry,entry,generation,{},"GPU allocation/upload setup");
            }
        }
        bool Current(const Eval::Texture& texture,const std::string& path)
        {
            std::error_code ec;
            const auto filename=Util::JoinRelativePath("Data",std::filesystem::path(path));
            const auto size=std::filesystem::file_size(filename,ec);
            if (texture.archiveBacked) return ec==std::errc::no_such_file_or_directory;
            if (ec || size!=texture.fileBytes) return false;
            const auto stamp=std::filesystem::last_write_time(filename,ec);
            return !ec && stamp==texture.fileStamp;
        }
    }

    uint64_t NativeMaterialEvaluation::TexturePublicationGeneration()
    {
        // A coarse retry tick prevents a transient budget/admission failure
        // from permanently stranding an incomplete material generation.
        const auto ticks=std::chrono::duration_cast<std::chrono::seconds>(Clock::now().time_since_epoch()).count();
        return Residency().generation->load(std::memory_order_acquire)*1'000'000ull + uint64_t(ticks/2);
    }

    json NativeMaterialEvaluation::SharedTextureStatus()
    {
        auto& service=Residency();
        std::shared_ptr<Registry> registry;
        {
            std::scoped_lock lock(service.mutex);
            registry=service.registry;
        }
        if (!registry) return {{"active",false}};
        std::scoped_lock lock(registry->mutex);
        uint64_t uniqueBytes=0, registryOnlyBytes=0, ready=0;
        for (const auto& [_,entry]:registry->entries) {
            if (!entry->ready) continue;
            ++ready;
            uniqueBytes+=entry->ready->bytes;
            if (entry->ready.use_count()==1) registryOnlyBytes+=entry->ready->bytes;
        }
        return {{"active",!registry->closing},{"trackedUniqueTextureBytes",uniqueBytes},
            {"registryOnlyTextureBytes",registryOnlyBytes},{"residentAssets",ready},
            {"inFlight",registry->inflight},{"trackedEntries",registry->entries.size()},
            {"systemTextureReservedBytes",DX12::TextureSystemMemoryBudget::Bytes()},
            {"systemTextureLimitBytes",DX12::TextureSystemMemoryBudget::kLimit},{"retirementFault",GpuRetirementFailed()},
            {"admitted",registry->admitted},{"completed",registry->completed},
            {"failed",registry->failures},{"readyCacheHits",registry->readyHits},
            {"deduplicatedPending",registry->pendingHits},{"admissionDeferred",registry->deferred},
            {"evictedEntries",registry->evictions}};
    }

    void NativeMaterialEvaluation::ResetSharedTextures()
    {
        auto& service=Residency();
        std::shared_ptr<Registry> old;
        {
            std::scoped_lock lock(service.mutex);
            old=std::exchange(service.registry,nullptr);
            if (old) service.generation->fetch_add(1,std::memory_order_release);
        }
        if (old) {
            std::scoped_lock lock(old->mutex);
            old->closing=true;
            old->entries.clear();
        }
    }

    std::shared_ptr<const Eval::Texture> NativeMaterialEvaluation::AcquireSharedTexture(ID3D12Device* device,
        const std::string& path,bool cube,bool request,std::string& reason)
    {
        if (!device || path.empty() || !path.starts_with("textures/") || NativePBR::DummyTextures::IsDummy(path) || GpuDeviceRemoved(device)) {
            reason="invalid native texture request"; return {};
        }
        auto& service=Residency();
        std::shared_ptr<Registry> registry;
        {
            std::scoped_lock lock(service.mutex);
            if (!service.registry || service.registry->device.get()!=device) {
                if (!request) return {};
                if (service.registry) {
                    std::scoped_lock oldLock(service.registry->mutex);
                    service.registry->closing=true;
                    service.registry->entries.clear();
                }
                service.registry=std::make_shared<Registry>();
                service.registry->device.copy_from(device);
            }
            registry=service.registry;
        }
        const auto key=path+(cube?"|cube":"|2d");
        const auto now=Clock::now();
        std::shared_ptr<Entry> entry;
        std::shared_ptr<const Eval::Texture> ready;
        {
            std::scoped_lock lock(registry->mutex);
            if (registry->closing) return {};
            if (const auto found=registry->entries.find(key);found!=registry->entries.end()) {
                entry=found->second;
                entry->touched=now;
                if (entry->pending) {++registry->pendingHits;reason="native texture pending";return {};}
                ready=entry->ready;
                if (!ready && now<entry->retry) {reason=entry->failure;return {};}
            }
        }
        // Never hold the registry lock across filesystem access.
        if (ready && Current(*ready,path)) {
            std::scoped_lock lock(registry->mutex);
            ++registry->readyHits;
            return ready;
        }
        if (!request) return {};
        if (GpuRetirementFailed()) {reason="native GPU retirement failed; restart required";return {};}
        auto scheduler=DX12::GetTaskScheduler();
        if (!scheduler) {reason="native texture admission deferred";return {};}
        {
            std::scoped_lock lock(registry->mutex);
            if (registry->closing) return {};
            // Keep pruning off the render thread and amortize the scan.
            if (now-registry->lastTrim>=std::chrono::seconds(1)) {
                registry->lastTrim=now;
                registry->evictions+=std::erase_if(registry->entries,[&](const auto& pair) {
                    const auto& value=pair.second;
                    return pair.first!=key && !value->pending && now-value->touched>kUnusedLifetime &&
                        (!value->ready || value->ready.use_count()==1);
                });
            }
            if (const auto found=registry->entries.find(key);found!=registry->entries.end()) {
                if (found->second->pending) {++registry->pendingHits;reason="native texture pending";return {};}
                if (found->second->ready && found->second->ready!=ready) return found->second->ready;
            }
            if (registry->inflight>=kMaxInflight || GpuRetirementFailed()) {++registry->deferred;reason="native texture admission deferred";return {};}
            auto& current=registry->entries[key];
            if (!current) current=std::make_shared<Entry>();
            current->ready.reset();
            current->failure.clear();
            current->touched=now;
            current->pending=true;
            ++registry->inflight;
            ++registry->admitted;
            entry=current;
        }
        try {
            if (scheduler->TrySubmit(DX12::TaskLane::TextureResidency,
                [registry,entry,generation=service.generation,scheduler,path,cube] {
                    Load(registry,entry,generation,scheduler,path,cube);
                })) {
                reason="native texture pending";
                return {};
            }
        } catch (...) {}
        {
            std::scoped_lock lock(registry->mutex);
            if (entry->pending) {entry->pending=false;--registry->inflight;++registry->deferred;}
        }
        reason="native texture admission deferred";
        return {};
    }
}
