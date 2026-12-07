#include "DX12NativeComposite.h"

#include "DX12FenceRetirementPolicy.h"
#include "Globals.h"
#include "Utils/D3D.h"
#include "Utils/FileSystem.h"
#include "Utils/TracyZones.h"

#include <directx/d3dx12.h>
#include <stdexcept>

namespace DX12Native
{
	namespace
	{
		constexpr uint32_t kGroupSize = 8;
		constexpr uint64_t kMaxBytecodeBytes = 4 * VideoMemoryBudget::kMiB;

		// Copy-compatible integer views preserve encoded color bits, including alpha, without a gamma conversion.
		DXGI_FORMAT ColorBitsFormat(DXGI_FORMAT format)
		{
			switch (format) {
			case DXGI_FORMAT_R16G16B16A16_TYPELESS:
			case DXGI_FORMAT_R16G16B16A16_FLOAT:
			case DXGI_FORMAT_R16G16B16A16_UNORM:
			case DXGI_FORMAT_R16G16B16A16_UINT:
				return DXGI_FORMAT_R16G16B16A16_UINT;
			case DXGI_FORMAT_R32G32B32A32_TYPELESS:
			case DXGI_FORMAT_R32G32B32A32_FLOAT:
			case DXGI_FORMAT_R32G32B32A32_UINT:
				return DXGI_FORMAT_R32G32B32A32_UINT;
			case DXGI_FORMAT_R10G10B10A2_TYPELESS:
			case DXGI_FORMAT_R10G10B10A2_UNORM:
			case DXGI_FORMAT_R10G10B10A2_UINT:
				return DXGI_FORMAT_R10G10B10A2_UINT;
			case DXGI_FORMAT_R8G8B8A8_TYPELESS:
			case DXGI_FORMAT_R8G8B8A8_UNORM:
			case DXGI_FORMAT_R8G8B8A8_UNORM_SRGB:
			case DXGI_FORMAT_R8G8B8A8_UINT:
				return DXGI_FORMAT_R8G8B8A8_UINT;
			default:
				return DXGI_FORMAT_UNKNOWN;
			}
		}

		bool IsFormatSupported(ID3D12Device* device, DXGI_FORMAT format)
		{
			D3D12_FEATURE_DATA_FORMAT_SUPPORT support{ format };
			return SUCCEEDED(device->CheckFeatureSupport(D3D12_FEATURE_FORMAT_SUPPORT, &support, sizeof(support))) &&
				(support.Support1 & D3D12_FORMAT_SUPPORT1_SHADER_LOAD) &&
				(support.Support2 & D3D12_FORMAT_SUPPORT2_UAV_TYPED_STORE);
		}
	}

	NativeComposite& NativeComposite::Get()
	{
		static NativeComposite composite;
		return composite;
	}

	void NativeComposite::Initialize()
	{
		if (pipeline)
			return;
		std::string failure;
		backend = GraphicsBackend::Create(globals::d3d::device, globals::d3d::context, failure);
		if (!backend)
			throw std::runtime_error(failure);
		auto* device = backend->d3d12Device.get();
		auto bytecode = Util::FileHelpers::ReadBoundedBinary(Util::PathHelpers::GetShadersPath() / "DX12NativeScene" / "NativeCompositePassThrough.dxil", kMaxBytecodeBytes);

		D3D12_DESCRIPTOR_RANGE ranges[] = {
			{ D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 1, 0, 0, 0 },
			{ D3D12_DESCRIPTOR_RANGE_TYPE_UAV, 1, 0, 0, 1 }
		};
		D3D12_ROOT_PARAMETER param{};
		param.ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
		param.DescriptorTable = { 2, ranges };
		param.ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
		const D3D12_ROOT_SIGNATURE_DESC signature{ 1, &param, 0, nullptr, D3D12_ROOT_SIGNATURE_FLAG_NONE };
		winrt::com_ptr<ID3DBlob> serialized, errors;
		DX::ThrowIfFailed(D3D12SerializeRootSignature(&signature, D3D_ROOT_SIGNATURE_VERSION_1, serialized.put(), errors.put()));
		DX::ThrowIfFailed(device->CreateRootSignature(0, serialized->GetBufferPointer(), serialized->GetBufferSize(), IID_PPV_ARGS(root.put())));
		D3D12_COMPUTE_PIPELINE_STATE_DESC desc{};
		desc.pRootSignature = root.get();
		desc.CS = { bytecode.data(), bytecode.size() };
		DX::ThrowIfFailed(device->CreateComputePipelineState(&desc, IID_PPV_ARGS(pipeline.put())));
		pipeline->SetName(L"NativeComposite::PassThrough");
		backend->commandQueue->SetName(L"NativeComposite::Queue");
		fence.Create(device, backend->d3d11Device.get(), "NativeComposite::ColorFence");
#ifdef TRACY_ENABLE
		if (FAILED(backend->commandQueue->GetTimestampFrequency(&timestampFrequency)))
			timestampFrequency = 0;
#endif
		logger::info("[NativeComposite] Initialized Full Native opaque pass-through");
	}

