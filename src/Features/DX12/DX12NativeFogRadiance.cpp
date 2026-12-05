#include "DX12NativeFogRadiance.h"
#include "DX12GpuRetirement.h"
#include "DX12NativeAcceleration.h"
#include "DX12NativeCharacterCasters.h"
#include "DX12TaskScheduler.h"
#include "DX12NativeMaterialEvaluation.h"
#include "VideoMemoryBudget.h"
#include "Features/NativeLLF/NativeLLF.h"
#include "Utils/D3D.h"
#include "Utils/FileSystem.h"
#include "Utils/TracyZones.h"
#include <algorithm>
#include <array>
#include <cmath>
#include <cstring>
#include <cstddef>
#include <directx/d3dx12.h>
#include <stdexcept>
#include <tuple>

namespace DX12Native {
    namespace {
        using Eval = NativeMaterialEvaluation;
        struct Constants {
            Matrix clipToWorld, viewProjection, view;
            float4 eye, cameraData, slices;
            uint32_t width, height, depth, lightCount;
            uint32_t instanceCount, hasCharacters, reverseZ;
            float phase;
            CasterBounds::Packed bounds;
        };
        static_assert(sizeof(Constants) == 304);
        constexpr uint64_t lightOffset = (sizeof(Constants) + 255ull) & ~255ull;
        constexpr uint64_t uploadBytes = lightOffset + uint64_t(DX12::kMaxPreparedLights) *
            kDirectLightRecordVectors * sizeof(DirectLightRecord);
        constexpr uint32_t cap = NativePBR::kGpuTextureDescriptorCapacity;
        bool SameGrid(const FogRadianceGrid& a, const FogRadianceGrid& b) {
            return a.width == b.width && a.height == b.height && a.depth == b.depth &&
                a.phase == b.phase && std::memcmp(&a.slices, &b.slices, sizeof(a.slices)) == 0;
        }
        bool ReadyScene(const std::shared_ptr<const TopLevel>& scene) {
            return scene && scene->scope && scene->acceleration && scene->producerFence && scene->producerValue &&
                FenceValueCompleted(true, scene->producerFence->GetCompletedValue(), scene->producerValue) &&
                scene->shadingGeometry && scene->shadingGeometry->buffer &&
                scene->shadingGeometry->revision == scene->geometryRevision && scene->materialEvaluation &&
                scene->materialEvaluation->records && scene->materialEvaluation->bindings &&
                scene->materialEvaluation->instanceCount == scene->shadingGeometry->instanceCount;
        }
        bool ValidCamera(const FogRadianceInputs& inputs) {
            for (const auto* matrix : { &inputs.clipToWorld, &inputs.viewProjection, &inputs.view })
                for (uint32_t r=0;r<4;++r)
                    for (uint32_t c=0;c<4;++c)
                        if (!std::isfinite(matrix->m[r][c])) return false;
            const auto& eye=inputs.eye;
            const auto& camera=inputs.cameraData;
            return std::isfinite(eye.x) && std::isfinite(eye.y) && std::isfinite(eye.z) &&
                std::isfinite(camera.x) && std::isfinite(camera.y) && camera.y>0 &&
                std::isfinite(camera.z) && std::abs(camera.z)>1e-8f && std::isfinite(camera.w);
        }
        bool ValidGrid(const FogRadianceGrid& grid) {
            return grid.width && grid.height && grid.depth && grid.width <= D3D11_REQ_TEXTURE3D_U_V_OR_W_DIMENSION &&
                grid.height <= D3D11_REQ_TEXTURE3D_U_V_OR_W_DIMENSION && grid.depth <= D3D11_REQ_TEXTURE3D_U_V_OR_W_DIMENSION &&
                std::isfinite(grid.phase) && std::isfinite(grid.slices.x) && grid.slices.x > 0 &&
                std::isfinite(grid.slices.y) && std::isfinite(grid.slices.z) && grid.slices.z > 0 &&
                FogRadianceWords(grid.width, grid.height, grid.depth) <= UINT32_MAX;
        }
    }

