#include "NativeWaterSSR.h"
#include "NativeCubemapPolicy.h"
#include "Features/DX12/DX12FullNativeFinalColor.h"
#include "Features/DX12/DX12NativeScene.h"
#include <cstring>
#include "Features/DX12/DX12GpuRetirement.h"
#include "Globals.h"
#include "GpuPass.h"
#include "Utils/D3D.h"
#include "Utils/FileSystem.h"
#include <algorithm>
#include <cmath>
#include <directx/d3dx12.h>
#include <stdexcept>

using namespace DX12Native;
namespace
{
    constexpr UINT kGroup=8;
    struct Constants {
        Matrix projection,inverseProjection,inverseView,view;
        float4 positionAdjust;
        uint32_t width,height,outputWidth,outputHeight;
        uint32_t sky,encoding,quality,frame;
        uint32_t instanceCount,characterEnabled,hasOpaqueColor,waterSceneFlags;
        float emitterRadius;
        uint32_t staticEnabled,traceReflections,padding;
        float4 secondarySunDirection,secondarySunRadiance;
        uint32_t secondaryLightCount,secondaryFoliage,secondaryMaterialControls,secondaryProjectionRows;
        uint32_t characterVertices,characterTriangles,characterParts,characterMovers;
        NativePBR::FresnelPolicy fresnel;
    };
    static_assert(offsetof(Constants,fresnel)==400);
    static_assert(sizeof(Constants)==432);
    constexpr UINT kTextureOffset=6;
    constexpr UINT kProjectionOffset=kTextureOffset+NativePBR::kGpuTextureDescriptorCapacity;
    constexpr UINT kCharacterTextureOffset=kProjectionOffset+1+kProjectedTextureCapacity;
    constexpr UINT kAccelerationOffset=kCharacterTextureOffset+NativePBR::kGpuTextureDescriptorCapacity;
    void Transition(ID3D12GraphicsCommandList* cmd, ID3D12Resource* resource, D3D12_RESOURCE_STATES from, D3D12_RESOURCE_STATES to)
    {
        const auto barrier=CD3DX12_RESOURCE_BARRIER::Transition(resource,from,to);
        cmd->ResourceBarrier(1,&barrier);
    }
}

struct NativeCubemaps::WaterSSR::Slot
{
    // Native reflection and reconstruction never return to DX11.
    winrt::com_ptr<ID3D12Resource> result,transmission,distance;
    ReflectionFrame reflection;
    winrt::com_ptr<ID3D12Resource> constants;
    std::shared_ptr<const NativeScreenProbe::MaterialFrame> material;
    std::shared_ptr<const DirectLightingFrame> direct;
    std::shared_ptr<const FullNativeFinalColorFrame> native;
    std::shared_ptr<const TopLevel> waterScene;
    winrt::com_ptr<ID3D12DescriptorHeap> descriptors;
    winrt::com_ptr<ID3D12CommandAllocator> allocator;
    winrt::com_ptr<ID3D12GraphicsCommandList> commands;
    winrt::com_ptr<ID3D12RootSignature> root;
    winrt::com_ptr<ID3D12PipelineState> pipeline;
    std::shared_ptr<const EnvironmentFrame> environment;
    uint32_t width=0,height=0,outWidth=0,outHeight=0;
    uint64_t ready=0,bytes=0;
};

NativeCubemaps::WaterSSR::~WaterSSR()
{
    latest.reset();
    for(auto& slot:slots) if(slot) {
        std::vector<FenceDependency> dependencies{FencePoint(outputFence.get(),slot->ready)};
        RetireAfterFences(std::move(slot),owner.d3d12Device,std::move(dependencies));
    }
}

