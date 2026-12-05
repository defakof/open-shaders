#pragma once

#include "DX12NativeIndirectLighting.h"

namespace DX12Native
{
	/** @brief Linear Rec.709 native radiance. Alpha: 0 invalid receiver; 1 valid contribution(s); 2 owned receiver with no available contribution. */
	struct FullNativeFinalColorFrame
	{
		std::shared_ptr<const void> materialAllocation;
		std::shared_ptr<const DirectLightingFrame> direct;
		std::shared_ptr<const IndirectLightingFrame> indirect;
		decltype(NativeScreenProbe::MaterialFrame::raster) raster;
		decltype(NativeScreenProbe::MaterialFrame::scope) scope;
		winrt::com_ptr<ID3D12Resource> color;
		winrt::com_ptr<ID3D12DescriptorHeap> descriptors;
		winrt::com_ptr<ID3D12CommandAllocator> allocator;
		winrt::com_ptr<ID3D12GraphicsCommandList> commands;
		winrt::com_ptr<ID3D12RootSignature> root;
		winrt::com_ptr<ID3D12PipelineState> pipeline;
		winrt::com_ptr<ID3D12CommandQueue> producerQueue;
		winrt::com_ptr<ID3D12Fence> readyFence;
		uint64_t readyValue = 0;
		uint32_t frame = 0, width = 0, height = 0;
	};

	class FullNativeFinalColor
	{
	public:
		~FullNativeFinalColor();
		void Poll(uint32_t frame);
		void Compose(const GraphicsBackend& backend, std::shared_ptr<const NativeScreenProbe::MaterialFrame> material,
			std::shared_ptr<const DirectLightingFrame> direct, std::shared_ptr<const IndirectLightingFrame> indirect);
		std::shared_ptr<const FullNativeFinalColorFrame> Get(uint32_t frame) const;
	private:
		void Initialize(const GraphicsBackend& backend);
		GraphicsBackend owner;
		VideoMemoryBudget budget;
		winrt::com_ptr<ID3D12Fence> producer;
		uint64_t producerValue = 0;
		winrt::com_ptr<ID3D12RootSignature> root;
		winrt::com_ptr<ID3D12PipelineState> pipeline;
		std::array<std::shared_ptr<FullNativeFinalColorFrame>, 3> slots;
		std::shared_ptr<FullNativeFinalColorFrame> current;
		bool failureLogged = false;
	};
}
