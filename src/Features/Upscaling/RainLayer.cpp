#include "RainLayer.h"

#include <DirectXTex.h>
#include <directx/d3dx12.h>
#include <stdexcept>
#include <array>
#include <utility>
#include "Features/Upscaling.h"
#include "Features/LinearLighting.h"
#include "Features/PostProcessing.h"
#include "Features/DX12/DX12Control.h"
#include "Features/DX12/VideoMemoryBudget.h"
#include "Utils/FileSystem.h"

#include "Features/RainRefraction.h"
#include "GpuPass.h"
#include "ShaderCache.h"
#include "State.h"

namespace
{
	constexpr auto kGammaRenderTarget = static_cast<uint32_t>(State::ExtraShaderDescriptors::GammaRenderTarget);
}

bool RainLayer::PrepareResources(ID3D11UnorderedAccessView* a_output, bool native)
{
	if (native ? nativeFailed : failed)
		return false;

	D3D11_TEXTURE2D_DESC desc{};
	if (!Util::GetTexture2DDesc(a_output, desc) || desc.SampleDesc.Count != 1)
		return false;
	if (!DirectX::HasAlpha(desc.Format))
		desc.Format = DXGI_FORMAT_R16G16B16A16_FLOAT;
	if (native && nativeCapture && nativeCaptureDesc.Width == desc.Width && nativeCaptureDesc.Height == desc.Height && nativeCaptureDesc.Format == desc.Format)
		return true;
	if (!native && texture && texture->desc.Width == desc.Width && texture->desc.Height == desc.Height && texture->desc.Format == desc.Format)
		return compositeCS.get() != nullptr;

	try {
		const std::vector<std::pair<const char*, const char*>> defines = globals::game::isVR ?
		                                                                     std::vector<std::pair<const char*, const char*>>{ { "VR", "" } } :
		                                                                     std::vector<std::pair<const char*, const char*>>{};
		if (!native && !compositeCS.Get(L"Data\\Shaders\\Upscaling\\CompositeRainCS.hlsl", defines, "cs_5_0", "main", "Upscaling::CompositeRain"))
			return false;

		desc.MipLevels = 1;
		desc.ArraySize = 1;
		desc.Usage = D3D11_USAGE_DEFAULT;
		desc.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
		desc.CPUAccessFlags = 0;
		desc.MiscFlags = 0;
		std::unique_ptr<Texture2D> nextTexture;
		std::shared_ptr<WrappedResource> nextNative;
		if (native) {
			auto& swapChain = globals::features::upscaling.dx12SwapChain;
			if (!swapChain.EnsureSharedDevice())
				return false;
			const auto allocation = CD3DX12_RESOURCE_DESC::Tex2D(desc.Format, desc.Width, desc.Height, 1, 1, 1, 0, D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET);
			auto* device = swapChain.d3d12Device.get();
			const auto bytes = device->GetResourceAllocationInfo(0, 1, &allocation).SizeInBytes;
			DX12Native::VideoMemoryBudget budget;
			if (bytes == UINT64_MAX || bytes > budget.Query(device, 0).effectiveBytes)
				return false;
			nextNative = std::make_shared<WrappedResource>(desc, swapChain.d3d11Device.get(), swapChain.d3d12Device.get(), "Upscaling::NativeRainLayer");
		} else {
			nextTexture = std::make_unique<Texture2D>(desc, "Upscaling::RainLayer");
			nextTexture->CreateRTV({ .Format = desc.Format, .ViewDimension = D3D11_RTV_DIMENSION_TEXTURE2D });
			nextTexture->CreateSRV({ .Format = desc.Format, .ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D, .Texture2D = { .MipLevels = 1 } });
		}

		if (!native && !compositeCB)
			compositeCB = std::make_unique<ConstantBuffer>(ConstantBufferDesc<CompositeData>(), "Upscaling::RainCompositeData");
		if (!additiveBlend || !alphaBlend) {
			D3D11_BLEND_DESC blendDesc{};
			auto& blend = blendDesc.RenderTarget[0];
			blend.BlendEnable = TRUE;
			blend.SrcBlend = D3D11_BLEND_SRC_ALPHA;
			blend.DestBlend = D3D11_BLEND_ONE;
			blend.BlendOp = D3D11_BLEND_OP_ADD;
			blend.SrcBlendAlpha = D3D11_BLEND_ZERO;
			blend.DestBlendAlpha = D3D11_BLEND_ONE;
			blend.BlendOpAlpha = D3D11_BLEND_OP_ADD;
			blend.RenderTargetWriteMask = D3D11_COLOR_WRITE_ENABLE_RED | D3D11_COLOR_WRITE_ENABLE_GREEN | D3D11_COLOR_WRITE_ENABLE_BLUE;
			DX::ThrowIfFailed(globals::d3d::device->CreateBlendState(&blendDesc, additiveBlend.put()));
			Util::SetResourceName(additiveBlend.get(), "Upscaling::RainAdditiveBlend");
			blend.DestBlend = D3D11_BLEND_INV_SRC_ALPHA;
			blend.SrcBlendAlpha = D3D11_BLEND_ONE;
			blend.DestBlendAlpha = D3D11_BLEND_INV_SRC_ALPHA;
			blend.RenderTargetWriteMask = D3D11_COLOR_WRITE_ENABLE_ALL;
			DX::ThrowIfFailed(globals::d3d::device->CreateBlendState(&blendDesc, alphaBlend.put()));
			Util::SetResourceName(alphaBlend.get(), "Upscaling::RainAlphaBlend");
		}
		if (native) {
			nativeCapture = std::move(nextNative);
			nativeCaptureDesc = desc;
			nativeComposite.reset();
			if (capturedNative) frame = UINT32_MAX;
		} else {
			texture = std::move(nextTexture);
		}
		return true;
	} catch (const std::exception& error) {
		logger::error("[Upscaling] Rain layer unavailable: {}", error.what());
		if (native) nativeFailed = true;
		else failed = true;
		return false;
	}
}

