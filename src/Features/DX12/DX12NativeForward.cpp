#include "DX12NativeForward.h"
#include "DX12GpuRetirement.h"
#include "DX12Control.h"
#include "DX12NativeScene.h"
#include "Deferred.h"
#include "Features/LinearLighting.h"
#include "Features/PostProcessing.h"
#include "Features/CSUtility.h"
#include "Features/NativeCubemaps/NativeCubemaps.h"
#include "Features/RainRefraction.h"
#include "RE/B/BSWaterShaderMaterial.h"
#include "RE/B/BSWaterShaderProperty.h"
#include <cmath>
#include <cstring>
#include "Features/Upscaling.h"
#include "Globals.h"
#include "GpuPass.h"
#include "ShaderCache.h"
#include "State.h"
#include "Util.h"
#include "Utils/FileSystem.h"
#include "Utils/D3D.h"
#include <algorithm>
#include <directx/d3dx12.h>
#include <stdexcept>
#include <utility>

namespace DX12Native
{
    namespace
    {
        constexpr auto kFormat = DXGI_FORMAT_R16G16B16A16_FLOAT;
        constexpr UINT kTransmissionSlot = 6;
        constexpr UINT kBlendRegister = 13;
        constexpr UINT kWaterIdentitySlot = 7;
        constexpr uint32_t kWaterCaptureTag = 0x57415452u;
        constexpr uint32_t kWaterSuppressTag = 0x57415453u;
        constexpr float kBlack[4]{};
        constexpr float kUnit[4]{ 1, 1, 1, 1 };

        bool IndependentFactor(D3D11_BLEND factor)
        {
            switch (factor) {
            case D3D11_BLEND_ZERO: case D3D11_BLEND_ONE:
            case D3D11_BLEND_SRC_COLOR: case D3D11_BLEND_INV_SRC_COLOR:
            case D3D11_BLEND_SRC_ALPHA: case D3D11_BLEND_INV_SRC_ALPHA:
            case D3D11_BLEND_BLEND_FACTOR: case D3D11_BLEND_INV_BLEND_FACTOR:
                return true;
            default: return false;
            }
        }

        void BindTargets(ID3D11DeviceContext* context, UINT count, ID3D11RenderTargetView* const* views, ID3D11DepthStencilView* depth)
        {
            context->OMSetRenderTargetsAndUnorderedAccessViews(count, views, depth, 0,
                D3D11_KEEP_UNORDERED_ACCESS_VIEWS, nullptr, nullptr);
        }
    }

    NativeForward::DrawScope::~DrawScope()
    {
        if (!context)
            return;
        std::array<ID3D11RenderTargetView*, 8> views{};
        for (size_t i = 0; i < views.size(); ++i)
            views[i] = targets[i].get();
        BindTargets(context, count, views.data(), depth.get());
        if (changedBlend) {
            context->OMSetBlendState(blend.get(), factors, sampleMask);
            auto* cb = constants.get();
            context->PSSetConstantBuffers(kBlendRegister, 1, &cb);
        }
    }

    NativeForward::~NativeForward()
    {
        Abort();
        for (auto& slot : slots) {
            if (!slot) continue;
            std::vector<FenceDependency> dependencies{ FencePoint(slot->fence.fence12.get(), slot->lastUse) };
            for (const auto& consumer : slot->consumers)
                dependencies.push_back({ consumer.first, consumer.second });
            auto device = slot->device;
            RetireAfterFences(std::move(slot), std::move(device), std::move(dependencies));
        }
    }

    void NativeForward::Initialize()
    {
        // Serialize resource transitions with the opaque producer's queue.
        const auto* scene = globals::features::dx12NativeScene.GetNativeBackend();
        if (!scene)
            throw std::runtime_error("Native scene backend unavailable");
        if (pipeline) {
            if (backend.d3d12Device.get() != scene->d3d12Device.get() ||
                backend.commandQueue.get() != scene->commandQueue.get() ||
                backend.d3d11Context.get() != scene->d3d11Context.get())
                throw std::runtime_error("Native forward backend changed");
            return;
        }
        backend = *scene;
        auto* device = backend.d3d12Device.get();
        D3D12_FEATURE_DATA_FORMAT_SUPPORT format{ kFormat };
        DX::ThrowIfFailed(device->CheckFeatureSupport(D3D12_FEATURE_FORMAT_SUPPORT, &format, sizeof(format)));
        if (!(format.Support2 & D3D12_FORMAT_SUPPORT2_UAV_TYPED_LOAD) || !(format.Support2 & D3D12_FORMAT_SUPPORT2_UAV_TYPED_STORE))
            throw std::runtime_error("Native forward HDR UAV format unsupported");
        CD3DX12_DESCRIPTOR_RANGE ranges[2];
        ranges[0].Init(D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 7, 0);
        ranges[1].Init(D3D12_DESCRIPTOR_RANGE_TYPE_UAV, 1, 0);
        CD3DX12_ROOT_PARAMETER params[4];
        params[0].InitAsDescriptorTable(2, ranges);
        params[1].InitAsConstants(48, 0);
        params[2].InitAsShaderResourceView(7);
        params[3].InitAsShaderResourceView(8);
        const CD3DX12_STATIC_SAMPLER_DESC sampler(0,D3D12_FILTER_MIN_MAG_MIP_LINEAR,
            D3D12_TEXTURE_ADDRESS_MODE_CLAMP,D3D12_TEXTURE_ADDRESS_MODE_CLAMP,D3D12_TEXTURE_ADDRESS_MODE_CLAMP);
        const CD3DX12_ROOT_SIGNATURE_DESC signature(4, params,1,&sampler);
        winrt::com_ptr<ID3DBlob> blob, errors;
        DX::ThrowIfFailed(D3D12SerializeRootSignature(&signature, D3D_ROOT_SIGNATURE_VERSION_1, blob.put(), errors.put()));
        winrt::com_ptr<ID3D12RootSignature> newRoot;
        DX::ThrowIfFailed(device->CreateRootSignature(0, blob->GetBufferPointer(), blob->GetBufferSize(), IID_PPV_ARGS(newRoot.put())));
        const auto bytecode = Util::FileHelpers::ReadBoundedBinary(Util::PathHelpers::GetShadersPath() / "NativeComposite" / "CompositeNativeForward.dxil", 16 * VideoMemoryBudget::kMiB);
        D3D12_COMPUTE_PIPELINE_STATE_DESC pso{};
        pso.pRootSignature = newRoot.get();
        pso.CS = { bytecode.data(), bytecode.size() };
        winrt::com_ptr<ID3D12PipelineState> newPipeline;
        DX::ThrowIfFailed(device->CreateComputePipelineState(&pso, IID_PPV_ARGS(newPipeline.put())));
        D3D11_BUFFER_DESC cb{};
        cb.ByteWidth = sizeof(BlendConstants);
        cb.Usage = D3D11_USAGE_DEFAULT;
        cb.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
        DX::ThrowIfFailed(backend.d3d11Device->CreateBuffer(&cb, nullptr, blendCB.put()));
        root = std::move(newRoot);
        pipeline = std::move(newPipeline);
    }

