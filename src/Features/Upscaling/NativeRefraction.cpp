#include "NativeRefraction.h"

#include "Features/Upscaling.h"
#include "Globals.h"
#include "State.h"
#include "Util.h"
#include "Utils/FileSystem.h"
#include <array>
#include <directx/d3dx12.h>
#include <stdexcept>
#include <utility>

std::shared_ptr<const NativeRefraction::Frame> NativeRefraction::Acquire(ID3D12Resource* output, uint32_t renderWidth, uint32_t renderHeight, uint32_t width, uint32_t height)
{
	auto* state = globals::state;
	if (!state || !state->worldRenderedThisFrame || state->IsWorldMap3DOpen() || !state->refractionScale)
		return {};
	if (!output || !renderWidth || !renderHeight || !width || !height)
		throw std::runtime_error("Native ISRefraction missing output extent");
	auto& upscaling = globals::features::upscaling;
	auto& swapChain = upscaling.dx12SwapChain;
	auto* device = swapChain.d3d12Device.get();
	auto& normals = globals::game::renderer->GetRuntimeData().renderTargets[RE::RENDER_TARGET::kREFRACTION_NORMALS];
	if (!normals.texture || !normals.SRV)
		throw std::runtime_error("Native ISRefraction missing raster mask");
	auto* source = Util::AsReal(normals.texture);
	D3D11_TEXTURE2D_DESC normalDesc{};
	source->GetDesc(&normalDesc);
	D3D11_SHADER_RESOURCE_VIEW_DESC normalView{};
	Util::AsReal(normals.SRV)->GetDesc(&normalView);
	const auto outputDesc = output->GetDesc();
	if (!device || !swapChain.d3d11Context || normalDesc.Width < renderWidth || normalDesc.Height < renderHeight ||
		normalDesc.ArraySize != 1 || normalDesc.SampleDesc.Count != 1 ||
		normalView.ViewDimension != D3D11_SRV_DIMENSION_TEXTURE2D ||
		outputDesc.Width != width || outputDesc.Height != height ||
		!(outputDesc.Flags & D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS))
		throw std::runtime_error("Native ISRefraction resource contract mismatch");

	auto resources = cached.lock();
	if (!resources || resources->output.get() != output || resources->renderWidth != renderWidth ||
		resources->renderHeight != renderHeight || resources->normalFormat != normalView.Format) {
		D3D12_FEATURE_DATA_FORMAT_SUPPORT support{ outputDesc.Format };
		DX::ThrowIfFailed(device->CheckFeatureSupport(D3D12_FEATURE_FORMAT_SUPPORT, &support, sizeof(support)));
		if (!(support.Support1 & D3D12_FORMAT_SUPPORT1_SHADER_SAMPLE) || !(support.Support2 & D3D12_FORMAT_SUPPORT2_UAV_TYPED_STORE))
			throw std::runtime_error("Native ISRefraction unsupported scene format");
		auto next = std::make_shared<Resources>();
		next->device.copy_from(device);
		next->output.copy_from(output);
		next->width = width; next->height = height;
		next->renderWidth = renderWidth; next->renderHeight = renderHeight;
		next->normalFormat = normalView.Format;
		const auto colorDesc = CD3DX12_RESOURCE_DESC::Tex2D(outputDesc.Format, width, height);
		const auto maskDesc = CD3DX12_RESOURCE_DESC::Tex2D(normalView.Format, renderWidth, renderHeight);
		const auto colorBytes = device->GetResourceAllocationInfo(0, 1, &colorDesc).SizeInBytes;
		const auto maskBytes = device->GetResourceAllocationInfo(0, 1, &maskDesc).SizeInBytes;
		if (colorBytes == UINT64_MAX || maskBytes == UINT64_MAX || colorBytes > UINT64_MAX - maskBytes ||
			colorBytes + maskBytes > budget.Query(device, 0).effectiveBytes)
			throw std::runtime_error("Native ISRefraction allocation exceeds local memory budget");

		D3D11_TEXTURE2D_DESC sharedDesc{};
		sharedDesc.Width = renderWidth; sharedDesc.Height = renderHeight;
		sharedDesc.MipLevels = sharedDesc.ArraySize = 1;
		sharedDesc.Format = normalView.Format;
		sharedDesc.SampleDesc = { 1, 0 };
		sharedDesc.Usage = D3D11_USAGE_DEFAULT;
		sharedDesc.BindFlags = D3D11_BIND_SHADER_RESOURCE;
		next->normals = std::make_shared<WrappedResource>(sharedDesc, swapChain.d3d11Device.get(), device, "NativeISRefraction::Normals");
		const CD3DX12_HEAP_PROPERTIES properties(D3D12_HEAP_TYPE_DEFAULT);
		DX::ThrowIfFailed(device->CreateCommittedResource(&properties, D3D12_HEAP_FLAG_NONE, &colorDesc,
			D3D12_RESOURCE_STATE_COMMON, nullptr, IID_PPV_ARGS(next->source.put())));
		next->source->SetName(L"NativeISRefraction::Source");

		CD3DX12_DESCRIPTOR_RANGE ranges[2];
		ranges[0].Init(D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 2, 0);
		ranges[1].Init(D3D12_DESCRIPTOR_RANGE_TYPE_UAV, 1, 0);
		CD3DX12_ROOT_PARAMETER params[2];
		params[0].InitAsDescriptorTable(2, ranges);
		params[1].InitAsConstants(8, 0);
		const CD3DX12_STATIC_SAMPLER_DESC sampler(0, D3D12_FILTER_MIN_MAG_MIP_LINEAR,
			D3D12_TEXTURE_ADDRESS_MODE_CLAMP, D3D12_TEXTURE_ADDRESS_MODE_CLAMP, D3D12_TEXTURE_ADDRESS_MODE_CLAMP);
		const CD3DX12_ROOT_SIGNATURE_DESC signature(2, params, 1, &sampler);
		winrt::com_ptr<ID3DBlob> blob, errors;
		DX::ThrowIfFailed(D3D12SerializeRootSignature(&signature, D3D_ROOT_SIGNATURE_VERSION_1, blob.put(), errors.put()));
		DX::ThrowIfFailed(device->CreateRootSignature(0, blob->GetBufferPointer(), blob->GetBufferSize(), IID_PPV_ARGS(next->root.put())));
		const auto shader = Util::FileHelpers::ReadBoundedBinary(Util::PathHelpers::GetShadersPath() / "NativeComposite" / "NativeISRefraction.dxil", 16 * DX12Native::VideoMemoryBudget::kMiB);
		D3D12_COMPUTE_PIPELINE_STATE_DESC pso{};
		pso.pRootSignature = next->root.get();
		pso.CS = { shader.data(), shader.size() };
		DX::ThrowIfFailed(device->CreateComputePipelineState(&pso, IID_PPV_ARGS(next->pipeline.put())));
		const D3D12_DESCRIPTOR_HEAP_DESC heap{ D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, 3, D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE, 0 };
		DX::ThrowIfFailed(device->CreateDescriptorHeap(&heap, IID_PPV_ARGS(next->descriptors.put())));
		auto handle = next->descriptors->GetCPUDescriptorHandleForHeapStart();
		const auto step = device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
		D3D12_SHADER_RESOURCE_VIEW_DESC srv{};
		srv.Format = outputDesc.Format;
		srv.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
		srv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
		srv.Texture2D.MipLevels = 1;
		device->CreateShaderResourceView(next->source.get(), &srv, handle);
		handle.ptr += step;
		srv.Format = normalView.Format;
		device->CreateShaderResourceView(next->normals->resource.get(), &srv, handle);
		handle.ptr += step;
		D3D12_UNORDERED_ACCESS_VIEW_DESC uav{};
		uav.Format = outputDesc.Format;
		uav.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D;
		device->CreateUnorderedAccessView(output, nullptr, &uav, handle);
		resources = std::move(next);
		cached = resources;
	}
	auto publication = std::make_shared<Frame>();
	publication->resources = resources;
	publication->scale = state->refractionScale;
	if (upscaling.IsUpscalingActive()) {
		publication->jitterX = upscaling.jitter.x;
		publication->jitterY = upscaling.jitter.y;
	}
	// Compact copy of the raster-owned mask; no color is transferred to DX11.
	const D3D11_BOX box{ 0, 0, 0, renderWidth, renderHeight, 1 };
	swapChain.d3d11Context->CopySubresourceRegion(resources->normals->resource11, 0, 0, 0, 0, source, 0, &box);
	return publication;
}