void RainLayer::CaptureDraw(ID3D11UnorderedAccessView* a_output)
{
	auto* state = globals::state;
	if (state->currentShader->shaderType.get() != RE::BSShader::Type::Particle ||
		state->currentPixelDescriptor != static_cast<uint32_t>(SIE::ShaderCache::ParticleShaderTechniques::EnvCubeRain))
		return;
	if (!globals::features::rainRefraction.loaded)
		return;

	auto* context = globals::d3d::context;
	auto& main = globals::game::renderer->GetRuntimeData().renderTargets[RE::RENDER_TARGET::kMAIN];
	if (!a_output)
		return;
	D3D11_UNORDERED_ACCESS_VIEW_DESC outputDesc{};
	a_output->GetDesc(&outputDesc);
	if (typedUavLoadDevice.get() != globals::d3d::device || typedUavLoadFormat != outputDesc.Format) {
		typedUavLoadDevice.copy_from(globals::d3d::device);
		typedUavLoadFormat = outputDesc.Format;
		typedUavLoadSupported = State::SupportsTypedUAVLoad(typedUavLoadFormat);
	}
	const auto method = globals::features::upscaling.GetUpscaleMethod();
	const bool native = globals::features::dx12Control.RequiresNativeUpscaler() && !globals::game::isVR && !state->IsWorldMap3DOpen() &&
		(method == Upscaling::UpscaleMethod::kDLSS || method == Upscaling::UpscaleMethod::kFSR);
	if (!native && !typedUavLoadSupported)
		return;

	winrt::com_ptr<ID3D11RenderTargetView> target;
	context->OMGetRenderTargets(1, target.put(), nullptr);
	if (target.get() != Util::AsReal(main.RTV) || !PrepareResources(a_output, native))
		return;

	winrt::com_ptr<ID3D11BlendState> blendState;
	float blendFactor[4];
	UINT sampleMask;
	context->OMGetBlendState(blendState.put(), blendFactor, &sampleMask);
	if (!blendState)
		return;
	D3D11_BLEND_DESC blendDesc{};
	blendState->GetDesc(&blendDesc);
	const auto& blend = blendDesc.RenderTarget[0];
	if (!blend.BlendEnable || blend.SrcBlend != D3D11_BLEND_SRC_ALPHA || blend.BlendOp != D3D11_BLEND_OP_ADD ||
		(blend.DestBlend != D3D11_BLEND_ONE && blend.DestBlend != D3D11_BLEND_INV_SRC_ALPHA))
		return;
	auto* depthSRV = Util::GetCurrentSceneDepthSRV(false);
	if (!depthSRV)
		return;
	UINT viewportCount = 1;
	D3D11_VIEWPORT viewport{};
	context->RSGetViewports(&viewportCount, &viewport);
	const auto& captureDesc = native ? nativeCaptureDesc : texture->desc;
	auto* layerRTV = native ? nativeCapture->rtv : texture->rtv.get();
	const float2 rasterSize{ static_cast<float>(captureDesc.Width), static_cast<float>(captureDesc.Height) };
	if (!globals::features::rainRefraction.BindRenderSpace(rasterSize, { viewport.Width / rasterSize.x, viewport.Height / rasterSize.y }, true))
		return;

	if (frame != state->frameCount || capturedNative != native) {
		CS_GPU_PASS("Upscaling::ClearRain");
		const float clear[4]{};
		context->ClearRenderTargetView(layerRTV, clear);
		capturedNative = native;
		gammaEncoded = (state->permutationData.ExtraShaderDescriptor & kGammaRenderTarget) != 0;
		frame = state->frameCount;
	}
	context->OMSetRenderTargets(1, &layerRTV, nullptr);
	context->PSSetShaderResources(82, 1, &depthSRV);
	viewport.Width = rasterSize.x;
	viewport.Height = rasterSize.y;
	context->RSSetViewports(1, &viewport);
	context->OMSetBlendState(globals::features::rainRefraction.GetCommonBufferData().Enable ? alphaBlend.get() : additiveBlend.get(), blendFactor, sampleMask);
	globals::game::stateUpdateFlags->set(RE::BSGraphics::ShaderFlags::DIRTY_RENDERTARGET, RE::BSGraphics::ShaderFlags::DIRTY_ALPHA_BLEND, RE::BSGraphics::ShaderFlags::DIRTY_VIEWPORT);
	pending = true;
}

