#include "DX12NativeComposite.h"
#include "DX12Control.h"
#include "DX12GpuRetirement.h"
#include "State.h"
#include "Utils/TracyZones.h"

#include "Features/DX12/DX12NativeScene.h"
#include "Globals.h"
#include "GpuPass.h"
#include "PCH.h"
#include "Utils/D3D.h"
#include "Utils/FileSystem.h"

#include <algorithm>
#include <array>
#include <directx/d3dx12.h>
#include <limits>
#include <ranges>
#include <stdexcept>
#include <utility>

namespace DX12Native
{
	namespace
	{
		constexpr uint64_t kSlotOverheadBytes = 2 * VideoMemoryBudget::kMiB;
	}

	std::shared_ptr<const NativeComposite::Frame> NativeComposite::Capture(
		ID3D11Device5* device11, ID3D11DeviceContext4* context11,
		ID3D12Device* device12, ID3D12CommandQueue* queue, ID3D11Texture2D* source,
		uint32_t frame, uint32_t width, uint32_t height)
	{
		if (!device11 || !context11 || !device12 || !queue || !source || !width || !height ||
			!GraphicsBackend::CheckNativeDeviceHealth(device12, device11))
			return {};
		winrt::com_ptr<ID3D11Device> sourceDevice;
		source->GetDevice(sourceDevice.put());
		winrt::com_ptr<ID3D12Device> queueDevice;
		if (sourceDevice.get() != device11 ||
			FAILED(queue->GetDevice(IID_PPV_ARGS(queueDevice.put()))) ||
			queueDevice.get() != device12 ||
			queue->GetDesc().Type != D3D12_COMMAND_LIST_TYPE_DIRECT)
			return {};

		D3D11_TEXTURE2D_DESC desc{};
		source->GetDesc(&desc);
		if (desc.ArraySize != 1 || desc.MipLevels != 1 || desc.SampleDesc.Count != 1 ||
			desc.Width < width || desc.Height < height || desc.Format == DXGI_FORMAT_UNKNOWN)
			return {};
		D3D12_FEATURE_DATA_FORMAT_SUPPORT support{ desc.Format };
		if (FAILED(device12->CheckFeatureSupport(D3D12_FEATURE_FORMAT_SUPPORT, &support, sizeof(support))) ||
			!(support.Support1 & D3D12_FORMAT_SUPPORT1_SHADER_SAMPLE))
			return {};
		Slot* slot = nullptr;
		for (auto& candidate : slots) {
			if (!candidate)
				candidate = std::make_unique<Slot>();
			auto& value = *candidate;
			if (value.untracked || (value.frame && value.frame.use_count() != 1))
				continue;
			if (value.frame && value.frame->producerValue) {
				const uint64_t completed = value.fence.fence12 ? value.fence.fence12->GetCompletedValue() : UINT64_MAX;
				if (completed == UINT64_MAX || completed < value.frame->producerValue)
					continue;
			}
			std::erase_if(value.consumers, [](const auto& consumer) {
				const auto completed = consumer.first ? consumer.first->GetCompletedValue() : UINT64_MAX;
				return completed != UINT64_MAX && completed >= consumer.second;
			});
			if (value.consumers.empty()) {
				slot = &value;
				break;
			}
		}
		if (!slot)
			return {};

		bool producerSignalled = false;
		bool submitted = false;
		try {
			const bool recreate = !slot->frame || slot->device != device12 ||
			                      slot->device11 != device11 || slot->sourceDesc.Width != desc.Width ||
			                      slot->sourceDesc.Height != desc.Height || slot->sourceDesc.Format != desc.Format;
			if (recreate) {
				// Reuse open-RT's two-image, four-slot DXGI budget and lifetime policy.
				const auto allocationDesc = CD3DX12_RESOURCE_DESC::Tex2D(desc.Format,
					desc.Width, desc.Height, 1, 1, 1, 0,
					D3D12_RESOURCE_FLAG_NONE);
				const auto allocation = device12->GetResourceAllocationInfo(0, 1, &allocationDesc).SizeInBytes;
				constexpr uint64_t imageCount = 2;
				if (allocation == UINT64_MAX || allocation > (UINT64_MAX - kSlotOverheadBytes) / imageCount)
					throw std::runtime_error("Composite allocation size unsupported");
				const uint64_t required = allocation * imageCount + kSlotOverheadBytes;
				uint64_t retained = 0;
				for (const auto& candidate : slots)
					if (candidate && candidate.get() != slot) {
						if (retained > UINT64_MAX - candidate->frameBytes)
							throw std::runtime_error("Composite retained size overflow");
						retained += candidate->frameBytes;
					}
				const uint64_t current = slot->frameBytes;
				const uint64_t tracked = retained > UINT64_MAX - current ? UINT64_MAX : retained + current;
				const auto before = videoBudget.Query(device12, tracked);
				const uint64_t allowance = before.effectiveBytes;
				if (required > allowance || tracked > allowance - required)
					throw std::runtime_error("Composite frame allocation deferred by DXGI memory budget");

				auto replacement = std::make_unique<Slot>();
				replacement->frameBytes = required;
				replacement->frame = std::make_shared<Frame>();
				replacement->device = device12;
				replacement->device11 = device11;
				replacement->sourceDesc = desc;
				auto sharedDesc = desc;
				sharedDesc.Usage = D3D11_USAGE_DEFAULT;
				sharedDesc.BindFlags = 0;
				sharedDesc.CPUAccessFlags = 0;
				sharedDesc.MiscFlags = 0;
				replacement->shared = std::make_unique<WrappedResource>(sharedDesc, device11, device12, "NativeComposite::RasterInput");
				replacement->fence.Create(device12, device11, "NativeComposite::Fence");
				DX::ThrowIfFailed(device12->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(replacement->allocator.put())));
				DX::ThrowIfFailed(device12->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT,
					replacement->allocator.get(), nullptr, IID_PPV_ARGS(replacement->commands.put())));
				DX::ThrowIfFailed(replacement->commands->Close());
				const auto heap = CD3DX12_HEAP_PROPERTIES(D3D12_HEAP_TYPE_DEFAULT);
				const auto texture = CD3DX12_RESOURCE_DESC::Tex2D(desc.Format,
					desc.Width, desc.Height, 1, 1, 1, 0,
					D3D12_RESOURCE_FLAG_NONE);
				DX::ThrowIfFailed(device12->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE,
					&texture, D3D12_RESOURCE_STATE_COMMON, nullptr,
					IID_PPV_ARGS(replacement->frame->color.put())));
				replacement->frame->color->SetName(L"NativeComposite::FinalSceneDX12");
				*slot = std::move(*replacement);
				logger::info("[NativeComposite] {}x{} slot: {} images, {} MiB; DXGI local usage {} MiB before, {} MiB after, of {} MiB",
					desc.Width, desc.Height, imageCount, required / VideoMemoryBudget::kMiB, before.localUsage / VideoMemoryBudget::kMiB,
					videoBudget.Query(device12, tracked + required).localUsage / VideoMemoryBudget::kMiB, before.localBudget / VideoMemoryBudget::kMiB);
			}

			slot->frame->valid = false;
			slot->frame->producerFence = nullptr;
			slot->frame->producerValue = 0;
			producerSignalled = true;
			context11->CopyResource(slot->shared->resource11, source);
			const uint64_t inputValue = slot->fence.Next();
			DX::ThrowIfFailed(context11->Signal(slot->fence.fence11.get(), inputValue));
			DX::ThrowIfFailed(queue->Wait(slot->fence.fence12.get(), inputValue));
			DX::ThrowIfFailed(slot->allocator->Reset());
			DX::ThrowIfFailed(slot->commands->Reset(slot->allocator.get(), nullptr));
			const std::array barriers{
				CD3DX12_RESOURCE_BARRIER::Transition(slot->shared->resource.get(), D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_COPY_SOURCE),
				CD3DX12_RESOURCE_BARRIER::Transition(slot->frame->color.get(), D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_COPY_DEST)
			};
			slot->commands->ResourceBarrier(static_cast<UINT>(barriers.size()), barriers.data());
			const auto dst = CD3DX12_TEXTURE_COPY_LOCATION(slot->frame->color.get(), 0);
			const auto src = CD3DX12_TEXTURE_COPY_LOCATION(slot->shared->resource.get(), 0);
			const D3D12_BOX box{ 0, 0, 0, width, height, 1 };
			slot->commands->CopyTextureRegion(&dst, 0, 0, 0, &src, &box);
			const std::array endCopy{
				CD3DX12_RESOURCE_BARRIER::Transition(slot->shared->resource.get(), D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_COMMON),
				CD3DX12_RESOURCE_BARRIER::Transition(slot->frame->color.get(), D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_COMMON)
			};
			slot->commands->ResourceBarrier(static_cast<UINT>(endCopy.size()), endCopy.data());

			DX::ThrowIfFailed(slot->commands->Close());
			const uint64_t done = slot->fence.Next();
			ID3D12CommandList* lists[]{ slot->commands.get() };
			queue->ExecuteCommandLists(1, lists);
			submitted = true;
			DX::ThrowIfFailed(queue->Signal(slot->fence.fence12.get(), done));
			auto& output = *slot->frame;
			output.producerFence = slot->fence.fence12;
			output.producerValue = done;
			output.frame = frame;
			output.width = width;
			output.height = height;
			output.format = desc.Format;
			output.valid = true;
			captureFailureLogged = false;
			return slot->frame;
		} catch (...) {
			if (submitted && slot->fence.fence12) {
				// The command list was queued. A tail Signal on that queue tracks
				// its completion even when the original Signal failed.
				const uint64_t tail = slot->fence.Next();
				if (const HRESULT hr = queue->Signal(slot->fence.fence12.get(), tail); SUCCEEDED(hr)) {
					slot->frame->producerFence = slot->fence.fence12;
					slot->frame->producerValue = tail;
				} else {
					slot->untracked = true;
					logger::warn("[NativeComposite] DX12 recovery signal failed; retaining slot: {}", DX::com_exception(hr).what());
				}
			} else if (producerSignalled && slot->fence.fence11) {
				// No DX12 work was submitted, but the DX11 copy may still be
				// pending. Fence it before allowing this slot to be recycled.
				const uint64_t tail = slot->fence.Next();
				if (const HRESULT hr = context11->Signal(slot->fence.fence11.get(), tail); SUCCEEDED(hr)) {
					context11->Flush();
					slot->frame->producerFence = slot->fence.fence12;
					slot->frame->producerValue = tail;
				} else {
					slot->untracked = true;
					logger::warn("[NativeComposite] DX11 recovery signal failed; retaining slot: {}", DX::com_exception(hr).what());
				}
			}
			if (!std::exchange(captureFailureLogged, true)) {
				logger::warn("[NativeComposite] Capture failed, the frame keeps its plain color: {}", Util::DescribeCurrentD3DException());
			}
			return {};
		}
	}

	void NativeComposite::ComposeFullNative(const GraphicsBackend& backend,
		std::shared_ptr<const NativeScreenProbe::MaterialFrame> material,
		std::shared_ptr<const DirectLightingFrame> direct, std::shared_ptr<const IndirectLightingFrame> indirect)
	{
		// Material/emission publication must not depend on either lighting producer.
		if (!globals::features::dx12Control.WantsMaterialPreparation() || !material)
			return;
		if (!fullNativeFinalColor)
			fullNativeFinalColor = std::make_unique<FullNativeFinalColor>();
		fullNativeFinalColor->Compose(backend, std::move(material), std::move(direct), std::move(indirect));
	}

	std::shared_ptr<const FullNativeFinalColorFrame> NativeComposite::GetFullNativeFinalColor(uint32_t frame) const
	{
		return fullNativeFinalColor ? fullNativeFinalColor->Get(frame) : nullptr;
	}

	std::shared_ptr<const NativeComposite::Frame> NativeComposite::FinishForward()
	{
		auto world = forward.Finish();
		if (!world) return {};
		auto frame = std::make_shared<Frame>();
		frame->color = world->color;
		frame->producerFence = world->fence;
		frame->producerValue = world->ready;
		frame->frame = world->frame;
		frame->width = world->width;
		frame->height = world->height;
		frame->format = DXGI_FORMAT_R16G16B16A16_FLOAT;
		frame->valid = true;
		frame->nativeWorld = std::move(world);
		return frame;
	}

	bool NativeComposite::Retain(const std::shared_ptr<const Frame>& frame, ID3D12Fence* fence, uint64_t value)
	{
		if (!frame || !fence || !value)
			return false;
		if (frame->nativeWorld)
			return forward.Retain(frame->nativeWorld, fence, value);
		for (auto& slot : slots) {
			if (slot && slot->frame == frame) {
				winrt::com_ptr<ID3D12Fence> keep;
				keep.copy_from(fence);
				slot->consumers.emplace_back(std::move(keep), value);
				return true;
			}
		}
		return false;
	}

	NativeComposite::~NativeComposite()
	{
		for (auto& slot : slots) {
			if (!slot)
				continue;
			std::vector<FenceDependency> dependencies;
			if (slot->untracked)
				dependencies.push_back(FencePoint(slot->fence.fence12.get(), UINT64_MAX));
			else if (slot->frame)
				dependencies.push_back(FencePoint(slot->fence.fence12.get(), slot->frame->producerValue));
			for (const auto& consumer : slot->consumers)
				dependencies.push_back({ consumer.first, consumer.second });
			winrt::com_ptr<ID3D12Device> device;
			if (slot->fence.fence12)
				(void)slot->fence.fence12->GetDevice(IID_PPV_ARGS(device.put()));
			// Borrowed Frame objects independently own their published color and
			// fence. With no slot reuse after destruction, only submitted GPU
			// dependencies require retaining the other slot resources.
			RetireAfterFences(std::move(slot), std::move(device), std::move(dependencies));
		}
	}
}