    struct NativeFogRadiance::Slot {
        uint32_t height = 0, layers = 0, frame = 0, scope = 0, characterFrame = UINT32_MAX;
        uint64_t serial = 0, geometryRevision = 0, materialRevision = 0, produced = 0, allocationBytes = 0;
        std::atomic<uint64_t> read{0};
        FogRadianceGrid grid;
        std::shared_ptr<const TopLevel> scene;
        std::shared_ptr<const CharacterCasterFrame> characters;
        std::shared_ptr<const NativeLLF::DirectInputFrame> inventory;
        std::unique_ptr<WrappedResource> radiance;
        winrt::com_ptr<ID3D12Resource> upload, emptyClusters;
        winrt::com_ptr<ID3D12DescriptorHeap> descriptors;
        winrt::com_ptr<ID3D12CommandAllocator> allocator;
        winrt::com_ptr<ID3D12GraphicsCommandList> commands;
    };

    struct NativeFogRadiance::State : std::enable_shared_from_this<State> {
        struct Request {
            FogRadianceGrid grid;
            FogRadianceInputs inputs;
            uint64_t serial = 0;
        };
        std::shared_ptr<DX12::TaskScheduler> scheduler;
        winrt::com_ptr<ID3D11Device> device;
        winrt::com_ptr<ID3D11DeviceContext> context;
        GraphicsBackend backend;
        SharedFence ready, consumed;
        winrt::com_ptr<ID3D12RootSignature> root;
        winrt::com_ptr<ID3D12PipelineState> pipeline;
        std::array<std::shared_ptr<Slot>, 3> slots;
        std::atomic<std::shared_ptr<const Request>> requested{};
        std::atomic<std::shared_ptr<Slot>> submitted{}, completed{};
        std::atomic<bool> scheduled{false}, closing{false};
        std::atomic<uint64_t> publications{}, acquisitions{}, misses{}, failures{};
        uint64_t nextSerial = 0;
        VideoMemoryBudget budget;

        ~State() {
            for (auto& slot : slots) {
                if (!slot) continue;
                std::vector dependencies{FencePoint(ready.fence12.get(), slot->produced),
                    FencePoint(consumed.fence12.get(), slot->read.load(std::memory_order_acquire))};
                RetireAfterFences(std::tuple{backend.commandQueue, root, pipeline, std::move(slot)},
                    backend.d3d12Device, std::move(dependencies));
            }
        }

        void Initialize() {
            std::string reason;
            const auto native = GraphicsBackend::Create(device.get(), context.get(), reason);
            if (!native) throw std::runtime_error(reason);
            auto* d = native->d3d12Device.get();
            const auto shader = Util::FileHelpers::ReadBoundedBinary(
                Util::PathHelpers::GetShadersPath() / "NativeComposite" / "NativeFogRadiance.dxil", 16 * VideoMemoryBudget::kMiB);
            CD3DX12_DESCRIPTOR_RANGE ranges[4];
            ranges[0].Init(D3D12_DESCRIPTOR_RANGE_TYPE_SRV, cap, 7, 0, 0);
            ranges[1].Init(D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 1, 0, 0, cap);
            ranges[2].Init(D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 1, 1, 0, cap + 1);
            ranges[3].Init(D3D12_DESCRIPTOR_RANGE_TYPE_UAV, 1, 0, 0, cap + 2);
            CD3DX12_ROOT_PARAMETER params[7];
            params[0].InitAsConstantBufferView(0);
            params[1].InitAsShaderResourceView(2);
            params[2].InitAsShaderResourceView(3);
            params[3].InitAsShaderResourceView(4);
            params[4].InitAsShaderResourceView(5);
            params[5].InitAsShaderResourceView(6);
            params[6].InitAsDescriptorTable(4, ranges);
            std::array<CD3DX12_STATIC_SAMPLER_DESC, 4> samplers;
            for (uint32_t mode = 0; mode < 4; ++mode)
                samplers[mode] = CD3DX12_STATIC_SAMPLER_DESC(mode, D3D12_FILTER_MIN_MAG_MIP_LINEAR,
                    (mode & 2) ? D3D12_TEXTURE_ADDRESS_MODE_WRAP : D3D12_TEXTURE_ADDRESS_MODE_CLAMP,
                    (mode & 1) ? D3D12_TEXTURE_ADDRESS_MODE_WRAP : D3D12_TEXTURE_ADDRESS_MODE_CLAMP,
                    D3D12_TEXTURE_ADDRESS_MODE_CLAMP);
            const CD3DX12_ROOT_SIGNATURE_DESC signature(UINT(std::size(params)), params, UINT(samplers.size()), samplers.data());
            winrt::com_ptr<ID3DBlob> blob, errors;
            winrt::com_ptr<ID3D12RootSignature> newRoot;
            winrt::com_ptr<ID3D12PipelineState> newPipeline;
            Eval::Check(D3D12SerializeRootSignature(&signature,D3D_ROOT_SIGNATURE_VERSION_1,blob.put(),errors.put()));
            Eval::Check(d->CreateRootSignature(0,blob->GetBufferPointer(),blob->GetBufferSize(),IID_PPV_ARGS(newRoot.put())));
            D3D12_COMPUTE_PIPELINE_STATE_DESC pso{};
            pso.pRootSignature = newRoot.get(); pso.CS = {shader.data(), shader.size()};
            Eval::Check(d->CreateComputePipelineState(&pso, IID_PPV_ARGS(newPipeline.put())));
            ready.Create(d, native->d3d11Device.get(), "NativeLLF::FogRadianceReady");
            consumed.Create(d, native->d3d11Device.get(), "NativeLLF::FogRadianceConsumed");
            backend = *native; root = std::move(newRoot); pipeline = std::move(newPipeline);
            backend.commandQueue->SetName(L"NativeLLF::FogRadianceQueue");
        }

