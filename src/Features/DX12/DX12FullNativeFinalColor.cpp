#include "DX12FullNativeFinalColor.h"
#include "DX12GpuRetirement.h"
#include "Globals.h"
#include "GpuPass.h"
#include "State.h"
#include "Util.h"
#include "Utils/FileSystem.h"

#include <directx/d3dx12.h>

namespace DX12Native
{
	using namespace MaterialFrameContract;

	FullNativeFinalColor::~FullNativeFinalColor()
	{
		current.reset();
		for (auto& slot : slots) {
			if (!slot)
				continue;
			std::vector<FenceDependency> dependencies{
				FencePoint(slot->readyFence.get(), slot->readyValue)
			};
			RetireAfterFences(std::move(slot), owner.d3d12Device, std::move(dependencies));
		}
	}

	void FullNativeFinalColor::Initialize(const GraphicsBackend& backend)
	{
		if (pipeline) {
			if (owner.d3d12Device.get() != backend.d3d12Device.get() ||
				owner.commandQueue.get() != backend.commandQueue.get())
				throw std::runtime_error("Full Native final color backend changed");
			return;
		}
		auto* device = backend.d3d12Device.get();
		const auto shader = Util::FileHelpers::ReadBoundedBinary(Util::PathHelpers::GetShadersPath() / "NativeComposite" / "CompositeFullNative.dxil", 16 * VideoMemoryBudget::kMiB);
		CD3DX12_DESCRIPTOR_RANGE range;
		range.Init(D3D12_DESCRIPTOR_RANGE_TYPE_UAV, 1, 0);
		CD3DX12_ROOT_PARAMETER parameters[5];
		parameters[0].InitAsShaderResourceView(0);
		parameters[1].InitAsShaderResourceView(1);
		parameters[2].InitAsShaderResourceView(2);
		parameters[3].InitAsDescriptorTable(1, &range);
		parameters[4].InitAsConstants(6, 0);
		CD3DX12_ROOT_SIGNATURE_DESC signature(5, parameters);
		winrt::com_ptr<ID3DBlob> blob, errors;
		winrt::com_ptr<ID3D12RootSignature> newRoot;
		winrt::com_ptr<ID3D12PipelineState> newPipeline;
		DX::ThrowIfFailed(D3D12SerializeRootSignature(&signature, D3D_ROOT_SIGNATURE_VERSION_1, blob.put(), errors.put()));
		DX::ThrowIfFailed(device->CreateRootSignature(0, blob->GetBufferPointer(), blob->GetBufferSize(), IID_PPV_ARGS(newRoot.put())));
		D3D12_COMPUTE_PIPELINE_STATE_DESC pso{};
		pso.pRootSignature = newRoot.get();
		pso.CS = { shader.data(), shader.size() };
		DX::ThrowIfFailed(device->CreateComputePipelineState(&pso, IID_PPV_ARGS(newPipeline.put())));
		owner = backend;
		DX::ThrowIfFailed(device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(producer.put())));
		producer->SetName(L"NativeComposite::OpaqueColorReady");
		newRoot->SetName(L"NativeComposite::OpaqueColorRoot");
		newPipeline->SetName(L"NativeComposite::OpaqueColorPipeline");
		root = std::move(newRoot);
		pipeline = std::move(newPipeline);
	}

	void FullNativeFinalColor::Poll(uint32_t frame)
	{
		if (current && current->frame != frame)
			current.reset();
		for (auto& slot : slots) {
			if (!slot)
				continue;
			if (slot->readyValue == UINT64_MAX && producer && owner.commandQueue &&
				producer->GetCompletedValue() != UINT64_MAX) {
				const auto rescue = ++producerValue;
				if (SUCCEEDED(owner.commandQueue->Signal(producer.get(), rescue)))
					slot->readyValue = rescue;
			}
			if (GpuFenceRetired(slot->readyFence.get(), slot->readyValue)) {
				slot->materialAllocation.reset();
				slot->direct.reset();
				slot->indirect.reset();
				if (slot->frame != frame && slot.use_count() == 1)
					slot->raster.reset();
			}
		}
	}

	std::shared_ptr<const FullNativeFinalColorFrame> FullNativeFinalColor::Get(uint32_t frame) const
	{
		return current && current->frame == frame && current->readyFence &&
			ValidProducerSignal(current->readyValue, current->readyFence->GetCompletedValue()) ? current : nullptr;
	}

	void FullNativeFinalColor::Compose(const GraphicsBackend& backend,
		std::shared_ptr<const NativeScreenProbe::MaterialFrame> material,
		std::shared_ptr<const DirectLightingFrame> direct, std::shared_ptr<const IndirectLightingFrame> indirect)
	{
		CS_GPU_PASS("NativeComposite::Opaque");
		if (GpuRetirementFailed()) return;
		if (!material || !material->IsCoherent(material->frame, material->width, material->height)) {
			if (globals::state && globals::state->frameCount % 120u == 0u)
				logger::warn("[NativeComposite] Opaque color has no coherent material publication");
			return;
		}
		const auto validLighting = [&](const auto& lighting) {
			return lighting && lighting->samples && lighting->readyFence &&
				lighting->frame == material->frame && lighting->width == material->width &&
				lighting->height == material->height &&
				ValidLayout(material->width, material->height, lighting->rowPitch, kLightingStride) &&
				lighting->samples->GetDesc().Width >= uint64_t(lighting->rowPitch) * lighting->height &&
				ValidProducerSignal(lighting->readyValue, lighting->readyFence->GetCompletedValue());
		};
		if (!validLighting(direct))
			direct.reset();
		if (!validLighting(indirect))
			indirect.reset();
		Poll(material->frame);
		if (Get(material->frame))
			return;
		current.reset();
		std::shared_ptr<FullNativeFinalColorFrame>* selected = nullptr;
		bool submitted = false;
		try {
			Initialize(backend);
			for (auto& slot : slots) {
				if (!slot || (slot.use_count() == 1 && GpuFenceRetired(slot->readyFence.get(), slot->readyValue))) {
					if (!selected || (slot && slot->width == material->width && slot->height == material->height))
						selected = &slot;
				}
			}
			if (!selected) {
				for (auto& slot : slots)
					if (slot.use_count() == 1 && slot->readyValue != UINT64_MAX &&
						(!selected || slot->readyValue < (*selected)->readyValue))
						selected = &slot;
				SharedFence completion;
				completion.fence12 = producer;
				if (!selected || !completion.CpuWait((*selected)->readyValue, SharedFence::kFenceTimeoutMs)) {
					selected = nullptr;
					throw std::runtime_error("Native opaque color slots are still in use");
				}
			}
			if (producer->GetCompletedValue() == UINT64_MAX)
				return;
			auto& slot = *selected;
			auto* device = backend.d3d12Device.get();
			if (!slot || slot->width != material->width || slot->height != material->height) {
				constexpr auto format = DXGI_FORMAT_R16G16B16A16_FLOAT;
				const auto desc = CD3DX12_RESOURCE_DESC::Tex2D(format, material->width, material->height, 1, 1, 1, 0, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS);
				const auto bytes = device->GetResourceAllocationInfo(0, 1, &desc).SizeInBytes;
				if (bytes == UINT64_MAX || bytes > budget.Query(device, 0).effectiveBytes)
					return;
				auto replacement = std::make_shared<FullNativeFinalColorFrame>();
				const CD3DX12_HEAP_PROPERTIES properties(D3D12_HEAP_TYPE_DEFAULT);
				DX::ThrowIfFailed(device->CreateCommittedResource(&properties, D3D12_HEAP_FLAG_NONE, &desc,
					D3D12_RESOURCE_STATE_COMMON, nullptr, IID_PPV_ARGS(replacement->color.put())));
				replacement->color->SetName(L"NativeComposite::FullNativeFinalColor");
				const D3D12_DESCRIPTOR_HEAP_DESC heap{ D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, 1, D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE, 0 };
				DX::ThrowIfFailed(device->CreateDescriptorHeap(&heap, IID_PPV_ARGS(replacement->descriptors.put())));
				replacement->descriptors->SetName(L"NativeComposite::OpaqueColorDescriptors");
				D3D12_UNORDERED_ACCESS_VIEW_DESC view{};
				view.Format = format;
				view.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D;
				device->CreateUnorderedAccessView(replacement->color.get(), nullptr, &view, replacement->descriptors->GetCPUDescriptorHandleForHeapStart());
				DX::ThrowIfFailed(device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(replacement->allocator.put())));
				replacement->allocator->SetName(L"NativeComposite::OpaqueColorAllocator");
				DX::ThrowIfFailed(device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, replacement->allocator.get(), pipeline.get(), IID_PPV_ARGS(replacement->commands.put())));
				replacement->commands->SetName(L"NativeComposite::OpaqueColorCommands");
				slot = std::move(replacement);
			} else {
				DX::ThrowIfFailed(slot->allocator->Reset());
				DX::ThrowIfFailed(slot->commands->Reset(slot->allocator.get(), pipeline.get()));
			}
			slot->frame = material->frame;
			slot->width = material->width;
			slot->height = material->height;
			slot->raster = material->raster;
			slot->scope = material->scope;
			slot->materialAllocation = material->allocation;
			slot->direct = std::move(direct);
			slot->indirect = std::move(indirect);
			slot->root = root;
			slot->pipeline = pipeline;
			slot->readyFence = producer;
			slot->readyValue = UINT64_MAX;
			auto* cmd = slot->commands.get();
			auto* texture = slot->color.get();
			ID3D12DescriptorHeap* heaps[]{ slot->descriptors.get() };
			cmd->SetDescriptorHeaps(1, heaps);
			cmd->SetComputeRootSignature(root.get());
			const auto materialAddress = material->samples->GetGPUVirtualAddress();
			cmd->SetComputeRootShaderResourceView(0, materialAddress);
			cmd->SetComputeRootShaderResourceView(1, slot->direct ? slot->direct->samples->GetGPUVirtualAddress() : materialAddress);
			cmd->SetComputeRootShaderResourceView(2, slot->indirect ? slot->indirect->samples->GetGPUVirtualAddress() : materialAddress);
			cmd->SetComputeRootDescriptorTable(3, slot->descriptors->GetGPUDescriptorHandleForHeapStart());
			const uint32_t constants[]{ slot->width, slot->height, material->rowPitch,
				slot->direct ? slot->direct->rowPitch : 0u, slot->indirect ? slot->indirect->rowPitch : 0u,
				material->diagnosticGates & DiagnosticGates::ViewMask };
			cmd->SetComputeRoot32BitConstants(4, std::size(constants), constants, 0);
			auto transition = CD3DX12_RESOURCE_BARRIER::Transition(texture, D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
			cmd->ResourceBarrier(1, &transition);
			cmd->Dispatch((slot->width + 7) / 8, (slot->height + 7) / 8, 1);
			transition = CD3DX12_RESOURCE_BARRIER::Transition(texture, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COMMON);
			cmd->ResourceBarrier(1, &transition);
			DX::ThrowIfFailed(cmd->Close());
			DX::ThrowIfFailed(WaitForPublishedFence(owner.commandQueue.get(), material->producerQueue.get(), material->producerFence.get(), material->producerValue));
			if (slot->direct)
				DX::ThrowIfFailed(WaitForPublishedFence(owner.commandQueue.get(), slot->direct->producerQueue.get(), slot->direct->readyFence.get(), slot->direct->readyValue));
			if (slot->indirect)
				DX::ThrowIfFailed(WaitForPublishedFence(owner.commandQueue.get(), slot->indirect->producerQueue.get(), slot->indirect->readyFence.get(), slot->indirect->readyValue));
			ID3D12CommandList* lists[]{ cmd };
			owner.commandQueue->ExecuteCommandLists(1, lists);
			submitted = true;
			const auto ready = ++producerValue;
			DX::ThrowIfFailed(owner.commandQueue->Signal(producer.get(), ready));
			slot->producerQueue = owner.commandQueue;
			slot->readyValue = ready;
			current = slot;
			if (slot->frame % 120u == 0u) logger::info("[D01] frame={} final color submitted fence={}", slot->frame, ready);
			failureLogged = false;
		} catch (...) {
			if (selected && *selected && !submitted)
				selected->reset();
			if (!failureLogged) {
				logger::warn("[NativeComposite] Full Native final color composition unavailable");
				failureLogged = true;
			}
		}
	}
}
