#pragma once

#include "GraphicsInterop.h"
#include "Features/DX12/VideoMemoryBudget.h"
#include <memory>

class NativeRefraction
{
public:
	struct Resources
	{
		std::shared_ptr<WrappedResource> normals;
		winrt::com_ptr<ID3D12Resource> source, output;
		winrt::com_ptr<ID3D12Device> device;
		winrt::com_ptr<ID3D12RootSignature> root;
		winrt::com_ptr<ID3D12PipelineState> pipeline;
		winrt::com_ptr<ID3D12DescriptorHeap> descriptors;
		uint32_t renderWidth = 0, renderHeight = 0, width = 0, height = 0;
		DXGI_FORMAT normalFormat = DXGI_FORMAT_UNKNOWN;
	};
	struct Frame
	{
		std::shared_ptr<Resources> resources;
		float jitterX = 0, jitterY = 0, scale = 1;
	};
	// Acquire the raster mask before the provider signals its DX11 producer fence.
	// Retain the returned frame on the provider command context until completion.
	std::shared_ptr<const Frame> Acquire(ID3D12Resource* output, uint32_t renderWidth, uint32_t renderHeight, uint32_t width, uint32_t height);
	// Record after rain. Output enters and leaves COMMON; the existing output allocation remains authoritative.
	static void Record(ID3D12GraphicsCommandList* commands, const Frame& frame);
	void Reset() { cached.reset(); }
private:
	std::weak_ptr<Resources> cached;
	DX12Native::VideoMemoryBudget budget;
};