	uint64_t NativeComposite::TrackedBytes() const
	{
		uint64_t bytes = 0;
		for (const auto& slot : slots)
			if (slot)
				bytes += slot->allocationBytes;
		return bytes;
	}

	void NativeComposite::Report(Outcome outcome) const
	{
#ifdef TRACY_ENABLE
		TracyPlot("NativeComposite.outcome", int64_t(outcome));
		TracyPlot("NativeComposite.residentBytes", int64_t(TrackedBytes()));
#else
		(void)outcome;
#endif
	}

	void NativeComposite::ObserveRetirement()
	{
		const auto completed = fence.fence12->GetCompletedValue();
		if (completed == kUntrackedFenceValue)
			throw std::runtime_error("NativeComposite device removed");
#ifdef TRACY_ENABLE
		for (auto& slot : slots) {
			if (!slot || !slot->timingPending || !FenceValueCompleted(true, completed, slot->consumed))
				continue;
			void* mapped = nullptr;
			const D3D12_RANGE read{ 0, 2 * sizeof(uint64_t) };
			if (SUCCEEDED(slot->timestampReadback->Map(0, &read, &mapped))) {
				const auto* ticks = static_cast<const uint64_t*>(mapped);
				if (ticks[1] >= ticks[0] && timestampFrequency)
					TracyPlot("NativeComposite.dispatchGpuMs", double(ticks[1] - ticks[0]) * 1000.0 / double(timestampFrequency));
				const D3D12_RANGE noWrite{ 0, 0 };
				slot->timestampReadback->Unmap(0, &noWrite);
			}
			slot->timingPending = false;
		}
#endif
	}

	std::unique_ptr<NativeComposite::Slot> NativeComposite::CreateSlot(uint32_t width, uint32_t height, DXGI_FORMAT format, uint64_t bytes)
	{
		auto slot = std::make_unique<Slot>();
		auto* device = backend->d3d12Device.get();
		slot->width = width;
		slot->height = height;
		slot->format = format;
		slot->allocationBytes = bytes;

		D3D11_TEXTURE2D_DESC shared{};
		shared.Width = width;
		shared.Height = height;
		shared.MipLevels = 1;
		shared.ArraySize = 1;
		shared.Format = format;
		shared.SampleDesc.Count = 1;
		shared.Usage = D3D11_USAGE_DEFAULT;
		shared.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS;
		slot->input = std::make_unique<WrappedResource>(shared, backend->d3d11Device.get(), device, "NativeComposite::Input");
		slot->output = std::make_unique<WrappedResource>(shared, backend->d3d11Device.get(), device, "NativeComposite::Output");

		D3D12_DESCRIPTOR_HEAP_DESC heap{};
		heap.Type = D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;
		heap.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE;
		heap.NumDescriptors = 2;
		DX::ThrowIfFailed(device->CreateDescriptorHeap(&heap, IID_PPV_ARGS(slot->descriptors.put())));
		auto handle = slot->descriptors->GetCPUDescriptorHandleForHeapStart();
		D3D12_SHADER_RESOURCE_VIEW_DESC srv{};
		srv.Format = format;
		srv.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
		srv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
		srv.Texture2D.MipLevels = 1;
		device->CreateShaderResourceView(slot->input->resource.get(), &srv, handle);
		handle.ptr += device->GetDescriptorHandleIncrementSize(heap.Type);
		D3D12_UNORDERED_ACCESS_VIEW_DESC uav{};
		uav.Format = format;
		uav.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D;
		device->CreateUnorderedAccessView(slot->output->resource.get(), nullptr, &uav, handle);
		DX::ThrowIfFailed(device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(slot->allocator.put())));
		DX::ThrowIfFailed(device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, slot->allocator.get(), pipeline.get(), IID_PPV_ARGS(slot->commands.put())));
		DX::ThrowIfFailed(slot->commands->Close());