        std::shared_ptr<Slot> Allocate(uint32_t height, uint32_t layers) {
            auto* d = backend.d3d12Device.get();
            const auto texture = CD3DX12_RESOURCE_DESC::Tex2D(DXGI_FORMAT_R32_UINT,kFogRadianceWidth,height,uint16_t(layers),1,1,0,
                D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS);
            const auto upload = CD3DX12_RESOURCE_DESC::Buffer(uploadBytes);
            const auto textureBytes = d->GetResourceAllocationInfo(0,1,&texture).SizeInBytes;
            const auto bufferBytes = d->GetResourceAllocationInfo(0,1,&upload).SizeInBytes;
            if (!textureBytes || textureBytes == UINT64_MAX || bufferBytes == UINT64_MAX ||
                textureBytes > UINT64_MAX - bufferBytes) return {};
            const auto bytes = textureBytes + bufferBytes;
            if (bytes > budget.Query(d,0).effectiveBytes) return {};
            auto next = std::make_shared<Slot>();
            next->height = height; next->layers = layers; next->allocationBytes = bytes;
            const D3D11_TEXTURE2D_DESC desc{kFogRadianceWidth,height,1,layers,DXGI_FORMAT_R32_UINT,
                {1,0},D3D11_USAGE_DEFAULT,D3D11_BIND_SHADER_RESOURCE|D3D11_BIND_UNORDERED_ACCESS,0,0};
            next->radiance = std::make_unique<WrappedResource>(desc,backend.d3d11Device.get(),d,"NativeLLF::FogRadiance");
            next->upload = Eval::Buffer(d,uploadBytes,D3D12_HEAP_TYPE_UPLOAD,D3D12_RESOURCE_STATE_GENERIC_READ);
            next->emptyClusters = Eval::Table(d,std::vector<uint32_t>(WorldClusters::kMaskHeaderWords,0u));
            const D3D12_DESCRIPTOR_HEAP_DESC descriptors{D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV,cap+3u,
                D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE,0};
            Eval::Check(d->CreateDescriptorHeap(&descriptors,IID_PPV_ARGS(next->descriptors.put())));
            Eval::Check(d->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT,IID_PPV_ARGS(next->allocator.put())));
            Eval::Check(d->CreateCommandList(0,D3D12_COMMAND_LIST_TYPE_DIRECT,next->allocator.get(),pipeline.get(),IID_PPV_ARGS(next->commands.put())));
            Eval::Check(next->commands->Close());
            return next;
        }

