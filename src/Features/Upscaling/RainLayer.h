#pragma once

#include "Buffer.h"
#include "GraphicsInterop.h"
#include <memory>
#include "Utils/LazyShader.h"

/** @brief Keeps lit rain out of temporal reconstruction and composites it at display resolution. */
class RainLayer
{
public:
	/** @brief Redirects the current rain draw when all composite resources are available. */
	void CaptureDraw(ID3D11UnorderedAccessView* a_output);
	/** @brief Composites this frame's rain into the upscaler's output. */
	void Composite(ID3D11UnorderedAccessView* a_output);
	// The consumer command context retains this publication through its submission fence.
	struct NativeFrame
	{
		std::shared_ptr<WrappedResource> capture;
		winrt::com_ptr<ID3D12Device> device;
		winrt::com_ptr<ID3D12Resource> output;
		winrt::com_ptr<ID3D12RootSignature> root;
		winrt::com_ptr<ID3D12PipelineState> pipeline;
		winrt::com_ptr<ID3D12DescriptorHeap> descriptors;
	};
	/** @brief Record rain after the native provider, with output and capture in COMMON. */
	std::shared_ptr<const NativeFrame> RecordNative(ID3D12GraphicsCommandList* commands, ID3D12Resource* output, uint32_t width, uint32_t height);
	/** @brief Invalidates the composite shader and its cached failure. */
	void ClearShaderCache();

private:
	struct CompositeData
	{
		uint32_t sceneLinear;
		uint32_t padding[3]{};
	};
	static_assert(sizeof(CompositeData) == 16);

	bool PrepareResources(ID3D11UnorderedAccessView* a_output, bool native);

	std::unique_ptr<Texture2D> texture;
	std::shared_ptr<WrappedResource> nativeCapture;
	D3D11_TEXTURE2D_DESC nativeCaptureDesc{};
	std::weak_ptr<NativeFrame> nativeComposite;
	bool capturedNative = false;
	std::unique_ptr<ConstantBuffer> compositeCB;
	winrt::com_ptr<ID3D11Device> typedUavLoadDevice;
	DXGI_FORMAT typedUavLoadFormat = DXGI_FORMAT_UNKNOWN;
	bool typedUavLoadSupported = false;
	winrt::com_ptr<ID3D11BlendState> additiveBlend;
	winrt::com_ptr<ID3D11BlendState> alphaBlend;
	Util::LazyShader<ID3D11ComputeShader> compositeCS;
	CompositeData data{};
	uint32_t frame = UINT32_MAX;
	bool gammaEncoded = false;
	bool pending = false;
	bool failed = false;
	bool nativeFailed = false;
};