void NativeRefraction::Record(ID3D12GraphicsCommandList* commands, const Frame& frame)
{
	const auto& r = *frame.resources;
	auto* output = r.output.get();
	auto* source = r.source.get();
	auto* normals = r.normals->resource.get();
	std::array<D3D12_RESOURCE_BARRIER, 2> copy{
		CD3DX12_RESOURCE_BARRIER::Transition(output, D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_COPY_SOURCE),
		CD3DX12_RESOURCE_BARRIER::Transition(source, D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_COPY_DEST)
	};
	commands->ResourceBarrier(static_cast<UINT>(copy.size()), copy.data());
	commands->CopyResource(source, output);
	std::array<D3D12_RESOURCE_BARRIER, 3> compute{
		CD3DX12_RESOURCE_BARRIER::Transition(output, D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_UNORDERED_ACCESS),
		CD3DX12_RESOURCE_BARRIER::Transition(source, D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE),
		CD3DX12_RESOURCE_BARRIER::Transition(normals, D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE)
	};
	commands->ResourceBarrier(static_cast<UINT>(compute.size()), compute.data());
	ID3D12DescriptorHeap* heaps[]{ r.descriptors.get() };
	commands->SetDescriptorHeaps(1, heaps);
	commands->SetComputeRootSignature(r.root.get());
	commands->SetPipelineState(r.pipeline.get());
	commands->SetComputeRootDescriptorTable(0, r.descriptors->GetGPUDescriptorHandleForHeapStart());
	struct Constants {
		uint32_t width, height, renderWidth, renderHeight;
		float jitterX, jitterY, scale;
		uint32_t pad;
	} constants{ r.width, r.height, r.renderWidth, r.renderHeight, frame.jitterX, frame.jitterY, frame.scale, 0 };
	static_assert(sizeof(Constants) == 8 * sizeof(uint32_t));
	commands->SetComputeRoot32BitConstants(1, 8, &constants, 0);
	commands->Dispatch((r.width + 7) / 8, (r.height + 7) / 8, 1);
	for (auto& barrier : compute) {
		barrier.Transition.StateBefore = barrier.Transition.StateAfter;
		barrier.Transition.StateAfter = D3D12_RESOURCE_STATE_COMMON;
	}
	commands->ResourceBarrier(static_cast<UINT>(compute.size()), compute.data());
}