    std::unique_ptr<WrappedResource> NativeForward::MakeCapture(uint32_t width, uint32_t height, const char* name, DXGI_FORMAT format)
    {
        const auto allocation = CD3DX12_RESOURCE_DESC::Tex2D(format, width, height, 1, 1, 1, 0, D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET);
        const auto bytes = backend.d3d12Device->GetResourceAllocationInfo(0, 1, &allocation).SizeInBytes;
        if (!bytes || bytes == UINT64_MAX)
            throw std::runtime_error("Invalid native forward raster allocation size");
        if (bytes > budget.Query(backend.d3d12Device.get(), 0).effectiveBytes) {
            // Reclaim retired, inactive captures before rejecting a current draw.
            // The upscaler leases only the published output, not the capture groups.
            for (auto& slot : slots) {
                if (!slot || slot == active || !GpuFenceRetired(slot->fence.fence12.get(), slot->lastUse))
                    continue;
                slot->groups.clear();
                slot->sky.reset();
                slot->waterPrefix = nullptr;
                if ((!slot->frame || slot->frame.use_count() == 1) &&
                    std::ranges::all_of(slot->consumers, [](const auto& point) { return GpuFenceRetired(point.first.get(), point.second); }))
                    slot.reset();
            }
            if (bytes > budget.Query(backend.d3d12Device.get(), 0).effectiveBytes)
                throw std::runtime_error("Native forward raster allocation exceeds local budget");
        }
        D3D11_TEXTURE2D_DESC desc{};
        desc.Width = width; desc.Height = height;
        desc.MipLevels = desc.ArraySize = desc.SampleDesc.Count = 1;
        desc.Format = format;
        desc.Usage = D3D11_USAGE_DEFAULT;
        desc.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
        return std::make_unique<WrappedResource>(desc, backend.d3d11Device.get(), backend.d3d12Device.get(), name);
    }

    void NativeForward::Begin()
    {
        if (!globals::state || globals::state->IsWorldMap3DOpen() || !globals::features::dx12Control.WantsMaterialPreparation() ||
            !globals::game::renderer || !globals::game::graphicsState || globals::state->nativeFirstPersonDepth ||
            (globals::state->permutationData.ExtraShaderDescriptor & static_cast<uint32_t>(State::ExtraShaderDescriptors::IsReflections)))
            return;
        if (active && active->engineFrame == globals::game::graphicsState->GetFrameCount() &&
            active->pluginFrame == globals::state->frameCount)
            return;
        Abort();
        // Release upstream inputs independently of the upscaler's color lease.
        for (auto& slot : slots) {
            if (slot && GpuFenceRetired(slot->fence.fence12.get(), slot->lastUse)) {
                slot->opaque.reset();
                slot->raster.reset();
                slot->world.reset();
                slot->waterLights.reset();
                slot->waterReflection.reset();
                slot->waterEnvironment.reset();
                slot->waterCube.reset();
            }
        }
        waterMaterial=0;
        try {
            Initialize();
            if (!GraphicsBackend::CheckNativeDeviceHealth(backend.d3d12Device.get(), backend.d3d11Device.get()))
                return;
            auto& main = globals::game::renderer->GetRuntimeData().renderTargets[RE::RENDER_TARGET::kMAIN];
            if (!main.texture || !main.RTV)
                return;
            D3D11_TEXTURE2D_DESC desc{};
            Util::AsReal(main.texture)->GetDesc(&desc);
            if (desc.ArraySize != 1 || desc.MipLevels != 1 || desc.SampleDesc.Count != 1)
                return;
            auto available = std::ranges::find_if(slots, [](const auto& slot) {
                if (!slot) return true;
                return (!slot->frame || slot->frame.use_count() == 1) &&
                    GpuFenceRetired(slot->fence.fence12.get(), slot->lastUse) &&
                    std::ranges::all_of(slot->consumers, [](const auto& point) { return GpuFenceRetired(point.first.get(), point.second); });
            });
            if (available == slots.end())
                return;
            if (!*available || (*available)->rasterWidth != desc.Width || (*available)->rasterHeight != desc.Height) {
                auto slot = std::make_shared<Slot>();
                slot->device = backend.d3d12Device;
                slot->rasterWidth = desc.Width;
                slot->rasterHeight = desc.Height;
                slot->root = root;
                slot->pipeline = pipeline;
                slot->fence.Create(backend.d3d12Device.get(), backend.d3d11Device.get(), "NativeForward::Frame");
                *available = std::move(slot);
            }
            active = *available;
            auto& slot = *active;
            slot.frame.reset();
            slot.opaque.reset();
            slot.raster.reset();
            slot.consumers.clear();
            slot.boundaries.clear();
            slot.usedGroups = 0;
            slot.groupOpen = slot.sealed = slot.failed = slot.skyWritten = slot.hasWater = false;
            slot.engineFrame = globals::game::graphicsState->GetFrameCount();
            slot.pluginFrame = globals::state->frameCount;
            slot.linearLighting = globals::features::linearLighting.IsLinearLightingActive();
            slot.aces = slot.linearLighting && globals::features::linearLighting.settings.enableACEScg && globals::features::postProcessing.loaded;
            slot.lastUse = UINT64_MAX;
            mainView = Util::AsReal(main.RTV);
            winrt::com_ptr<ID3D11RenderTargetView> bound;
            backend.d3d11Context->OMGetRenderTargets(1, bound.put(), nullptr);
            mainBound = bound.get() == mainView;
        } catch (...) {
            if (!std::exchange(loggedFailure, true))
                logger::warn("[NativeForward] Begin: {}", Util::DescribeCurrentD3DException());
            Abort();
        }
    }