void NativeCubemaps::WaterSSR::Initialize(const GraphicsBackend& backend)
{
    if (pipeline) {
        if(owner.d3d12Device.get()!=backend.d3d12Device.get() || owner.commandQueue.get()!=backend.commandQueue.get())
            throw std::runtime_error("Native water SSR backend changed");
        return;
    }
    auto* device=backend.d3d12Device.get();
    CD3DX12_DESCRIPTOR_RANGE ranges[5];
    ranges[0].Init(D3D12_DESCRIPTOR_RANGE_TYPE_SRV,3,2,0,0);
    ranges[1].Init(D3D12_DESCRIPTOR_RANGE_TYPE_UAV,3,0,0,3);
    ranges[2].Init(D3D12_DESCRIPTOR_RANGE_TYPE_SRV,NativePBR::kGpuTextureDescriptorCapacity,9,0,kTextureOffset);
    ranges[3].Init(D3D12_DESCRIPTOR_RANGE_TYPE_SRV,1+kProjectedTextureCapacity,530,0,kProjectionOffset);
    ranges[4].Init(D3D12_DESCRIPTOR_RANGE_TYPE_SRV,NativePBR::kGpuTextureDescriptorCapacity,4,1,kCharacterTextureOffset);
    CD3DX12_DESCRIPTOR_RANGE accelerationRanges[3];
    accelerationRanges[0].Init(D3D12_DESCRIPTOR_RANGE_TYPE_SRV,1,5);
    accelerationRanges[1].Init(D3D12_DESCRIPTOR_RANGE_TYPE_SRV,1,521);
    accelerationRanges[2].Init(D3D12_DESCRIPTOR_RANGE_TYPE_SRV,1,0,3);
    CD3DX12_ROOT_PARAMETER params[19];
    params[0].InitAsDescriptorTable(5,ranges);
    params[1].InitAsConstantBufferView(0);
    params[2].InitAsConstants(1,1);
    params[3].InitAsDescriptorTable(1,&accelerationRanges[0]);
    for(UINT i=1;i<4;++i)params[3+i].InitAsShaderResourceView(5+i);
    params[7].InitAsDescriptorTable(1,&accelerationRanges[1]);
    params[8].InitAsShaderResourceView(528);
    params[9].InitAsShaderResourceView(529);
    for(UINT i=0;i<4;++i)params[10+i].InitAsShaderResourceView(i,1);
    params[14].InitAsShaderResourceView(516,1);
    params[15].InitAsShaderResourceView(517,1);
    params[16].InitAsShaderResourceView(518,1);
    params[17].InitAsConstants(3,1,1);
    params[18].InitAsDescriptorTable(1,&accelerationRanges[2]);
    std::array<CD3DX12_STATIC_SAMPLER_DESC,4> samplers;
    for(UINT i=0;i<samplers.size();++i)
        samplers[i]=CD3DX12_STATIC_SAMPLER_DESC(i,D3D12_FILTER_MIN_MAG_MIP_LINEAR,
            (i&2)?D3D12_TEXTURE_ADDRESS_MODE_WRAP:D3D12_TEXTURE_ADDRESS_MODE_CLAMP,
            (i&1)?D3D12_TEXTURE_ADDRESS_MODE_WRAP:D3D12_TEXTURE_ADDRESS_MODE_CLAMP,D3D12_TEXTURE_ADDRESS_MODE_CLAMP);
    const CD3DX12_ROOT_SIGNATURE_DESC signature(UINT(std::size(params)),params,UINT(samplers.size()),samplers.data());
    winrt::com_ptr<ID3DBlob> blob,errors;
    winrt::com_ptr<ID3D12RootSignature> nextRoot;
    winrt::com_ptr<ID3D12PipelineState> nextPipeline;
    DX::ThrowIfFailed(D3D12SerializeRootSignature(&signature,D3D_ROOT_SIGNATURE_VERSION_1,blob.put(),errors.put()));
    DX::ThrowIfFailed(device->CreateRootSignature(0,blob->GetBufferPointer(),blob->GetBufferSize(),IID_PPV_ARGS(nextRoot.put())));
    const auto base=Util::PathHelpers::GetShadersPath();
    const auto shader=Util::FileHelpers::ReadBoundedBinary(base/"NativeComposite"/"NativeWaterSSR.dxil",16*VideoMemoryBudget::kMiB);
    D3D12_COMPUTE_PIPELINE_STATE_DESC pso{};
    pso.pRootSignature=nextRoot.get();pso.CS={shader.data(),shader.size()};
    DX::ThrowIfFailed(device->CreateComputePipelineState(&pso,IID_PPV_ARGS(nextPipeline.put())));
    winrt::com_ptr<ID3D12Fence> out;
    DX::ThrowIfFailed(device->CreateFence(0,D3D12_FENCE_FLAG_NONE,IID_PPV_ARGS(out.put())));
    owner=backend;root=std::move(nextRoot);pipeline=std::move(nextPipeline);
    outputFence=std::move(out);
}