void RainLayer::Composite(ID3D11UnorderedAccessView* a_output)
{
	if (!pending || frame != globals::state->frameCount)
		return;
	pending = false;
	// Full Native DLSS/FSR records this layer before its GPU output handoff.
	if (capturedNative)
		return;
	if (!a_output)
		return;

	CS_GPU_PASS("Upscaling::CompositeRain");
	D3D11_TEXTURE2D_DESC outputDesc{};
	if (!Util::GetTexture2DDesc(a_output, outputDesc))
		return;
	data.sceneLinear = gammaEncoded && (globals::state->permutationData.ExtraShaderDescriptor & kGammaRenderTarget) == 0;
	compositeCB->Update(data);
	auto* context = globals::d3d::context;
	context->OMSetRenderTargets(0, nullptr, nullptr);
	context->CSSetShader(compositeCS.get(), nullptr, 0);
	globals::state->BindSharedDataCS(context, true);
	auto* cb = compositeCB->CB();
	context->CSSetConstantBuffers(0, 1, &cb);
	auto* srv = texture->srv.get();
	context->CSSetShaderResources(0, 1, &srv);
	context->CSSetUnorderedAccessViews(0, 1, &a_output, nullptr);
	context->Dispatch((outputDesc.Width + 7) / 8, (outputDesc.Height + 7) / 8, 1);
	ID3D11ShaderResourceView* nullSRV = nullptr;
	ID3D11UnorderedAccessView* nullUAV = nullptr;
	context->CSSetShaderResources(0, 1, &nullSRV);
	context->CSSetUnorderedAccessViews(0, 1, &nullUAV, nullptr);
	context->CSSetShader(nullptr, nullptr, 0);
	globals::game::stateUpdateFlags->set(RE::BSGraphics::ShaderFlags::DIRTY_RENDERTARGET);
}

