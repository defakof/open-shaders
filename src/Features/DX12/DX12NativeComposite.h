#pragma once

#include "DX12NativeShadowTrace.h"
#include "DX12FullNativeReconstruction.h"
#include "DX12FullNativeFinalColor.h"
#include "GraphicsInterop.h"
#include "NativeShadowHistory.h"
#include "VideoMemoryBudget.h"

#include <array>
#include <atomic>
#include <memory>
#include <vector>

namespace DX12Native
{
	// Submission state, not a guarantee that presentation has consumed the frame.
	enum class CompositeShadowResult : uint8_t
	{
		NotCaptured,
		NoMask,
		Rejected,
		Submitted,
		Failed
	};
	inline std::atomic<CompositeShadowResult> lastCompositeShadowResult{ CompositeShadowResult::NotCaptured };
	inline std::atomic<bool> compositeShadowDebugView{ false };
	// Session-only opaque isolation experiment, not a complete forward renderer.
	inline std::atomic<bool> opaqueOnlyUpscaleDiagnostic{ false };

	/** @brief Native Composite owns the final pre-upscale DX12 color, as in open-RT. */
	class NativeComposite
	{
	public:
		enum class Transfer
		{
			Unknown,
			Linear,
			LegacyScene
		};

		struct Frame
		{
			winrt::com_ptr<ID3D12Resource> color;
			// Optional RG32F: reconstructed visibility and receiver distance (zero if invalid).
			winrt::com_ptr<ID3D12Resource> reconstructedShadowMask;
			winrt::com_ptr<ID3D12Fence> producerFence;
			uint64_t producerValue = 0;
			uint32_t frame = 0, width = 0, height = 0;
			DXGI_FORMAT format = DXGI_FORMAT_UNKNOWN;
			bool valid = false;
			bool opaqueOnly = false;
			// Keep the originating pooled publication alive through all consumer fences.
			std::shared_ptr<const FullNativeFinalColorFrame> nativeOpaqueOwner;
		};

		std::shared_ptr<const Frame> Capture(ID3D11Device5* device11,
			ID3D11DeviceContext4* context11, ID3D12Device* device12,
			ID3D12CommandQueue* queue, ID3D11Texture2D* source,
			uint32_t frame, uint32_t width, uint32_t height, Transfer transfer,
			const std::shared_ptr<const ShadowMaskFrame>& shadow,
			bool returnColorToDX11, bool publishReconstructedMask = false);
		std::shared_ptr<const Frame> PublishNativeOpaque(uint32_t engineFrame, uint32_t pluginFrame, uint32_t width, uint32_t height, ID3D12Device* device);
		bool Retain(const std::shared_ptr<const Frame>& frame, ID3D12Fence* fence, uint64_t value);
		void ReconstructFullNative(const GraphicsBackend& backend,
			std::shared_ptr<const NativeScreenProbe::MaterialFrame> material,
			std::shared_ptr<const DirectLightingFrame> direct, std::shared_ptr<const IndirectLightingFrame> indirect,
			uint32_t pluginFrame, bool resetHistory);
		std::shared_ptr<const FullNativeReconstructionFrame> GetFullNativeReconstruction(uint32_t frame) const;
		void PollFullNative(uint32_t frame)
		{
			RetireCompletedInputs();
			if (fullNativeFinalColor) fullNativeFinalColor->Poll(frame);
			if (fullNativeReconstruction) fullNativeReconstruction->Poll(frame);
		}
		void ResetFullNative() { fullNativeFinalColor.reset(); fullNativeReconstruction.reset(); }
		bool ApplyFullNativeOpaque(uint32_t frame, ID3D11UnorderedAccessView* target);
		std::shared_ptr<const FullNativeFinalColorFrame> GetFullNativeFinalColor(uint32_t frame) const;
		~NativeComposite();
		/** @brief Release completed input publications on the render thread. */
		void RetireCompletedInputs();
		/** @brief Invalidate temporal visibility on a scene/session transition. */
		void ResetShadowHistory() { historyEpoch.fetch_add(1, std::memory_order_relaxed); }
		/** @brief Allow a new initialization attempt after a scene reset. */
		void ResetFailures()
		{
			for (auto& variant : shadowVariants)
				variant.failedDevice = nullptr;
			captureFailureLogged = false;
		}

	private:
		struct History
		{
			winrt::com_ptr<ID3D12Resource> texture;
			ShadowHistoryStamp stamp;
			ID3D12Device* device = nullptr;
			ID3D12CommandQueue* queue = nullptr;
			uint64_t bytes = 0;
		};
		std::atomic<uint64_t> historyEpoch{ 0 };
		std::shared_ptr<const History> latestHistory;
		bool historyFailureLogged = false;

		struct Slot
		{
			std::shared_ptr<Frame> frame;
			// Retain producer textures until the composite GPU work completes.
			std::shared_ptr<const ShadowMaskFrame> shadowInput;
			std::shared_ptr<const RasterFrame> rasterInput;
			std::shared_ptr<const History> historyInput;
			std::shared_ptr<History> historyOutput;
			bool rtDescriptors = false;
			winrt::com_ptr<ID3D12Resource> reconstructedMask;
			uint32_t maskWidth = 0, maskHeight = 0;
			std::unique_ptr<WrappedResource> shared;
			std::unique_ptr<WrappedResource> returned;
			winrt::com_ptr<ID3D12CommandAllocator> allocator;
			winrt::com_ptr<ID3D12GraphicsCommandList> commands;
			winrt::com_ptr<ID3D12DescriptorHeap> shadowDescriptors;
			winrt::com_ptr<ID3D12RootSignature> shadowRoot;
			winrt::com_ptr<ID3D12PipelineState> shadowPipeline;
			SharedFence fence;
			std::vector<std::pair<winrt::com_ptr<ID3D12Fence>, uint64_t>> consumers;
			ID3D12Device* device = nullptr;
			ID3D11Device* device11 = nullptr;
			D3D11_TEXTURE2D_DESC sourceDesc{};
			bool supportsShadow = false, hasReturn = false, untracked = false;
			uint64_t frameBytes = 0;
		};

		std::array<std::unique_ptr<Slot>, 4> slots;
		struct NativeOpaqueLease {
			std::shared_ptr<Frame> frame;
			std::vector<std::pair<winrt::com_ptr<ID3D12Fence>, uint64_t>> consumers;
		};
		std::array<std::unique_ptr<NativeOpaqueLease>, 4> nativeOpaqueLeases;
		std::unique_ptr<FullNativeReconstruction> fullNativeReconstruction;
		std::unique_ptr<FullNativeFinalColor> fullNativeFinalColor;
		struct ShadowVariantState
		{
			winrt::com_ptr<ID3D12RootSignature> root;
			winrt::com_ptr<ID3D12PipelineState> pipeline;
			ID3D12Device* device = nullptr;
			winrt::com_ptr<ID3D12Device> failedDevice;
		};
		std::array<ShadowVariantState, kShadowVariantCount> shadowVariants;
		VideoMemoryBudget videoBudget;
		bool captureFailureLogged = false;
		bool InitializeShadow(ID3D12Device* device, uint32_t variant);
	};
}
