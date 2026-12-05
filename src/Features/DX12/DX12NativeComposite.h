#pragma once

#include "DX12FullNativeFinalColor.h"
#include "DX12NativeForward.h"
#include "GraphicsInterop.h"
#include "VideoMemoryBudget.h"

#include <array>
#include <atomic>
#include <memory>
#include <vector>

namespace DX12Native
{
	/** @brief Native Composite owns the final pre-upscale DX12 color, as in open-RT. */
	class NativeComposite
	{
	public:
		struct Frame
		{
			winrt::com_ptr<ID3D12Resource> color;
			winrt::com_ptr<ID3D12Fence> producerFence;
			uint64_t producerValue = 0;
			uint32_t frame = 0, width = 0, height = 0;
			DXGI_FORMAT format = DXGI_FORMAT_UNKNOWN;
			bool valid = false;
			std::shared_ptr<const NativeForward::Frame> nativeWorld;
		};

		std::shared_ptr<const Frame> Capture(ID3D11Device5* device11,
			ID3D11DeviceContext4* context11, ID3D12Device* device12,
			ID3D12CommandQueue* queue, ID3D11Texture2D* source,
			uint32_t frame, uint32_t width, uint32_t height);
		bool Retain(const std::shared_ptr<const Frame>& frame, ID3D12Fence* fence, uint64_t value);
		NativeForward forward;
		std::shared_ptr<const Frame> FinishForward();
		void ComposeFullNative(const GraphicsBackend& backend,
			std::shared_ptr<const NativeScreenProbe::MaterialFrame> material,
			std::shared_ptr<const DirectLightingFrame> direct, std::shared_ptr<const IndirectLightingFrame> indirect);
		std::shared_ptr<const FullNativeFinalColorFrame> GetFullNativeFinalColor(uint32_t frame) const;
		void PollFullNative(uint32_t frame) { if (fullNativeFinalColor) fullNativeFinalColor->Poll(frame); }
		void ResetFullNative() { fullNativeFinalColor.reset(); }
		~NativeComposite();
		void ResetFailures() { captureFailureLogged = false; }

	private:
		struct Slot
		{
			std::shared_ptr<Frame> frame;
			std::unique_ptr<WrappedResource> shared;
			winrt::com_ptr<ID3D12CommandAllocator> allocator;
			winrt::com_ptr<ID3D12GraphicsCommandList> commands;
			SharedFence fence;
			std::vector<std::pair<winrt::com_ptr<ID3D12Fence>, uint64_t>> consumers;
			ID3D12Device* device = nullptr;
			ID3D11Device* device11 = nullptr;
			D3D11_TEXTURE2D_DESC sourceDesc{};
			bool untracked = false;
			uint64_t frameBytes = 0;
		};

		std::array<std::unique_ptr<Slot>, 4> slots;
		std::unique_ptr<FullNativeFinalColor> fullNativeFinalColor;
		VideoMemoryBudget videoBudget;
		bool captureFailureLogged = false;
	};
}