std::shared_ptr<const RainLayer::NativeFrame> RainLayer::RecordNative(ID3D12GraphicsCommandList* commands, ID3D12Resource* output, uint32_t width, uint32_t height)
{
	if (!pending || !capturedNative || frame != globals::state->frameCount)
		return {};
	if (!commands || !output || !nativeCapture || nativeCaptureDesc.Width < width || nativeCaptureDesc.Height < height)
		throw std::runtime_error("Missing current native rain capture");
	const auto desc = output->GetDesc();
	if (desc.Width != width || desc.Height != height || !(desc.Flags & D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS))
		throw std::runtime_error("Native rain output extent/usage mismatch");
	auto composite = nativeComposite.lock();
	if (!composite || composite->output.get() != output || composite->capture != nativeCapture) {
		auto next = std::make_shared<NativeFrame>();
		next->capture = nativeCapture;
		next->output.copy_from(output);
		DX::ThrowIfFailed(output->GetDevice(IID_PPV_ARGS(next->device.put())));
		auto* device = next->device.get();
		D3D12_FEATURE_DATA_FORMAT_SUPPORT support{ desc.Format };
		DX::ThrowIfFailed(device->CheckFeatureSupport(D3D12_FEATURE_FORMAT_SUPPORT, &support, sizeof(support)));
		if (!(support.Support2 & D3D12_FORMAT_SUPPORT2_UAV_TYPED_LOAD) || !(support.Support2 & D3D12_FORMAT_SUPPORT2_UAV_TYPED_STORE))
			throw std::runtime_error("Native rain requires typed scene UAV load/store");
		CD3DX12_DESCRIPTOR_RANGE ranges[2];
		ranges[0].Init(D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 1, 0);
		ranges[1].Init(D3D12_DESCRIPTOR_RANGE_TYPE_UAV, 1, 0);
		CD3DX12_ROOT_PARAMETER params[2];
		params[0].InitAsDescriptorTable(2, ranges);
		params[1].InitAsConstants(4, 0);
		const CD3DX12_ROOT_SIGNATURE_DESC signature(2, params);
		winrt::com_ptr<ID3DBlob> blob, errors;
		DX::ThrowIfFailed(D3D12SerializeRootSignature(&signature, D3D_ROOT_SIGNATURE_VERSION_1, blob.put(), errors.put()));
		DX::ThrowIfFailed(device->CreateRootSignature(0, blob->GetBufferPointer(), blob->GetBufferSize(), IID_PPV_ARGS(next->root.put())));
		const auto shader = Util::FileHelpers::ReadBoundedBinary(Util::PathHelpers::GetShadersPath() / "NativeComposite" / "NativeRainComposite.dxil", 16 * DX12Native::VideoMemoryBudget::kMiB);
		D3D12_COMPUTE_PIPELINE_STATE_DESC pso{};
		pso.pRootSignature = next->root.get();
		pso.CS = { shader.data(), shader.size() };
		DX::ThrowIfFailed(device->CreateComputePipelineState(&pso, IID_PPV_ARGS(next->pipeline.put())));
		const D3D12_DESCRIPTOR_HEAP_DESC heap{ D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, 2, D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE, 0 };
		DX::ThrowIfFailed(device->CreateDescriptorHeap(&heap, IID_PPV_ARGS(next->descriptors.put())));
		auto handle = next->descriptors->GetCPUDescriptorHandleForHeapStart();
		D3D12_SHADER_RESOURCE_VIEW_DESC srv{};
		srv.Format = nativeCaptureDesc.Format;
		srv.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
		srv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
		srv.Texture2D.MipLevels = 1;
		device->CreateShaderResourceView(nativeCapture->resource.get(), &srv, handle);
		handle.ptr += device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
		D3D12_UNORDERED_ACCESS_VIEW_DESC uav{};
		uav.Format = desc.Format;
		uav.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D;
		device->CreateUnorderedAccessView(output, nullptr, &uav, handle);
		composite = std::move(next);
		nativeComposite = composite;
	}
	const auto& linearLighting = globals::features::linearLighting;
	const bool linear = linearLighting.IsLinearLightingActive();
	const uint32_t constants[]{ gammaEncoded && (globals::state->permutationData.ExtraShaderDescriptor & kGammaRenderTarget) == 0,
		linear, linear && linearLighting.settings.enableACEScg && globals::features::postProcessing.loaded, 0u };
	std::array<D3D12_RESOURCE_BARRIER, 2> barriers{
		CD3DX12_RESOURCE_BARRIER::Transition(nativeCapture->resource.get(), D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE),
		CD3DX12_RESOURCE_BARRIER::Transition(output, D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_UNORDERED_ACCESS)
	};
	commands->ResourceBarrier(static_cast<UINT>(barriers.size()), barriers.data());
	ID3D12DescriptorHeap* heaps[]{ composite->descriptors.get() };
	commands->SetDescriptorHeaps(1, heaps);
	commands->SetComputeRootSignature(composite->root.get());
	commands->SetPipelineState(composite->pipeline.get());
	commands->SetComputeRootDescriptorTable(0, composite->descriptors->GetGPUDescriptorHandleForHeapStart());
	commands->SetComputeRoot32BitConstants(1, 4, constants, 0);
	commands->Dispatch((width + 7) / 8, (height + 7) / 8, 1);
	for (auto& barrier : barriers)
		std::swap(barrier.Transition.StateBefore, barrier.Transition.StateAfter);
	commands->ResourceBarrier(static_cast<UINT>(barriers.size()), barriers.data());
	return composite;
}

void RainLayer::ClearShaderCache()
{
	compositeCS.Reset();
	texture.reset();
	nativeCapture.reset();
	nativeComposite.reset();
	nativeCaptureDesc = {};
	capturedNative = false;
	typedUavLoadDevice = nullptr;
	typedUavLoadFormat = DXGI_FORMAT_UNKNOWN;
	typedUavLoadSupported = false;
	failed = false;
	nativeFailed = false;
	pending = false;
	frame = UINT32_MAX;
}