        std::shared_ptr<Slot> Produce(const Request& request) {
            ZoneScopedN("NativeLLF::FogRadiance::Produce");
            const auto& g = request.grid;
            const auto& in = request.inputs;
            if (closing.load(std::memory_order_acquire) || GraphicsBackend::NativeDeviceLost() ||
                !ReadyScene(in.scene) || !in.inventory || !ValidGrid(g) || !ValidCamera(in)) return {};
            const uint32_t count = uint32_t(in.inventory->points.size());
            if (count > DX12::kMaxPreparedLights || in.inventory->packedPoints.size() != count*kDirectLightRecordVectors ||
                in.inventory->scope != in.scene->scope || in.inventory->geometryRevision != in.scene->geometryRevision) return {};
            const auto words = FogRadianceWords(g.width,g.height,g.depth);
            const auto rows = (words + kFogRadianceWidth - 1) / kFogRadianceWidth;
            // Keep a fixed atlas row stride so the FXC reader and DXIL writer
            // use exactly the same addressing even across texture layers.
            const uint32_t height = kFogRadianceRows;
            const uint32_t layers = std::max(2u,uint32_t((rows+kFogRadianceRows-1)/kFogRadianceRows));
            if (layers > D3D11_REQ_TEXTURE2D_ARRAY_AXIS_DIMENSION) return {};
            std::shared_ptr<Slot> attempted;
            try {
                if (!pipeline) Initialize();
                winrt::com_ptr<ID3D12Device> sceneDevice;
                if (FAILED(in.scene->acceleration->GetDevice(IID_PPV_ARGS(sceneDevice.put()))) || sceneDevice.get()!=backend.d3d12Device.get()) return {};
                auto available = std::ranges::find_if(slots,[&](const auto& slot) {
                    return !slot || (slot.use_count()==1 && GpuFenceRetired(ready.fence12.get(),slot->produced) &&
                        GpuFenceRetired(consumed.fence12.get(),slot->read.load(std::memory_order_acquire)));
                });
                if (available==slots.end() || GpuDeviceRemoved(backend.d3d12Device.get())) return {};
                auto& slot=*available;
                if (!slot || slot->height<height || slot->layers<layers) {
                    auto replacement=Allocate(height,layers);
                    if (!replacement) return {};
                    slot=std::move(replacement);
                }
                attempted=slot;
                auto* d=backend.d3d12Device.get();
                slot->scene=in.scene; slot->inventory=in.inventory;
                slot->characters=in.characters;
                slot->grid=g; slot->frame=in.frame; slot->scope=in.scene->scope;
                slot->geometryRevision=in.scene->geometryRevision;
                slot->materialRevision=in.scene->materialEvaluation->revision;
                slot->characterFrame=slot->characters ? slot->characters->frame : UINT32_MAX;
                slot->serial=request.serial;
                const auto& evaluation=*in.scene->materialEvaluation;
                const Constants constants{in.clipToWorld,in.viewProjection,in.view,in.eye,in.cameraData,g.slices,
                    g.width,g.height,g.depth,count,evaluation.instanceCount,slot->characters?1u:0u,in.reverseZ?1u:0u,g.phase,
                    slot->characters?slot->characters->bounds.Pack():CasterBounds::Packed{}};
                void* mapped=nullptr; const D3D12_RANGE noRead{};
                Eval::Check(slot->upload->Map(0,&noRead,&mapped));
                std::memcpy(mapped,&constants,sizeof(constants));
                const auto& shared=in.inventory->packedUpload;
                const bool sharedLights=shared&&shared->Matches(d,in.inventory->packedPoints);
                if (count&&!sharedLights) std::memcpy(static_cast<std::byte*>(mapped)+lightOffset,in.inventory->packedPoints.data(),
                    in.inventory->packedPoints.size()*sizeof(DirectLightRecord));
                slot->upload->Unmap(0,nullptr);

                auto cpu=slot->descriptors->GetCPUDescriptorHandleForHeapStart();
                const auto step=d->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
                evaluation.WriteTextureViews(d,cpu);
                D3D12_SHADER_RESOURCE_VIEW_DESC as{};
                as.ViewDimension=D3D12_SRV_DIMENSION_RAYTRACING_ACCELERATION_STRUCTURE;
                as.Shader4ComponentMapping=D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
                as.RaytracingAccelerationStructure.Location=in.scene->acceleration->GetGPUVirtualAddress();
                d->CreateShaderResourceView(nullptr,&as,{cpu.ptr+SIZE_T(cap)*step});
                as.RaytracingAccelerationStructure.Location=slot->characters?slot->characters->acceleration->GetGPUVirtualAddress():0u;
                d->CreateShaderResourceView(nullptr,&as,{cpu.ptr+SIZE_T(cap+1)*step});
                D3D12_UNORDERED_ACCESS_VIEW_DESC out{};
                out.Format=DXGI_FORMAT_R32_UINT; out.ViewDimension=D3D12_UAV_DIMENSION_TEXTURE2DARRAY;
                out.Texture2DArray.ArraySize=slot->layers;
                d->CreateUnorderedAccessView(slot->radiance->resource.get(),nullptr,&out,{cpu.ptr+SIZE_T(cap+2)*step});
                Eval::Check(slot->allocator->Reset());
                Eval::Check(slot->commands->Reset(slot->allocator.get(),pipeline.get()));
                auto* cmd=slot->commands.get();
                auto barrier=CD3DX12_RESOURCE_BARRIER::Transition(slot->radiance->resource.get(),
                    D3D12_RESOURCE_STATE_COMMON,D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
                cmd->ResourceBarrier(1,&barrier);
                ID3D12DescriptorHeap* heaps[]{slot->descriptors.get()};
                cmd->SetDescriptorHeaps(1,heaps); cmd->SetComputeRootSignature(root.get());
                cmd->SetComputeRootConstantBufferView(0,slot->upload->GetGPUVirtualAddress());
                cmd->SetComputeRootShaderResourceView(1,sharedLights?shared->buffer->GetGPUVirtualAddress():slot->upload->GetGPUVirtualAddress()+lightOffset);
                const auto& clusters=in.inventory->clusters;
                const bool validClusters=clusters && clusters->table && clusters->device.get()==d &&
                    clusters->scope==in.scene->scope && clusters->lightCount==count;
                cmd->SetComputeRootShaderResourceView(2,(validClusters?clusters->table:slot->emptyClusters)->GetGPUVirtualAddress());
                cmd->SetComputeRootShaderResourceView(3,in.scene->shadingGeometry->buffer->GetGPUVirtualAddress());
                cmd->SetComputeRootShaderResourceView(4,evaluation.records->GetGPUVirtualAddress());
                cmd->SetComputeRootShaderResourceView(5,evaluation.bindings->GetGPUVirtualAddress());
                cmd->SetComputeRootDescriptorTable(6,slot->descriptors->GetGPUDescriptorHandleForHeapStart());
                cmd->Dispatch((g.width+7)/8,(g.height+7)/8,(g.depth+3)/4);
                barrier=CD3DX12_RESOURCE_BARRIER::Transition(slot->radiance->resource.get(),
                    D3D12_RESOURCE_STATE_UNORDERED_ACCESS,D3D12_RESOURCE_STATE_COMMON);
                cmd->ResourceBarrier(1,&barrier); Eval::Check(cmd->Close());
                Eval::Check(backend.commandQueue->Wait(in.scene->producerFence.get(),in.scene->producerValue));
                if (slot->characters) Eval::Check(WaitForPublishedFence(backend.commandQueue.get(),slot->characters->producerQueue.get(),slot->characters->readyFence.get(),slot->characters->readyValue));
                ID3D12CommandList* lists[]{cmd};
                const auto value=ready.Next();
                backend.commandQueue->ExecuteCommandLists(1,lists);
                slot->produced=kUntrackedFenceValue;
                Eval::Check(backend.commandQueue->Signal(ready.fence12.get(),value));
                slot->produced=value;
                submitted.store(slot,std::memory_order_release);
                return slot;
            } catch (const std::exception& e) {
                const auto previous=failures.fetch_add(1,std::memory_order_relaxed);
                if (!previous) logger::warn("[NativeLLF] Fog radiance dispatch failed: {}",e.what());
                if (attempted && attempted->produced!=kUntrackedFenceValue &&
                    GpuFenceRetired(ready.fence12.get(),attempted->produced))
                    for (auto& slot:slots) if (slot==attempted) {slot.reset();break;}
                return {};
            }
        }

        void Advance(std::shared_ptr<Slot> slot={}) {
            if (!slot) slot=submitted.load(std::memory_order_acquire);
            if (!slot || !ready.fence12 || !FenceValueCompleted(true,ready.fence12->GetCompletedValue(),slot->produced)) return;
            if (!submitted.compare_exchange_strong(slot,nullptr,std::memory_order_acq_rel)) return;
            slot->scene.reset(); slot->characters.reset(); slot->inventory.reset();
            if (!closing.load(std::memory_order_acquire)) {
                completed.store(slot,std::memory_order_release);
                publications.fetch_add(1,std::memory_order_relaxed);
                scheduler->RecordPublication(DX12::TaskLane::FogVisibility);
            }
            scheduled.store(false,std::memory_order_release);
            Kick();
        }

        void Kick() {
            if (closing.load(std::memory_order_acquire) || GraphicsBackend::NativeDeviceLost() ||
                scheduled.exchange(true,std::memory_order_acq_rel)) return;
            const auto desired=requested.load(std::memory_order_acquire);
            const auto published=completed.load(std::memory_order_acquire);
            if (!desired || (published && published->serial==desired->serial)) {
                scheduled.store(false,std::memory_order_release);
                if (requested.load(std::memory_order_acquire)!=desired) Kick();
                return;
            }
            auto self=shared_from_this();
            try {
                if (scheduler->TrySubmit(DX12::TaskLane::FogVisibility,[self] {
                    if (self->closing.load(std::memory_order_acquire)) {
                        self->scheduled.store(false,std::memory_order_release); return;
                    }
                    const auto request=self->requested.load(std::memory_order_acquire);
                    std::shared_ptr<Slot> slot;
                    try {if(request) slot=self->Produce(*request);} catch (...) {self->failures.fetch_add(1);}
                    if (!slot) {self->scheduled.store(false,std::memory_order_release);return;}
                    try {NotifyOnFence(FencePoint(self->ready.fence12.get(),slot->produced),
                        [self,slot]{self->Advance(slot);});} catch (...) {}
                })) return;
            } catch (...) {}
            scheduled.store(false,std::memory_order_release);
        }
    };