void NativeCubemaps::WaterSSR::Poll()
{
    for(auto& slot:slots) if(slot && GpuFenceRetired(outputFence.get(),slot->ready)) { slot->environment.reset(); slot->native.reset(); slot->direct.reset(); slot->material.reset(); slot->waterScene.reset(); }
}

void NativeCubemaps::WaterSSR::Draw(const GraphicsBackend& backend,const NativeWorldFrame& world,std::shared_ptr<const EnvironmentFrame> environment,
    std::shared_ptr<const DirectLightingFrame> direct,std::shared_ptr<const FullNativeFinalColorFrame> native,EnvironmentEncoding encoding,bool skyVisible,bool traceReflections,uint32_t quality,float emitterRadius)
{
    using namespace MaterialFrameContract;
    if (!GraphicsBackend::CheckNativeDeviceHealth(backend.d3d12Device.get(), backend.d3d11Device.get())) return;
    if (!native || world.width<2 || world.height<2) return;
    if(!direct || direct->frame!=world.engineFrame || direct->width!=world.width || direct->height!=world.height ||
        direct->quality!=SanitizeNativeQuality(quality) || !direct->material || !direct->lights || direct->lightCount>DX12::kMaxPreparedLights ||
        !direct->material->IsCoherent(world.engineFrame,world.width,world.height) || !direct->readyFence ||
        !ValidProducerSignal(direct->readyValue,direct->readyFence->GetCompletedValue())) direct.reset();
    // Environment-only reflection does not require a direct lighting publication.
    auto materialInput=direct?direct->material:globals::features::dx12NativeScene.GetFullNativeMaterial(world.engineFrame);
    if(!materialInput || !materialInput->IsCoherent(world.engineFrame,world.width,world.height)){
        ++rejected;++missingMaterial;return;
    }
    const auto& material=*materialInput;
    const auto waterScene=globals::features::dx12NativeScene.GetPublishedWaterScene(material.scope);
    if(!waterScene)return;
    const auto stamp=RasterIdentityStamp{world.engineFrame,material.scope,material.geometryRevision,material.materialRevision};
    if (native && (native->frame != world.engineFrame || native->width != world.width ||
        native->height != world.height || !native->color || !native->readyFence ||
        !ValidProducerSignal(native->readyValue,native->readyFence->GetCompletedValue())))
        native.reset();
    const auto characters=direct && direct->characters && direct->characters->Submitted(world.engineFrame,material.scope)
        ? direct->characters : nullptr;
    // Coherent primary materials do not imply secondary geometry availability.
    // Ray-hit lighting needs the current native light inventory; cube misses do not.
    const auto* scene=direct && material.HasSecondaryGeometry()?material.scene.get():nullptr;
    const auto* evaluation=scene?scene->materialEvaluation.get():nullptr;
    if(!scene)++missingStatic;
    if(!characters)++missingCharacters;
    if(!direct)++missingDirect;
    quality=SanitizeNativeQuality(quality);
    CS_GPU_PASS("NativeCubemaps::WaterSSR");
    const uint32_t ow=world.width,oh=world.height;
    emitterRadius=std::isfinite(emitterRadius)?std::clamp(emitterRadius,0.0f,1.0f):0.0f;
    std::shared_ptr<Slot>* selected=nullptr;
    try {
        Initialize(backend);
        Poll();
        auto* device=owner.d3d12Device.get();
        if(outputFence->GetCompletedValue()==UINT64_MAX) throw std::runtime_error("Water SSR device removed");
        for(auto& slot:slots) if(!slot || (slot.use_count()==1 && GpuFenceRetired(outputFence.get(),slot->ready))) {
            selected=&slot;
            if(slot && slot->width==world.width&&slot->height==world.height&&slot->outWidth==ow&&slot->outHeight==oh) break;
        }
        if(!selected){++rejected;return;}
        auto& slot=*selected;
        if(!slot||slot->width!=world.width||slot->height!=world.height||slot->outWidth!=ow||slot->outHeight!=oh){
            const auto alloc=[&](DXGI_FORMAT fmt,uint32_t w,uint32_t h){
                const auto desc=CD3DX12_RESOURCE_DESC::Tex2D(fmt,w,h,1,1,1,0,D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS);
                return device->GetResourceAllocationInfo(0,1,&desc).SizeInBytes;
            };
            const auto c=alloc(DXGI_FORMAT_R16G16B16A16_FLOAT,ow,oh);
            const auto t=alloc(DXGI_FORMAT_R16G16B16A16_FLOAT,ow,oh);
            const auto d=alloc(DXGI_FORMAT_R32_FLOAT,ow,oh);
            if(c==UINT64_MAX||t==UINT64_MAX||d==UINT64_MAX||c>UINT64_MAX-t||c+t>UINT64_MAX-d)
                throw std::runtime_error("Water SSR allocation unsupported");
            uint64_t tracked=0;for(const auto& old:slots)if(old)tracked+=old->bytes;
            const auto allowance=budget.Query(device,tracked).effectiveBytes;
            if(c+t+d>allowance||tracked>allowance-(c+t+d))throw std::runtime_error("Water SSR deferred by DXGI budget");
            auto next=std::make_shared<Slot>();
            const auto sparseDesc=CD3DX12_RESOURCE_DESC::Tex2D(DXGI_FORMAT_R16G16B16A16_FLOAT,ow,oh,1,1,1,0,D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS);
            const CD3DX12_HEAP_PROPERTIES sparseHeap(D3D12_HEAP_TYPE_DEFAULT);
            DX::ThrowIfFailed(device->CreateCommittedResource(&sparseHeap,D3D12_HEAP_FLAG_NONE,&sparseDesc,
                D3D12_RESOURCE_STATE_COMMON,nullptr,IID_PPV_ARGS(next->result.put())));
            next->result->SetName(L"NativeWaterSSR::Result");
            DX::ThrowIfFailed(device->CreateCommittedResource(&sparseHeap,D3D12_HEAP_FLAG_NONE,&sparseDesc,
                D3D12_RESOURCE_STATE_COMMON,nullptr,IID_PPV_ARGS(next->transmission.put())));
            next->transmission->SetName(L"NativeWater::RefractedRadiance");
            const auto distanceDesc=CD3DX12_RESOURCE_DESC::Tex2D(DXGI_FORMAT_R32_FLOAT,ow,oh,1,1,1,0,D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS);
            DX::ThrowIfFailed(device->CreateCommittedResource(&sparseHeap,D3D12_HEAP_FLAG_NONE,&distanceDesc,
                D3D12_RESOURCE_STATE_COMMON,nullptr,IID_PPV_ARGS(next->distance.put())));
            next->distance->SetName(L"NativeWater::HitDistance");
            next->constants=NativeMaterialEvaluation::Buffer(device,512,D3D12_HEAP_TYPE_UPLOAD,D3D12_RESOURCE_STATE_GENERIC_READ);
            next->width=world.width;next->height=world.height;next->outWidth=ow;next->outHeight=oh;next->bytes=c+t+d;
            const D3D12_DESCRIPTOR_HEAP_DESC hd{D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV,kAccelerationOffset+3,D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE,0};
            DX::ThrowIfFailed(device->CreateDescriptorHeap(&hd,IID_PPV_ARGS(next->descriptors.put())));
            DX::ThrowIfFailed(device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT,IID_PPV_ARGS(next->allocator.put())));
            DX::ThrowIfFailed(device->CreateCommandList(0,D3D12_COMMAND_LIST_TYPE_DIRECT,next->allocator.get(),pipeline.get(),IID_PPV_ARGS(next->commands.put())));
            DX::ThrowIfFailed(next->commands->Close());
            next->root=root;next->pipeline=pipeline;slot=std::move(next);
        }
        slot->ready=0;
        slot->reflection={};
        slot->environment.reset();slot->material=materialInput;slot->direct=direct;slot->native=native;slot->waterScene=waterScene;
        const auto fallbackCube=environment ? (skyVisible && environment->reflection ? environment->reflection : environment->base) : nullptr;
        if(environment&&fallbackCube&&environment->stamp.scope==material.scope&&environment->stamp.encoding==encoding&&
            fallbackCube->IsReadyFor(environment->stamp)&&
            Policy::PublicationFresh(true,fallbackCube->stamp.engineFrame,world.engineFrame)&&
            environment->producerFence&&MaterialFrameContract::ValidProducerSignal(environment->producerValue,environment->producerFence->GetCompletedValue()))
            slot->environment=std::move(environment);
        DX::ThrowIfFailed(slot->allocator->Reset());
        DX::ThrowIfFailed(slot->commands->Reset(slot->allocator.get(),pipeline.get()));
        auto* cmd=slot->commands.get();
        const auto step=device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
        const auto cpu=slot->descriptors->GetCPUDescriptorHandleForHeapStart();
        auto view=[&](ID3D12Resource* resource,DXGI_FORMAT fmt,UINT index){
            D3D12_SHADER_RESOURCE_VIEW_DESC d{};d.Format=fmt;d.ViewDimension=D3D12_SRV_DIMENSION_TEXTURE2D;d.Shader4ComponentMapping=D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;d.Texture2D.MipLevels=1;
            device->CreateShaderResourceView(resource,&d,{cpu.ptr+SIZE_T(index)*step});
        };
        const auto sky=slot->environment?fallbackCube:nullptr;
        if(!sky)++missingEnvironment;
        const uint32_t sourceMask=(scene?1u:0u)|(characters?2u:0u)|(sky?4u:0u);
        if(!sourceMask)++unavailableSources;
        auto* opaqueDepth=material.raster->depth->resource.get();
        view(opaqueDepth,DXGI_FORMAT_R32_FLOAT,1);
        auto* opaqueColor = native ? native->color.get() : nullptr;
        view(opaqueColor,DXGI_FORMAT_R16G16B16A16_FLOAT,2);
        const auto writeTextures=[&](const NativeMaterialEvaluation* eval,UINT offset){
            if(eval)eval->WriteTextureViews(device,{cpu.ptr+SIZE_T(offset)*step});
            else for(UINT i=0;i<NativePBR::kGpuTextureDescriptorCapacity;++i)
                NativeMaterialEvaluation::WriteTextureView(device,nullptr,false,{cpu.ptr+SIZE_T(offset+i)*step});
        };
        writeTextures(evaluation,kTextureOffset);
        const auto characterView=characters?characters->Reflections():CharacterCasterFrame::ReflectionView{};
        const auto* actor=characterView.actor;
        const auto* player=characterView.player;
        const auto* actorEvaluation=characterView.evaluation;
        writeTextures(actorEvaluation,kCharacterTextureOffset);
        D3D12_SHADER_RESOURCE_VIEW_DESC accelerationView{};
        accelerationView.ViewDimension=D3D12_SRV_DIMENSION_RAYTRACING_ACCELERATION_STRUCTURE;
        accelerationView.Shader4ComponentMapping=D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
        accelerationView.RaytracingAccelerationStructure.Location=scene?scene->acceleration->GetGPUVirtualAddress():0u;
        device->CreateShaderResourceView(nullptr,&accelerationView,{cpu.ptr+SIZE_T(kAccelerationOffset)*step});
        accelerationView.RaytracingAccelerationStructure.Location=characters?characters->acceleration->GetGPUVirtualAddress():0u;
        device->CreateShaderResourceView(nullptr,&accelerationView,{cpu.ptr+SIZE_T(kAccelerationOffset+1)*step});
        accelerationView.RaytracingAccelerationStructure.Location=waterScene?waterScene->acceleration->GetGPUVirtualAddress():0u;
        device->CreateShaderResourceView(nullptr,&accelerationView,{cpu.ptr+SIZE_T(kAccelerationOffset+2)*step});
        const auto projection=scene && material.projection && material.projectionLookup && material.projection->Ready(stamp)?material.projection:nullptr;
        WriteProjectionViews(device,projection.get(),{cpu.ptr+SIZE_T(kProjectionOffset)*step});
        D3D12_SHADER_RESOURCE_VIEW_DESC cube{};cube.Format=sky?sky->format:DXGI_FORMAT_R16G16B16A16_FLOAT;
        cube.ViewDimension=D3D12_SRV_DIMENSION_TEXTURECUBE;cube.Shader4ComponentMapping=D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
        cube.TextureCube.MipLevels=sky?sky->mipCount:1;
        device->CreateShaderResourceView(sky?sky->resource.get():nullptr,&cube,{cpu.ptr});
        D3D12_UNORDERED_ACCESS_VIEW_DESC uav{};uav.Format=DXGI_FORMAT_R16G16B16A16_FLOAT;uav.ViewDimension=D3D12_UAV_DIMENSION_TEXTURE2D;
        device->CreateUnorderedAccessView(slot->result.get(),nullptr,&uav,{cpu.ptr+SIZE_T(3)*step});
        device->CreateUnorderedAccessView(slot->transmission.get(),nullptr,&uav,{cpu.ptr+SIZE_T(4)*step});
        uav.Format=DXGI_FORMAT_R32_FLOAT;
        device->CreateUnorderedAccessView(slot->distance.get(),nullptr,&uav,{cpu.ptr+SIZE_T(5)*step});
        const auto common=D3D12_RESOURCE_STATE_COMMON,read=D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE,write=D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
        if(sky)Transition(cmd,sky->resource.get(),common,read);
        Transition(cmd,slot->result.get(),common,write);
        Transition(cmd,slot->transmission.get(),common,write);
        Transition(cmd,slot->distance.get(),common,write);
        Transition(cmd,opaqueDepth,common,read);
        if(opaqueColor)Transition(cmd,opaqueColor,common,read);
        ID3D12DescriptorHeap* heaps[]{slot->descriptors.get()};cmd->SetDescriptorHeaps(1,heaps);cmd->SetComputeRootSignature(root.get());
        cmd->SetComputeRootDescriptorTable(0,slot->descriptors->GetGPUDescriptorHandleForHeapStart());
        const Constants constants{world.camera.CameraProj,world.camera.CameraProjInverse,world.camera.CameraViewInverse,world.camera.CameraView,
            world.camera.CameraPosAdjust,world.width,world.height,ow,oh,uint32_t(bool(sky)),uint32_t(encoding),quality,world.engineFrame,
            evaluation?evaluation->instanceCount:0u,uint32_t(bool(characters)),uint32_t(bool(native)),
            1u|(world.reverseZ?4u:0u),
            emitterRadius,uint32_t(bool(scene)),uint32_t(traceReflections),0u,
            direct?direct->directional.direction:float4{},direct?direct->directional.radiance:float4{},
            direct?direct->lightCount:0u,uint32_t(direct && direct->foliageScattering),
            (material.materialPolicy<<2u)|(uint32_t(material.parallaxShadows)<<1u),projection?projection->rowCount:0u,
            actor?actor->vertices:0u,actor?actor->triangles:0u,actor?actor->parts:0u,characterView.moverCount,material.fresnel};
        void* mapped=nullptr;const D3D12_RANGE noRead{};
        DX::ThrowIfFailed(slot->constants->Map(0,&noRead,&mapped));
        std::memcpy(mapped,&constants,sizeof(constants));slot->constants->Unmap(0,nullptr);
        cmd->SetComputeRootConstantBufferView(1,slot->constants->GetGPUVirtualAddress());
        const auto gpu=slot->descriptors->GetGPUDescriptorHandleForHeapStart();
        const auto unusedAddress=material.samples->GetGPUVirtualAddress();
        cmd->SetComputeRootDescriptorTable(3,{gpu.ptr+UINT64(kAccelerationOffset)*step});
        cmd->SetComputeRootShaderResourceView(4,scene?scene->shadingGeometry->buffer->GetGPUVirtualAddress():unusedAddress);
        cmd->SetComputeRootShaderResourceView(5,evaluation?evaluation->records->GetGPUVirtualAddress():unusedAddress);
        cmd->SetComputeRootShaderResourceView(6,evaluation?evaluation->bindings->GetGPUVirtualAddress():unusedAddress);
        cmd->SetComputeRootDescriptorTable(7,{gpu.ptr+UINT64(kAccelerationOffset+1)*step});
        cmd->SetComputeRootShaderResourceView(8,direct?direct->lights->GetGPUVirtualAddress():unusedAddress);
        cmd->SetComputeRootShaderResourceView(9,projection?material.projectionLookup->GetGPUVirtualAddress():material.samples->GetGPUVirtualAddress());
        cmd->SetComputeRootShaderResourceView(10,actor?actor->positions->GetGPUVirtualAddress():material.samples->GetGPUVirtualAddress());
        cmd->SetComputeRootShaderResourceView(11,actor?actor->indices->GetGPUVirtualAddress():material.samples->GetGPUVirtualAddress());
        cmd->SetComputeRootShaderResourceView(12,actorEvaluation?actorEvaluation->records->GetGPUVirtualAddress():unusedAddress);
        cmd->SetComputeRootShaderResourceView(13,actorEvaluation?actorEvaluation->bindings->GetGPUVirtualAddress():unusedAddress);
        cmd->SetComputeRootShaderResourceView(14,characterView.movers?characterView.movers->GetGPUVirtualAddress():material.samples->GetGPUVirtualAddress());
        cmd->SetComputeRootShaderResourceView(15,player?player->positions->GetGPUVirtualAddress():unusedAddress);
        cmd->SetComputeRootShaderResourceView(16,player?player->indices->GetGPUVirtualAddress():unusedAddress);
        const uint32_t playerCounts[]{player?player->vertices:0u,player?player->triangles:0u,player?player->parts:0u};
        cmd->SetComputeRoot32BitConstants(17,3,playerCounts,0);
        cmd->SetComputeRootDescriptorTable(18,{gpu.ptr+UINT64(kAccelerationOffset+2)*step});
        TransitionProjectionViews(cmd,projection.get(),common,read);
        cmd->SetComputeRoot32BitConstant(2,0,0);
        cmd->Dispatch((ow+kGroup-1)/kGroup,(oh+kGroup-1)/kGroup,1);
        TransitionProjectionViews(cmd,projection.get(),read,common);
        if(sky)Transition(cmd,sky->resource.get(),read,common);
        Transition(cmd,slot->result.get(),write,common);
        Transition(cmd,slot->transmission.get(),write,common);
        Transition(cmd,slot->distance.get(),write,common);
        Transition(cmd,opaqueDepth,read,common);
        if(opaqueColor)Transition(cmd,opaqueColor,read,common);
        DX::ThrowIfFailed(cmd->Close());
        if(waterScene)DX::ThrowIfFailed(owner.commandQueue->Wait(waterScene->producerFence.get(),waterScene->producerValue));
        if(sky)DX::ThrowIfFailed(owner.commandQueue->Wait(slot->environment->producerFence.get(),slot->environment->producerValue));
        if(direct)DX::ThrowIfFailed(WaitForPublishedFence(owner.commandQueue.get(),direct->producerQueue.get(),direct->readyFence.get(),direct->readyValue));
        else DX::ThrowIfFailed(WaitForPublishedFence(owner.commandQueue.get(),material.producerQueue.get(),material.producerFence.get(),material.producerValue));
        if(native)DX::ThrowIfFailed(WaitForPublishedFence(owner.commandQueue.get(),native->producerQueue.get(),native->readyFence.get(),native->readyValue));
        if(projection)DX::ThrowIfFailed(owner.commandQueue->Wait(projection->readyFence.get(),projection->readyValue));
        if(characters)DX::ThrowIfFailed(WaitForPublishedFence(owner.commandQueue.get(),characters->producerQueue.get(),characters->readyFence.get(),characters->readyValue));
        slot->ready=UINT64_MAX;
        ID3D12CommandList* lists[]{cmd};owner.commandQueue->ExecuteCommandLists(1,lists);
        const auto outputValue=++nextOutputValue;
        DX::ThrowIfFailed(owner.commandQueue->Signal(outputFence.get(),outputValue));slot->ready=outputValue;
        // Native water no longer consumes the engine's image-space reflection target.
        slot->reflection.color=slot->result;
        slot->reflection.transmission=slot->transmission;
        slot->reflection.distance=slot->distance;
        slot->reflection.readyFence=outputFence;
        slot->reflection.readyValue=outputValue;
        slot->reflection.waterGeometryRevision=waterScene?waterScene->geometryRevision:0ull;
        slot->reflection.queue=owner.commandQueue;
        slot->reflection.engineFrame=world.engineFrame;
        slot->reflection.pluginFrame=world.pluginFrame;
        slot->reflection.width=ow;
        slot->reflection.height=oh;
        slot->reflection.encoding=encoding;
        latest=slot;
        ++submissions;failure.clear();
    } catch(const std::exception& e) {
        if(failure!=e.what())logger::warn("[NativeCubemaps] Water SSR: {}",e.what());
        failure=e.what();++rejected;
        // A failed recording cannot be reused. Submitted/untracked work is
        // deliberately quarantined until device removal or process exit.
        if(selected&&*selected&&(*selected)->ready==0)selected->reset();
    }
}
std::shared_ptr<const NativeCubemaps::WaterSSR::ReflectionFrame> NativeCubemaps::WaterSSR::GetReflection(
    uint32_t engineFrame,uint32_t pluginFrame) const
{
    if(!latest) return {};
    const auto& frame=latest->reflection;
    if(frame.engineFrame!=engineFrame || frame.pluginFrame!=pluginFrame || !frame.color ||
        !frame.width || !frame.height || !frame.queue || !frame.readyFence ||
        !MaterialFrameContract::ValidProducerSignal(frame.readyValue,frame.readyFence->GetCompletedValue()))
        return {};
    return std::shared_ptr<const ReflectionFrame>(latest,&frame);
}

json NativeCubemaps::WaterSSR::Diagnostics() const
{
    uint64_t bytes=0;for(const auto& slot:slots)if(slot)bytes+=slot->bytes;
    return {{"submissions",submissions},{"rejected",rejected},{"allocatedBytes",bytes},{"missingMaterial",missingMaterial},{"missingStatic",missingStatic},{"missingCharacters",missingCharacters},{"missingDirect",missingDirect},{"missingEnvironment",missingEnvironment},{"unavailableSources",unavailableSources},{"failure",failure}};
}