    void NativeForward::SealOpaque(std::shared_ptr<const FullNativeFinalColorFrame> opaque)
    {
        if (!active || active->sealed) return;
        active->sealed = true;
        if (!opaque || opaque->frame != active->engineFrame || !opaque->input || !opaque->input->material ||
            !opaque->input->material->raster || !opaque->color) {
            active->failed = true;
            return;
        }
        active->opaque = std::move(opaque);
        active->raster = active->opaque->input->material->raster;
        const auto world = globals::features::dx12NativeScene.GetWorldFrame(active->engineFrame, active->pluginFrame);
        if (!world) {
            active->failed = true;
            return;
        }
        active->reverseDepth = world->reverseZ;
        active->world = world;
        auto direct=globals::features::dx12NativeScene.GetFullNativeDirect(active->engineFrame);
        if(direct && direct->frame==active->engineFrame && direct->lights && direct->readyFence &&
            MaterialFrameContract::ValidProducerSignal(direct->readyValue,direct->readyFence->GetCompletedValue()) &&
            direct->lightCount<=direct->packedLights.size()/7)
            active->waterLights=std::move(direct);
    }

    void NativeForward::ObserveTargets(UINT count, ID3D11RenderTargetView* const* views)
    {
        if (active && count != D3D11_KEEP_RENDER_TARGETS_AND_DEPTH_STENCIL)
            mainBound = count && views && views[0] == mainView;
    }

    void NativeForward::BoundaryAt(BoundaryKind kind)
    {
        if (!active) return;
        auto& slot = *active;
        slot.groupOpen = false;
        if (slot.boundaries.empty() || slot.boundaries.back().beforeGroup != slot.usedGroups || slot.boundaries.back().kind != kind)
            slot.boundaries.push_back({ slot.usedGroups, kind });
    }

    uint32_t NativeForward::BeginWaterPass(const RE::BSRenderPass* pass)
    {
        const auto previous=std::exchange(waterMaterial,0u);
        if(!active || !pass || !pass->shader || !pass->geometry ||
            pass->shader->shaderType.get()!=RE::BSShader::Type::Water) return previous;
        try {
            const auto prop=pass->geometry->GetGeometryRuntimeData().shaderProperty.get();
            if(!prop || prop->GetRTTI()!=globals::rtti::BSWaterShaderPropertyRTTI.get()) return previous;
            const auto* material=static_cast<const RE::BSWaterShaderMaterial*>(
                static_cast<RE::BSWaterShaderProperty*>(prop)->GetBaseMaterial());
            if(!material) return previous;
            const auto& a=material->shallowWaterColor;
            const auto& b=material->deepWaterColor;
            const auto& r=material->reflectionColor;
            const WaterMaterial record{
                {a.red,a.green,a.blue,material->fresnelAmount},
                {b.red,b.green,b.blue,material->alpha},
                {r.red,r.green,r.blue,material->reflectionAmount},
                {material->specularPower,material->sunSpecularPower,material->refractionMagnitude,b.alpha},
                {material->aboveWaterFogDistFar,material->underwaterFogDistFar,material->underwaterFogAmount,material->reflectionMagnitude}};
            for(const auto& v : {record.shallowFresnel,record.deepAlpha,record.reflectionAmount,record.parameters,record.fog})
                for(float x:v) if(!std::isfinite(x)) return previous;
            auto found=std::ranges::find(waterMaterials,record);
            if(found==waterMaterials.end()){
                if(waterMaterials.size()>=UINT32_MAX) throw std::runtime_error("Native water material index overflow");
                waterMaterial=static_cast<uint32_t>(waterMaterials.size());
                waterMaterials.push_back(record);
            } else waterMaterial=static_cast<uint32_t>(found-waterMaterials.begin());
        } catch(...) {
            active->failed=true;
            waterMaterial=0;
        }
        return previous;
    }

    NativeForward::Group& NativeForward::OpenGroup(bool linear, bool water)
    {
        auto& slot = *active;
        if (slot.groupOpen && slot.groups[slot.usedGroups - 1].linear == linear &&
            slot.groups[slot.usedGroups - 1].water==water)
            return slot.groups[slot.usedGroups - 1];
        if (slot.usedGroups == slot.groups.size())
            slot.groups.emplace_back();
        auto& group = slot.groups[slot.usedGroups];
        if(!group.radiance || !group.transmission || group.water!=water || (water && !group.waterIdentity)){
            group={};
            group.water=water;
            group.radiance=MakeCapture(slot.rasterWidth,slot.rasterHeight,water?"NativeWater::Surface":"NativeForward::Radiance",
                water?DXGI_FORMAT_R32G32_FLOAT:kFormat);
            group.transmission=MakeCapture(slot.rasterWidth,slot.rasterHeight,water?"NativeWater::Refraction":"NativeForward::Transmission");
            if(water) group.waterIdentity=MakeCapture(slot.rasterWidth,slot.rasterHeight,"NativeWater::Identity",DXGI_FORMAT_R32G32_UINT);
        }
        ++slot.usedGroups;
        group.linear = linear;
        if(water){
            backend.d3d11Context->ClearRenderTargetView(group.waterIdentity->rtv,kBlack);
            slot.hasWater=true;
        } else {
            backend.d3d11Context->ClearRenderTargetView(group.radiance->rtv, kBlack);
            backend.d3d11Context->ClearRenderTargetView(group.transmission->rtv, kUnit);
        }
        slot.groupOpen = true;
        return group;
    }