#ifdef TRACY_ENABLE
		D3D12_QUERY_HEAP_DESC query{};
		query.Type = D3D12_QUERY_HEAP_TYPE_TIMESTAMP;
		query.Count = 2;
		if (timestampFrequency && SUCCEEDED(device->CreateQueryHeap(&query, IID_PPV_ARGS(slot->timestamps.put())))) {
			const auto readHeap = CD3DX12_HEAP_PROPERTIES(D3D12_HEAP_TYPE_READBACK);
			const auto readBuffer = CD3DX12_RESOURCE_DESC::Buffer(2 * sizeof(uint64_t));
			if (FAILED(device->CreateCommittedResource(&readHeap, D3D12_HEAP_FLAG_NONE, &readBuffer, D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(slot->timestampReadback.put()))))
				slot->timestamps = nullptr;
		}
#endif
		logger::info("[NativeComposite] Allocated {}x{} format {} color slot ({} bytes)", width, height, static_cast<uint32_t>(format), bytes);
		return slot;
	}

	NativeComposite::Slot* NativeComposite::AcquireSlot(uint32_t width, uint32_t height, DXGI_FORMAT format)
	{
		budgetDeferred = false;
		const auto completed = fence.fence12->GetCompletedValue();
		if (completed == kUntrackedFenceValue)
			throw std::runtime_error("NativeComposite device removed");

		std::unique_ptr<Slot>* available = nullptr;
		for (auto& slot : slots) {
			if (slot && !FenceValueCompleted(true, completed, slot->consumed))
				continue;
			if (slot && slot->width == width && slot->height == height && slot->format == format)
				return slot.get();
			if (!available || !slot)
				available = &slot;
		}
		if (!available)
			return nullptr;

		// Free only retired, incompatible allocations; at most three color pairs can exist.
		for (auto& slot : slots)
			if (slot && FenceValueCompleted(true, completed, slot->consumed) &&
				(slot->width != width || slot->height != height || slot->format != format))
				slot.reset();

		auto* device = backend->d3d12Device.get();
		const auto desc = CD3DX12_RESOURCE_DESC::Tex2D(format, width, height, 1, 1, 1, 0,
			D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS | D3D12_RESOURCE_FLAG_ALLOW_SIMULTANEOUS_ACCESS);
		const auto one = device->GetResourceAllocationInfo(0, 1, &desc).SizeInBytes;
		if (!one || one >= UINT64_MAX / 2)
			throw std::runtime_error("NativeComposite unsupported allocation");
		const uint64_t bytes = one * 2;
		const uint64_t tracked = TrackedBytes();
		const auto allowance = budget.Query(device, tracked).effectiveBytes;
		if (allowance < tracked || bytes > allowance - tracked) {
			budgetDeferred = true;
			return nullptr;
		}
		*available = CreateSlot(width, height, format, bytes);
		return available->get();
	}

	void NativeComposite::CompositeOpaque(ID3D11Texture2D* main, uint32_t width, uint32_t height)
	{
		ZoneScopedN("NativeComposite::CompositeOpaque");
		if (disabled) {
			Report(Outcome::Disabled);
			return;
		}
		if (!main || !width || !height)
			return;
		D3D11_TEXTURE2D_DESC source{};
		main->GetDesc(&source);
		const auto format = ColorBitsFormat(source.Format);
		if (source.ArraySize != 1 || source.SampleDesc.Count != 1 || width > source.Width || height > source.Height || format == DXGI_FORMAT_UNKNOWN) {
			if (!loggedUnsupported) {
				logger::warn("[NativeComposite] Unsupported opaque source {}x{} format {} samples {}; retaining original color", source.Width, source.Height, static_cast<uint32_t>(source.Format), source.SampleDesc.Count);
				loggedUnsupported = true;
			}
			Report(Outcome::UnsupportedInput);
			return;
		}

		try {
			Initialize();
			ObserveRetirement();
			if (!IsFormatSupported(backend->d3d12Device.get(), format)) {
				if (!loggedUnsupported) {
					logger::warn("[NativeComposite] Unsupported integer shader view {}; retaining original color", static_cast<uint32_t>(format));
					loggedUnsupported = true;
				}
				Report(Outcome::UnsupportedInput);
				return;
			}
			auto* slot = AcquireSlot(width, height, format);
			if (!slot) {
				Report(budgetDeferred ? Outcome::BudgetDeferred : Outcome::Busy);
				return;
			}
			auto* cmd = slot->commands.get();
			DX::ThrowIfFailed(slot->allocator->Reset());
			DX::ThrowIfFailed(cmd->Reset(slot->allocator.get(), pipeline.get()));
			const D3D12_RESOURCE_BARRIER begin[] = {
				CD3DX12_RESOURCE_BARRIER::Transition(slot->input->resource.get(), D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE),
				CD3DX12_RESOURCE_BARRIER::Transition(slot->output->resource.get(), D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_UNORDERED_ACCESS)
			};
			cmd->ResourceBarrier(2, begin);
			ID3D12DescriptorHeap* heaps[] = { slot->descriptors.get() };
			cmd->SetDescriptorHeaps(1, heaps);
			cmd->SetComputeRootSignature(root.get());
			cmd->SetComputeRootDescriptorTable(0, slot->descriptors->GetGPUDescriptorHandleForHeapStart());
#ifdef TRACY_ENABLE
			if (slot->timestamps)
				cmd->EndQuery(slot->timestamps.get(), D3D12_QUERY_TYPE_TIMESTAMP, 0);
#endif
			cmd->Dispatch((width + kGroupSize - 1) / kGroupSize, (height + kGroupSize - 1) / kGroupSize, 1);
#ifdef TRACY_ENABLE
			if (slot->timestamps) {
				cmd->EndQuery(slot->timestamps.get(), D3D12_QUERY_TYPE_TIMESTAMP, 1);
				cmd->ResolveQueryData(slot->timestamps.get(), D3D12_QUERY_TYPE_TIMESTAMP, 0, 2, slot->timestampReadback.get(), 0);
			}
#endif
			const D3D12_RESOURCE_BARRIER end[] = {
				CD3DX12_RESOURCE_BARRIER::Transition(slot->input->resource.get(), D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_COMMON),
				CD3DX12_RESOURCE_BARRIER::Transition(slot->output->resource.get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COMMON)
			};
			cmd->ResourceBarrier(2, end);
			DX::ThrowIfFailed(cmd->Close());

			auto* context = backend->d3d11Context.get();
			auto* queue = backend->commandQueue.get();
			const D3D11_BOX box{ 0, 0, 0, width, height, 1 };
			slot->consumed = kUntrackedFenceValue;
			context->CopySubresourceRegion(slot->input->resource11, 0, 0, 0, 0, main, 0, &box);
			const uint64_t inputReady = fence.Next();
			DX::ThrowIfFailed(context->Signal(fence.fence11.get(), inputReady));
			DX::ThrowIfFailed(queue->Wait(fence.fence12.get(), inputReady));

			ID3D12CommandList* lists[] = { cmd };
			queue->ExecuteCommandLists(1, lists);
			const uint64_t outputReady = fence.Next();
			DX::ThrowIfFailed(queue->Signal(fence.fence12.get(), outputReady));
			DX::ThrowIfFailed(context->Wait(fence.fence11.get(), outputReady));
			context->CopySubresourceRegion(main, 0, 0, 0, 0, slot->output->resource11, 0, &box);
			const uint64_t consumed = fence.Next();
			DX::ThrowIfFailed(context->Signal(fence.fence11.get(), consumed));
			slot->consumed = consumed;
#ifdef TRACY_ENABLE
			slot->timingPending = bool(slot->timestamps);
#endif
			Report(Outcome::Published);
		} catch (const std::exception& e) {
			// A failed submission cannot be reused or freed without a completion marker.
			disabled = true;
			logger::error("[NativeComposite] Disabling opaque pass-through for this session: {}", e.what());
			Report(Outcome::Disabled);
		} catch (...) {
			disabled = true;
			logger::error("[NativeComposite] Disabling opaque pass-through after an unknown failure");
			Report(Outcome::Disabled);
		}
	}
}