    NativeFogRadiance::~NativeFogRadiance(){Reset();}
    ID3D11ShaderResourceView* NativeFogRadiance::Begin(ID3D11Device* device,ID3D11DeviceContext* context,
        const FogRadianceGrid& grid,const FogRadianceInputs& inputs) {
        End();
        if (!device || !context || !ReadyScene(inputs.scene) || !ValidGrid(grid) || !ValidCamera(inputs) || GraphicsBackend::NativeDeviceLost()) return nullptr;
        try {
            auto worker=state.load(std::memory_order_acquire);
            if (!worker) {
                const auto scheduler=DX12::GetTaskScheduler();
                if (!scheduler) return nullptr;
                worker=std::make_shared<State>(); worker->scheduler=scheduler;
                worker->device.copy_from(device); worker->context.copy_from(context);
                state.store(worker,std::memory_order_release);
            }
            if (inputs.inventory) {
                const auto previous=worker->requested.load(std::memory_order_acquire);
                if (!previous || previous->inputs.frame!=inputs.frame || previous->inputs.inventory!=inputs.inventory ||
                    previous->inputs.scene!=inputs.scene || !SameGrid(previous->grid,grid)) {
                    auto request=std::make_shared<State::Request>();
                    request->grid=grid; request->inputs=inputs; request->serial=++worker->nextSerial;
                    worker->requested.store(std::move(request),std::memory_order_release);
                }
            }
            worker->Advance(); worker->Kick();
            auto slot=worker->completed.load(std::memory_order_acquire);
            const bool compatible=slot && SameGrid(slot->grid,grid) && slot->scope==inputs.scene->scope &&
                slot->geometryRevision==inputs.scene->geometryRevision && slot->materialRevision==inputs.scene->materialEvaluation->revision &&
                FogRadianceAgeAccepted(inputs.frame,slot->frame) &&
                (slot->characterFrame==UINT32_MAX ? !inputs.characters :
                    inputs.characters && FogRadianceAgeAccepted(inputs.frame,slot->characterFrame));
            if (!compatible) {worker->misses.fetch_add(1,std::memory_order_relaxed);return nullptr;}
            activeState=worker; active=std::move(slot);
            worker->acquisitions.fetch_add(1,std::memory_order_relaxed);
            return active->radiance->srv;
        } catch (...) {return nullptr;}
    }

    void NativeFogRadiance::End() {
        if (!active) return;
        const auto worker=std::move(activeState); auto slot=std::move(active);
        const auto value=worker->consumed.Next();
        slot->read.store(SUCCEEDED(worker->backend.d3d11Context->Signal(worker->consumed.fence11.get(),value))?
            value:kUntrackedFenceValue,std::memory_order_release);
    }
    void NativeFogRadiance::Reset() {
        End();
        if (auto worker=state.exchange(nullptr,std::memory_order_acq_rel)) {
            worker->closing.store(true,std::memory_order_release);
            worker->requested.store(nullptr,std::memory_order_release);
        }
    }
    json NativeFogRadiance::GetStatus() const {
        const auto worker=state.load(std::memory_order_acquire);
        if (!worker) return json::object();
        return {{"publications",worker->publications.load()},{"acquisitions",worker->acquisitions.load()},
            {"compatibilityMisses",worker->misses.load()},{"failures",worker->failures.load()},{"scheduled",worker->scheduled.load()}};
    }
}