    NativeForward::BlendVariant& NativeForward::GetBlend(ID3D11BlendState* original)
    {
        if (auto it = blends.find(original); it != blends.end())
            return it->second;
        BlendVariant variant;
        if (original) variant.original.copy_from(original);
        D3D11_BLEND_DESC desc{};
        if (original) original->GetDesc(&desc);
        else {
            auto& rt = desc.RenderTarget[0];
            rt.SrcBlend = rt.SrcBlendAlpha = D3D11_BLEND_ONE;
            rt.DestBlend = rt.DestBlendAlpha = D3D11_BLEND_ZERO;
            rt.BlendOp = rt.BlendOpAlpha = D3D11_BLEND_OP_ADD;
            rt.RenderTargetWriteMask = D3D11_COLOR_WRITE_ENABLE_ALL;
        }
        const auto rt0 = desc.RenderTarget[0];
        bool logic = false;
        if (auto extended = variant.original.try_as<ID3D11BlendState1>()) {
            D3D11_BLEND_DESC1 extendedDesc{};
            extended->GetDesc1(&extendedDesc);
            for (const auto& rt : extendedDesc.RenderTarget) logic |= !!rt.LogicOpEnable;
        }
        variant.source = rt0.SrcBlend;
        variant.destination = rt0.DestBlend;
        variant.enabled = rt0.BlendEnable;
        variant.supported = !logic && (!rt0.BlendEnable ||
            (rt0.BlendOp == D3D11_BLEND_OP_ADD && IndependentFactor(rt0.DestBlend) &&
            (IndependentFactor(rt0.SrcBlend) || rt0.SrcBlend == D3D11_BLEND_DEST_COLOR || rt0.SrcBlend == D3D11_BLEND_INV_DEST_COLOR)));
        if (variant.supported) {
            if (!desc.IndependentBlendEnable)
                for (auto& rt : desc.RenderTarget) rt = rt0;
            desc.IndependentBlendEnable = TRUE;
            auto& rt = desc.RenderTarget[kTransmissionSlot];
            rt.BlendEnable = TRUE;
            rt.SrcBlend = D3D11_BLEND_ZERO;
            rt.DestBlend = D3D11_BLEND_SRC_COLOR;
            rt.BlendOp = D3D11_BLEND_OP_ADD;
            rt.SrcBlendAlpha = D3D11_BLEND_ZERO;
            rt.DestBlendAlpha = D3D11_BLEND_ONE;
            rt.BlendOpAlpha = D3D11_BLEND_OP_ADD;
            rt.RenderTargetWriteMask = rt0.RenderTargetWriteMask & (D3D11_COLOR_WRITE_ENABLE_RED | D3D11_COLOR_WRITE_ENABLE_GREEN | D3D11_COLOR_WRITE_ENABLE_BLUE);
            DX::ThrowIfFailed(backend.d3d11Device->CreateBlendState(&desc, variant.modified.put()));
        }
        return blends.emplace(original, std::move(variant)).first->second;
    }

    NativeForward::BlendVariant& NativeForward::GetWaterBlend(ID3D11BlendState* original)
    {
        auto& variant=GetBlend(original);
        if(variant.waterCapture) return variant;
        bool logic=false;
        if(auto extended=variant.original.try_as<ID3D11BlendState1>()){
            D3D11_BLEND_DESC1 extendedDesc{};
            extended->GetDesc1(&extendedDesc);
            for(const auto& rt:extendedDesc.RenderTarget) logic|=!!rt.LogicOpEnable;
        }
        if(!logic){
            D3D11_BLEND_DESC captureDesc{};
            if(original) original->GetDesc(&captureDesc);
            else {
                auto& rt=captureDesc.RenderTarget[0];
                rt.SrcBlend=rt.SrcBlendAlpha=D3D11_BLEND_ONE;
                rt.DestBlend=rt.DestBlendAlpha=D3D11_BLEND_ZERO;
                rt.BlendOp=rt.BlendOpAlpha=D3D11_BLEND_OP_ADD;
                rt.RenderTargetWriteMask=D3D11_COLOR_WRITE_ENABLE_ALL;
            }
            if(!captureDesc.IndependentBlendEnable)
                for(auto& rt:captureDesc.RenderTarget) rt=captureDesc.RenderTarget[0];
            captureDesc.IndependentBlendEnable=TRUE;
            for(UINT i : {0u,kTransmissionSlot,kWaterIdentitySlot}){
                auto& rt=captureDesc.RenderTarget[i];
                rt.BlendEnable=FALSE;
                rt.SrcBlend=rt.SrcBlendAlpha=D3D11_BLEND_ONE;
                rt.DestBlend=rt.DestBlendAlpha=D3D11_BLEND_ZERO;
                rt.BlendOp=rt.BlendOpAlpha=D3D11_BLEND_OP_ADD;
                rt.RenderTargetWriteMask=D3D11_COLOR_WRITE_ENABLE_ALL;
            }
            DX::ThrowIfFailed(backend.d3d11Device->CreateBlendState(&captureDesc,variant.waterCapture.put()));
        }
        return variant;
    }

