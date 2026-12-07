#pragma once

#include "GraphicsBackend.h"
#include "GraphicsInterop.h"
#include "VideoMemoryBudget.h"

#include <array>
#include <cstdint>
#include <memory>
#include <optional>

namespace DX12Native
{
	// Owns the Full Native opaque color handoff independently of upscaling and presentation.
	class NativeComposite
	{
	public:
		static NativeComposite& Get();
		void CompositeOpaque(ID3D11Texture2D* main, uint32_t width, uint32_t height);

	private:
		enum class Outcome : uint32_t
		{
			Published,
			UnsupportedInput,
			Busy,
			BudgetDeferred,
			Disabled
		};

		struct Slot
		{
			std::unique_ptr<WrappedResource> input, output;
			winrt::com_ptr<ID3D12DescriptorHeap> descriptors;
			winrt::com_ptr<ID3D12CommandAllocator> allocator;
			winrt::com_ptr<ID3D12GraphicsCommandList> commands;
			uint32_t width = 0, height = 0;
			DXGI_FORMAT format = DXGI_FORMAT_UNKNOWN;
			uint64_t consumed = 0, allocationBytes = 0;
#ifdef TRACY_ENABLE
			winrt::com_ptr<ID3D12QueryHeap> timestamps;
			winrt::com_ptr<ID3D12Resource> timestampReadback;
			bool timingPending = false;
#endif
		};

		void Initialize();
		void ObserveRetirement();
		Slot* AcquireSlot(uint32_t width, uint32_t height, DXGI_FORMAT format);
		std::unique_ptr<Slot> CreateSlot(uint32_t width, uint32_t height, DXGI_FORMAT format, uint64_t bytes);
		uint64_t TrackedBytes() const;
		void Report(Outcome outcome) const;

		std::optional<GraphicsBackend> backend;
		winrt::com_ptr<ID3D12RootSignature> root;
		winrt::com_ptr<ID3D12PipelineState> pipeline;
		SharedFence fence;
		VideoMemoryBudget budget;
		std::array<std::unique_ptr<Slot>, 3> slots;
		uint64_t timestampFrequency = 0;
		bool disabled = false, budgetDeferred = false, loggedUnsupported = false;
	};
}