    void NativeForward::BeginDraw(DrawScope& scope, ID3D11DeviceContext* context) noexcept
    {
        if (!active || active->failed || !mainBound || context != backend.d3d11Context.get() || !globals::state)
            return;
        auto* state = globals::state;
        if (state->frameCount != active->pluginFrame || state->IsWorldMap3DOpen() ||
            (state->permutationData.ExtraShaderDescriptor & static_cast<uint32_t>(State::ExtraShaderDescriptors::IsReflections)))
            return;
        using Type = RE::BSShader::Type;
        const auto type = state->currentShader ? state->currentShader->shaderType.get() : Type::None;
        const bool sky = !active->sealed && type == Type::Sky;
        if (!active->sealed && !sky && globals::deferred && globals::deferred->IsOpaqueInputPass())
            return; // Existing opaque pass owns these inputs.
        try {
            std::array<ID3D11RenderTargetView*, 8> views{};
            context->OMGetRenderTargets(static_cast<UINT>(views.size()), views.data(), scope.depth.put());
            for (size_t i = 0; i < views.size(); ++i) {
                scope.targets[i].attach(views[i]);
                if (views[i]) scope.count = static_cast<UINT>(i + 1);
            }
            if (views[0] != mainView)
                return;
            context->OMGetBlendState(scope.blend.put(), scope.factors, &scope.sampleMask);
            D3D11_BLEND_DESC original{};
            if (scope.blend) scope.blend->GetDesc(&original);
            else original.RenderTarget[0].RenderTargetWriteMask = D3D11_COLOR_WRITE_ENABLE_ALL;
            if (!(original.RenderTarget[0].RenderTargetWriteMask & 7u))
                return;
            winrt::com_ptr<ID3D11PixelShader> shader;
            context->PSGetShader(shader.put(), nullptr, nullptr);
            if (!shader) return;
            if (!active->sealed && !sky) {
                BoundaryAt(BoundaryKind::Unsupported);
                return;
            }
            if (sky) {
                if (!active->sky)
                    active->sky = MakeCapture(active->rasterWidth, active->rasterHeight, "NativeForward::Sky");
                if (!active->skyWritten) {
                    context->ClearRenderTargetView(active->sky->rtv, kBlack);
                    active->skyWritten = true;
                }
                views[0] = active->sky->rtv;
                // Never attach floating forward transmission to the integer MRT.
                views[kTransmissionSlot] = nullptr;
                scope.context = context;
                BindTargets(context, scope.count, views.data(), scope.depth.get());
                return;
            }
            if (type == Type::Water) {
                const uint32_t descriptor=state->modifiedPixelDescriptor;
                const uint32_t technique=(descriptor>>11u)&0xfu;
                if(!waterMaterial || technique>11u || technique==10u || views[kTransmissionSlot] || views[kWaterIdentitySlot] ||
                    !state->customPixelShader || shader.get()!=Util::AsReal(state->customPixelShader->shader)){
                    BoundaryAt(BoundaryKind::Water);
                    return;
                }
                std::array<ID3D11UnorderedAccessView*,8> waterUavs{};
                context->OMGetRenderTargetsAndUnorderedAccessViews(0,nullptr,nullptr,0,static_cast<UINT>(waterUavs.size()),waterUavs.data());
                bool hasUav=false;
                for(auto* uav:waterUavs) if(uav){hasUav=true;uav->Release();}
                if(hasUav){BoundaryAt(BoundaryKind::Water);return;}
                auto& blend=GetWaterBlend(scope.blend.get());
                if(!blend.waterCapture){BoundaryAt(BoundaryKind::Water);return;}
                const bool additive=technique>0u && technique<8u;
                // Native direct lighting owns point-light specular once on each base water receiver.
                // Additive engine passes are not independent surfaces.
                if(additive && (!active->hasWater || !active->waterLights)){
                    BoundaryAt(BoundaryKind::Water);return;
                }
                BlendConstants constants{waterMaterial,descriptor,additive?kWaterSuppressTag:kWaterCaptureTag,0,{0,0,0,0}};
                context->PSGetConstantBuffers(kBlendRegister,1,scope.constants.put());
                context->UpdateSubresource(blendCB.get(),0,nullptr,&constants,0,0);
                auto* cb=blendCB.get();
                scope.context=context;
                scope.changedBlend=true;
                context->PSSetConstantBuffers(kBlendRegister,1,&cb);
                if(additive){
                    views[0]=nullptr;
                    BindTargets(context,scope.count,views.data(),scope.depth.get());
                } else {
                    auto& group=OpenGroup(false,true);
                    views[0]=group.radiance->rtv;
                    views[kTransmissionSlot]=group.transmission->rtv;
                    views[kWaterIdentitySlot]=group.waterIdentity->rtv;
                    BindTargets(context,8,views.data(),scope.depth.get());
                    context->OMSetBlendState(blend.waterCapture.get(),scope.factors,scope.sampleMask);
                }
                return;
            }
            if (type == Type::Particle && globals::features::rainRefraction.loaded &&
                globals::features::rainRefraction.IsRefractiveRainPass()) {
                BoundaryAt(BoundaryKind::BackgroundSampling);
                return;
            }
            const bool supportedShader = type == Type::Lighting || type == Type::Effect || type == Type::Sky ||
                type == Type::Particle || type == Type::DistantTree || type == Type::BloodSplatter;
            const auto descriptor = state->modifiedPixelDescriptor;
            const bool inputOnly = (type == Type::Lighting && (descriptor & uint32_t(SIE::ShaderCache::LightingShaderFlags::Deferred))) ||
                (type == Type::Effect && (descriptor & uint32_t(SIE::ShaderCache::EffectShaderFlags::Deferred))) ||
                (type == Type::DistantTree && ((descriptor & uint32_t(SIE::ShaderCache::DistantTreeShaderFlags::Deferred)) || (descriptor & 1u)));
            if (!supportedShader || inputOnly || views[kTransmissionSlot] || !state->customPixelShader ||
                shader.get() != Util::AsReal(state->customPixelShader->shader)) {
                BoundaryAt(BoundaryKind::Unsupported);
                return;
            }
            // A newly bound MRT must not silently displace a pixel UAV.
            std::array<ID3D11UnorderedAccessView*, 8> uavs{};
            context->OMGetRenderTargetsAndUnorderedAccessViews(0, nullptr, nullptr, 0, static_cast<UINT>(uavs.size()), uavs.data());
            bool hasUAV = false;
            for (auto* uav : uavs) if (uav) { hasUAV = true; uav->Release(); }
            if (hasUAV) {
                BoundaryAt(BoundaryKind::Unsupported);
                return;
            }
            auto& blend = GetBlend(scope.blend.get());
            if (!blend.supported) {
                BoundaryAt(BoundaryKind::Unsupported);
                return;
            }
            const bool groupLinear = active->linearLighting &&
                !(state->permutationData.ExtraShaderDescriptor & static_cast<uint32_t>(State::ExtraShaderDescriptors::GammaRenderTarget));
            auto& group = OpenGroup(groupLinear);
            BlendConstants constants{ blend.source, blend.destination, blend.enabled, 0,
                { scope.factors[0], scope.factors[1], scope.factors[2], scope.factors[3] } };
            context->PSGetConstantBuffers(kBlendRegister, 1, scope.constants.put());
            context->UpdateSubresource(blendCB.get(), 0, nullptr, &constants, 0, 0);
            auto* cb = blendCB.get();
            views[0] = group.radiance->rtv;
            views[kTransmissionSlot] = group.transmission->rtv;
            scope.context = context;
            scope.changedBlend = true;
            BindTargets(context, std::max(scope.count, kTransmissionSlot + 1), views.data(), scope.depth.get());
            context->OMSetBlendState(blend.modified.get(), scope.factors, scope.sampleMask);
            context->PSSetConstantBuffers(kBlendRegister, 1, &cb);
        } catch (...) {
            active->failed = true;
            if (!std::exchange(loggedFailure, true))
                logger::warn("[NativeForward] Draw acquisition: {}", Util::DescribeCurrentD3DException());
        }
    }

    void NativeForward::SignalCapture(Slot& slot)
    {
        const auto value = slot.fence.Next();
        DX::ThrowIfFailed(backend.d3d11Context->Signal(slot.fence.fence11.get(), value));
        slot.lastUse = value;
        backend.d3d11Context->Flush();
    }

    void NativeForward::Abort()
    {
        if (active && active->lastUse == UINT64_MAX) {
            try { SignalCapture(*active); } catch (...) {}
        }
        active.reset();
        mainView = nullptr;
        mainBound = false;
    }

    void NativeForward::RecordComposite(Slot& slot)
    {
        CS_GPU_PASS("NativeComposite::OrderedForward");
        auto* device = backend.d3d12Device.get();
        const auto width = slot.opaque->width, height = slot.opaque->height;
        if (!width || !height || width > slot.rasterWidth || height > slot.rasterHeight ||
            !slot.raster || !slot.raster->depth || slot.raster->width < width || slot.raster->height < height)
            throw std::runtime_error("Native forward opaque extent mismatch");
        auto desc = slot.output ? slot.output->GetDesc() : D3D12_RESOURCE_DESC{};
        if (!slot.output || desc.Width != width || desc.Height != height) {
            slot.output = nullptr;
            const auto allocation = CD3DX12_RESOURCE_DESC::Tex2D(kFormat, width, height, 1, 1, 1, 0, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS);
            const auto bytes = device->GetResourceAllocationInfo(0, 1, &allocation).SizeInBytes;
            if (!bytes || bytes == UINT64_MAX || bytes > budget.Query(device, 0).effectiveBytes)
                throw std::runtime_error("Native forward output exceeds local budget");
            const CD3DX12_HEAP_PROPERTIES properties(D3D12_HEAP_TYPE_DEFAULT);
            DX::ThrowIfFailed(device->CreateCommittedResource(&properties, D3D12_HEAP_FLAG_NONE, &allocation,
                D3D12_RESOURCE_STATE_COMMON, nullptr, IID_PPV_ARGS(slot.output.put())));
            slot.output->SetName(L"NativeComposite::WorldColor");
        }
        if(slot.hasWater){
            slot.waterReflection=globals::features::nativeCubemaps.GetWaterReflection(slot.engineFrame,slot.pluginFrame);
            if(slot.waterReflection && slot.waterReflection->queue.get()!=backend.commandQueue.get()) slot.waterReflection.reset();
            auto environment=globals::features::nativeCubemaps.Get();
            if(environment && environment->stamp.scope==slot.opaque->input->material->scope &&
                environment->producerFence && MaterialFrameContract::ValidProducerSignal(environment->producerValue,environment->producerFence->GetCompletedValue())){
                auto cube=environment->reflection ? environment->reflection : environment->base;
                if(cube && cube->resource && cube->IsReadyFor(environment->stamp)){
                    slot.waterCube=std::move(cube);
                    slot.waterEnvironment=std::move(environment);
                }
            }
            // A water miss requires an actual native environment source, never the engine scene color.
            if(!slot.waterCube && !slot.waterReflection)
                throw std::runtime_error("Native water reflection/environment unavailable");
            auto prefixDesc=slot.waterPrefix?slot.waterPrefix->GetDesc():D3D12_RESOURCE_DESC{};
            if(!slot.waterPrefix || prefixDesc.Width!=width || prefixDesc.Height!=height){
                slot.waterPrefix=nullptr;
                const auto allocation=CD3DX12_RESOURCE_DESC::Tex2D(kFormat,width,height,1,1,1,0,D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS);
                const auto bytes=device->GetResourceAllocationInfo(0,1,&allocation).SizeInBytes;
                if(!bytes || bytes==UINT64_MAX || bytes>budget.Query(device,0).effectiveBytes)
                    throw std::runtime_error("Native water prefix exceeds local budget");
                const CD3DX12_HEAP_PROPERTIES heap(D3D12_HEAP_TYPE_DEFAULT);
                DX::ThrowIfFailed(device->CreateCommittedResource(&heap,D3D12_HEAP_FLAG_NONE,&allocation,
                    D3D12_RESOURCE_STATE_COMMON,nullptr,IID_PPV_ARGS(slot.waterPrefix.put())));
                slot.waterPrefix->SetName(L"NativeWater::OrderedBackground");
            }
        }
        const size_t countMaterials=slot.hasWater?waterMaterials.size():1;
        if(!slot.waterMaterialBuffer || slot.waterMaterialBuffer->GetDesc().Width<countMaterials*sizeof(WaterMaterial)){
            const auto allocation=CD3DX12_RESOURCE_DESC::Buffer(countMaterials*sizeof(WaterMaterial));
            const CD3DX12_HEAP_PROPERTIES heap(D3D12_HEAP_TYPE_UPLOAD);
            winrt::com_ptr<ID3D12Resource> resource;
            DX::ThrowIfFailed(device->CreateCommittedResource(&heap,D3D12_HEAP_FLAG_NONE,&allocation,
                D3D12_RESOURCE_STATE_GENERIC_READ,nullptr,IID_PPV_ARGS(resource.put())));
            slot.waterMaterialBuffer=std::move(resource);
            slot.waterMaterialCount=0;
        }
        if(slot.waterMaterialCount<countMaterials){
            const size_t beginByteOffset=slot.waterMaterialCount*sizeof(WaterMaterial), endByteOffset=countMaterials*sizeof(WaterMaterial);
            const D3D12_RANGE noRead{};
            void* mapped=nullptr;
            DX::ThrowIfFailed(slot.waterMaterialBuffer->Map(0,&noRead,&mapped));
            std::memcpy(static_cast<char*>(mapped)+beginByteOffset,waterMaterials.data()+slot.waterMaterialCount,endByteOffset-beginByteOffset);
            const D3D12_RANGE written{beginByteOffset,endByteOffset};
            slot.waterMaterialBuffer->Unmap(0,&written);
            slot.waterMaterialCount=countMaterials;
        }
        constexpr UINT descriptorsPerPass = 8;
        const size_t passes = slot.usedGroups + 2;
        if (passes > UINT_MAX / descriptorsPerPass)
            throw std::runtime_error("Native forward descriptor count overflow");
        const auto count = static_cast<UINT>(passes * descriptorsPerPass);
        if (!slot.descriptors || slot.descriptors->GetDesc().NumDescriptors < count) {
            slot.descriptors = nullptr;
            const D3D12_DESCRIPTOR_HEAP_DESC heap{ D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, count, D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE, 0 };
            DX::ThrowIfFailed(device->CreateDescriptorHeap(&heap, IID_PPV_ARGS(slot.descriptors.put())));
        }
        if (!slot.allocator)
            DX::ThrowIfFailed(device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(slot.allocator.put())));
        else
            DX::ThrowIfFailed(slot.allocator->Reset());
        if (!slot.commands)
            DX::ThrowIfFailed(device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, slot.allocator.get(), pipeline.get(), IID_PPV_ARGS(slot.commands.put())));
        else
            DX::ThrowIfFailed(slot.commands->Reset(slot.allocator.get(), pipeline.get()));
        auto* cmd = slot.commands.get();
        ID3D12DescriptorHeap* heaps[]{ slot.descriptors.get() };
        cmd->SetDescriptorHeaps(1, heaps);
        cmd->SetComputeRootSignature(root.get());
        cmd->SetPipelineState(pipeline.get());
        const auto step = device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
        auto cpu = slot.descriptors->GetCPUDescriptorHandleForHeapStart();
        auto gpu = slot.descriptors->GetGPUDescriptorHandleForHeapStart();
        auto outputBarrier = CD3DX12_RESOURCE_BARRIER::Transition(slot.output.get(), D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
        cmd->ResourceBarrier(1, &outputBarrier);
        cmd->SetComputeRootShaderResourceView(2,slot.waterMaterialBuffer->GetGPUVirtualAddress());
        cmd->SetComputeRootShaderResourceView(3,slot.waterLights?slot.waterLights->lights->GetGPUVirtualAddress():slot.waterMaterialBuffer->GetGPUVirtualAddress());
        const auto utility=globals::features::csUtility.GetCommonBufferData();
        auto dispatch = [&](uint32_t mode, bool linear, const std::array<ID3D12Resource*, 7>& inputs) {
            std::array<D3D12_RESOURCE_BARRIER, 7> barriers{};
            UINT num = 0;
            for (UINT i = 0; i < inputs.size(); ++i) {
                D3D12_SHADER_RESOURCE_VIEW_DESC srv{};
                srv.Format = i == 1 ? DXGI_FORMAT_R32_FLOAT : i==4 ? DXGI_FORMAT_R32G32_UINT :
                    i==2 && mode==3 ? DXGI_FORMAT_R32G32_FLOAT : i==6 && slot.waterCube ? slot.waterCube->format : kFormat;
                srv.ViewDimension = i==6?D3D12_SRV_DIMENSION_TEXTURECUBE:D3D12_SRV_DIMENSION_TEXTURE2D;
                srv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
                if(i==6) srv.TextureCube.MipLevels=slot.waterCube?slot.waterCube->mipCount:1;
                else srv.Texture2D.MipLevels = 1;
                device->CreateShaderResourceView(inputs[i], &srv, { cpu.ptr + SIZE_T(i) * step });
                if (inputs[i])
                    barriers[num++] = CD3DX12_RESOURCE_BARRIER::Transition(inputs[i], D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
            }
            D3D12_UNORDERED_ACCESS_VIEW_DESC uav{};
            uav.Format = kFormat;
            uav.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D;
            device->CreateUnorderedAccessView(slot.output.get(), nullptr, &uav, { cpu.ptr + 7ull * step });
            if (num) cmd->ResourceBarrier(num, barriers.data());
            struct Constants{
                uint32_t base[8],water[4];
                Matrix inverseViewProjection;
                float4 position,sunDirection,sunRadiance,settings,settings2;
            };
            static_assert(sizeof(Constants)==48*sizeof(uint32_t));
            const Constants constants{
                {width,height,mode,slot.reverseDepth,slot.linearLighting,slot.aces,linear,slot.skyWritten},
                {uint32_t(countMaterials),slot.waterLights?slot.waterLights->lightCount:0u,
                    slot.waterReflection?uint32_t(slot.waterReflection->encoding)+1u:0u,
                    slot.waterCube?uint32_t(slot.waterEnvironment->stamp.encoding)+1u:0u},
                slot.world->camera.CameraViewProjInverse,slot.world->camera.CameraPosAdjust,
                slot.waterLights?slot.waterLights->directional.direction:float4{},
                slot.waterLights?slot.waterLights->directional.radiance:float4{},
                {utility.waterBrightness,utility.waterReflectionAmount,utility.waterFresnelMin,utility.waterFresnelMax},
                {utility.waterMuddiness,utility.waterGammaOffset,utility.waterSaturation,utility.waterSunSpecularMultiplier}};
            cmd->SetComputeRootDescriptorTable(0, gpu);
            cmd->SetComputeRoot32BitConstants(1, 48, &constants, 0);
            cmd->Dispatch((width + 7) / 8, (height + 7) / 8, 1);
            const auto ordered = CD3DX12_RESOURCE_BARRIER::UAV(slot.output.get());
            cmd->ResourceBarrier(1, &ordered);
            for (UINT i = 0; i < num; ++i)
                std::swap(barriers[i].Transition.StateBefore, barriers[i].Transition.StateAfter);
            if (num) cmd->ResourceBarrier(num, barriers.data());
            cpu.ptr += descriptorsPerPass * step;
            gpu.ptr += descriptorsPerPass * step;
        };
        dispatch(0, false, { slot.opaque->color.get(), slot.raster->depth->resource.get(), slot.skyWritten ? slot.sky->resource.get() : nullptr, nullptr });
        for (size_t i = 0; i < slot.usedGroups; ++i) {
            const auto& group = slot.groups[i];
            if(!group.water){
                dispatch(1, group.linear, { nullptr, nullptr, group.radiance->resource.get(), group.transmission->resource.get() });
                continue;
            }
            // Ping-pong across a spatial boundary: the old output is immutable
            // while the new output receives all pixels. No full-image copy pass.
            D3D12_RESOURCE_BARRIER waterBarriers[]{
                CD3DX12_RESOURCE_BARRIER::Transition(slot.output.get(),D3D12_RESOURCE_STATE_UNORDERED_ACCESS,D3D12_RESOURCE_STATE_COMMON),
                CD3DX12_RESOURCE_BARRIER::Transition(slot.waterPrefix.get(),D3D12_RESOURCE_STATE_COMMON,D3D12_RESOURCE_STATE_UNORDERED_ACCESS)};
            cmd->ResourceBarrier(2,waterBarriers);
            std::swap(slot.output,slot.waterPrefix);
            dispatch(3,false,{slot.waterPrefix.get(),slot.raster->depth->resource.get(),group.radiance->resource.get(),
                group.transmission->resource.get(),group.waterIdentity->resource.get(),
                slot.waterReflection?slot.waterReflection->color.get():nullptr,slot.waterCube?slot.waterCube->resource.get():nullptr});
        }
        dispatch(2, false, {});
        const auto finalBarrier=CD3DX12_RESOURCE_BARRIER::Transition(slot.output.get(),D3D12_RESOURCE_STATE_UNORDERED_ACCESS,D3D12_RESOURCE_STATE_COMMON);
        cmd->ResourceBarrier(1,&finalBarrier);
        DX::ThrowIfFailed(cmd->Close());
        DX::ThrowIfFailed(backend.commandQueue->Wait(slot.fence.fence12.get(), slot.lastUse));
        DX::ThrowIfFailed(backend.commandQueue->Wait(slot.opaque->readyFence.get(), slot.opaque->readyValue));
        DX::ThrowIfFailed(backend.commandQueue->Wait(slot.raster->readyFence.get(), slot.raster->readyValue));
        if(slot.waterLights) DX::ThrowIfFailed(backend.commandQueue->Wait(slot.waterLights->readyFence.get(),slot.waterLights->readyValue));
        if(slot.waterReflection) DX::ThrowIfFailed(backend.commandQueue->Wait(slot.waterReflection->readyFence.get(),slot.waterReflection->readyValue));
        if(slot.waterEnvironment) DX::ThrowIfFailed(backend.commandQueue->Wait(slot.waterEnvironment->producerFence.get(),slot.waterEnvironment->producerValue));
        if(slot.waterCube && slot.waterCube->readyFence)
            DX::ThrowIfFailed(backend.commandQueue->Wait(slot.waterCube->readyFence.get(),slot.waterCube->readyValue));
        ID3D12CommandList* lists[]{ cmd };
        slot.lastUse = UINT64_MAX;
        backend.commandQueue->ExecuteCommandLists(1, lists);
        const auto done = slot.fence.Next();
        if (FAILED(backend.commandQueue->Signal(slot.fence.fence12.get(), done))) {
            const auto rescue = slot.fence.Next();
            if (SUCCEEDED(backend.commandQueue->Signal(slot.fence.fence12.get(), rescue))) slot.lastUse = rescue;
            throw std::runtime_error("Native forward submission fence failed");
        }
        slot.lastUse = done;
        slot.frame = std::make_shared<Frame>(Frame{ slot.output, slot.fence.fence12, done, slot.pluginFrame, width, height,
            !slot.failed && slot.boundaries.empty(), slot.boundaries.size() });
    }

    std::shared_ptr<const NativeForward::Frame> NativeForward::Finish()
    {
        if (!active) return {};
        auto slot = std::move(active);
        mainView = nullptr;
        mainBound = false;
        try {
            SignalCapture(*slot);
            // Unused captures belong to an already retired generation.
            // Do not retain peak water/forward group counts in dry or simpler cells.
            slot->groups.resize(slot->usedGroups);
            if(!slot->hasWater) slot->waterPrefix=nullptr;
            // A missing independent contribution must not invalidate native opaque color.
            // Keep the missing coverage explicit; never substitute engine scene color.
            if (!slot->sealed || !slot->opaque || !slot->raster || !slot->world) {
                if (slot->pluginFrame % 120u == 0u)
                    logger::info("[NativeForward] frame={} rejected: sealed={} opaque={} raster={} world={}",
                        slot->pluginFrame, slot->sealed, bool(slot->opaque), bool(slot->raster), bool(slot->world));
                // No native commands reference the opaque chain in this case.
                slot->opaque.reset();
                slot->raster.reset();
                slot->world.reset();
                slot->waterLights.reset();
                return {};
            }
            RecordComposite(*slot);
            if (!slot->frame->forwardComplete && slot->pluginFrame % 120u == 0u)
                logger::warn("[NativeForward] frame={} published with missing forward contributions: groups={} unresolved boundaries={} acquisition failed={}",
                    slot->pluginFrame, slot->usedGroups, slot->boundaries.size(), slot->failed);
            loggedFailure = false;
            return slot->frame;
        } catch (...) {
            if (!std::exchange(loggedFailure, true))
                logger::warn("[NativeForward] Composition: {}", Util::DescribeCurrentD3DException());
            return {};
        }
    }

    bool NativeForward::Retain(const std::shared_ptr<const Frame>& frame, ID3D12Fence* fence, uint64_t value)
    {
        if (!frame || !fence || !value) return false;
        for (auto& slot : slots) if (slot && slot->frame == frame) {
            winrt::com_ptr<ID3D12Fence> consumer;
            consumer.copy_from(fence);
            slot->consumers.emplace_back(std::move(consumer), value);
            return true;
        }
        return false;
    }
}
