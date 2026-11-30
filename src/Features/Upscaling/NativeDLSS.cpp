#include "NativeDLSS.h"
#include "WorldCameraLookup.h"

#include <algorithm>
#include <cmath>
#include <cstring>
#include <directx/d3dx12.h>
#include <format>
#include <stdexcept>
#include <string_view>
#include <utility>
#include <vector>

#include "../../GpuPass.h"
#include "../../Feature.h"
#include "../../Util.h"
#include "../../Utils/FileSystem.h"
#include "../DX12/DX12Control.h"
#include "../DX12/DX12GpuRetirement.h"
#include "../Upscaling.h"

bool NativeDLSS::Upscale(ID3D11Resource* a_colorOut, ID3D11Resource* a_motionVectors, ID3D11Resource* a_reactiveMask,
	ID3D11Resource* a_transparencyMask, const sl::Extent& a_extentIn, const sl::Extent& a_extentOut)
{
	const bool resumed = !active;
	active = false;
	if (!globals::features::dx12Control.IsActive())
		return false;
	if (globals::features::dx12Control.RequiresNativeUpscaler()) {
		const auto& device = globals::features::upscaling.dx12SwapChain.d3d12Device;
		if (!device || FAILED(device->GetDeviceRemovedReason()))
			return false;
	}
	if (resetPending) {
		ServiceReset();
		if (resetPending)
			return false;
	}
	auto& upscaling = globals::features::upscaling;
	auto* state = globals::state;
	const auto composite = upscaling.nativeCompositeFrame;
	auto* typedDepth = upscaling.typedDepthTexture;
	if (!failure.empty() || globals::game::isVR || !state || !typedDepth || !a_colorOut || !a_motionVectors ||
		!a_reactiveMask || !a_transparencyMask || !composite || !composite->valid || !composite->color ||
		!composite->producerFence || !composite->producerValue || composite->frame != state->frameCount ||
		composite->width != a_extentIn.width || composite->height != a_extentIn.height)
		return false;

	const auto prepared = upscaling.nativePreparedFrame;
	if (globals::features::dx12Control.UsesExclusiveMaterials() &&
		(!prepared || !prepared->MatchesColor(composite) ||
			!prepared->MatchesInputs(state->frameCount,a_extentIn.width,a_extentIn.height,
				{typedDepth->resource.get(),a_motionVectors,a_reactiveMask,a_transparencyMask}) ||
			prepared->displayWidth != a_extentOut.width || prepared->displayHeight != a_extentOut.height))
		return false;

	// Camera absence is a per-frame input failure, not a provider fault.
	if (globals::features::dx12Control.UsesExclusiveMaterials() && state->worldRenderedThisFrame &&
		(!prepared || !prepared->world) && !UpscalingCamera::GetWorldCameraFrame())
		return false;

	const auto covers = [](ID3D11Resource* resource, uint32_t w, uint32_t h) {
		winrt::com_ptr<ID3D11Texture2D> texture;
		if (!resource || FAILED(resource->QueryInterface(IID_PPV_ARGS(texture.put())))) return false;
		D3D11_TEXTURE2D_DESC d{};
		texture->GetDesc(&d);
		return w && h && d.Width >= w && d.Height >= h && d.ArraySize == 1 && d.SampleDesc.Count == 1;
	};
	if (!covers(typedDepth->resource.get(),a_extentIn.width,a_extentIn.height) ||
		!covers(a_motionVectors,a_extentIn.width,a_extentIn.height) ||
		!covers(a_reactiveMask,a_extentIn.width,a_extentIn.height) ||
		!covers(a_transparencyMask,a_extentIn.width,a_extentIn.height) ||
		!covers(a_colorOut,a_extentOut.width,a_extentOut.height)) return false;

	if (!EnsureStreamline() || !EnsureCommandContexts())
		return false;

	auto& swapChain = upscaling.dx12SwapChain;
	auto& streamline = upscaling.streamlineDX12;
	auto* context11 = swapChain.d3d11Context.get();
	auto* queue = swapChain.commandQueue.get();

	CS_GPU_PASS("Upscaling::NativeDLSS");

	CommandContext* commandContext = nullptr;
	bool retained = false;
	bool submitted = false;
	const auto abandon = [&](std::string_view a_reason) {
		// A retained composite or a submitted list must see a signal past it, or its slot and allocator stay busy.
		if ((retained || submitted) && !(commandContext && commandContext->fenceValue)) {
			try {
				const uint64_t rescue = fence.Next();
				DX::ThrowIfFailed(queue->Signal(fence.fence12.get(), rescue));
				if (submitted && commandContext)
					commandContext->fenceValue = rescue;
				lastSubmitted = rescue;
				if (submitted) DX::ThrowIfFailed(context11->Wait(fence.fence11.get(), rescue));
			} catch (...) {
				lastSubmitted = DX12Native::kUntrackedFenceValue;
				if (submitted && commandContext)
					commandContext->fenceValue = DX12Native::kUntrackedFenceValue;
				logger::error("[Upscaling] Native DLSS rescue fence signal failed; retaining untracked GPU work");
			}
		}
		Latch(std::format("the DX12 DLSS dispatch threw: {}", a_reason));
		return false;
	};
	try {
		const std::array<ID3D11Resource*, kSharedCount> sources{ typedDepth->resource.get(), a_motionVectors, a_reactiveMask, a_transparencyMask, a_colorOut };
		if (!EnsureSharedResources(sources))
			return false;

		const bool sharpen = globals::features::dx12Control.UsesExclusiveMaterials() && upscaling.IsDlssSharpeningEnabled();
		if (sharpen && !EnsureRCAS())
			return false;
		if (!sharpen)
			rcasResources.reset();

		commandContext = AcquireCommandContext();
		if (!commandContext)
			return false;

		const FeatureKey key{ upscaling.settings.qualityMode, upscaling.settings.presetDLSS, a_extentOut.width, a_extentOut.height };
		if (featureKey && *featureKey != key) {
			// Streamline releases a replaced DLSS feature only from its present hook, which this instance lacks outside DLSS-G.
			if (!SubmittedComplete())
				return false;
			streamline.DestroyDLSSResources();
		}
		featureKey = key;

		// RCAS uses the exact same exposure and slider contract as the DX11 pass.
		struct RCASConstants {
			float sharpness, luminanceMin, luminanceMax, compensationScale;
			uint32_t exposureEnabled, pad[3];
		};
		static_assert(sizeof(RCASConstants) == 8 * sizeof(uint32_t));
		RCASConstants rcasConstants{};
		Feature::SceneExposure exposure;
		const bool hasExposure = sharpen && Feature::FindSceneExposure(exposure) && exposure.adaptedLuminance;
		if (sharpen) {
			commandContext->rcas = rcasResources;
			rcasConstants.sharpness = std::exp2(2.0f * upscaling.settings.sharpnessDLSS - 2.0f);
			rcasConstants.luminanceMin = exposure.luminanceRange.x;
			rcasConstants.luminanceMax = exposure.luminanceRange.y;
			rcasConstants.compensationScale = exposure.compensationScale;
			rcasConstants.exposureEnabled = hasExposure ? 1u : 0u;
		}

		const bool directGuides = prepared && prepared->Matches(state->frameCount, a_extentIn.width, a_extentIn.height,
			swapChain.d3d12Device.get(), { sources[kDepth], sources[kMotionVectors], sources[kReactiveMask], sources[kTransparencyMask] });
		const D3D11_BOX inputBox{ 0, 0, 0, a_extentIn.width, a_extentIn.height, 1 };
		// Track DX11 acquisition before recording its first command.
		lastSubmitted = DX12Native::kUntrackedFenceValue;
		if (hasExposure) {
			auto* uav = rcasResources->luminance->uav;
			context11->CSSetShader(rcasResources->exportLuminance.get(), nullptr, 0);
			context11->CSSetShaderResources(0, 1, &exposure.adaptedLuminance);
			context11->CSSetUnorderedAccessViews(0, 1, &uav, nullptr);
			context11->Dispatch(1, 1, 1);
			ID3D11ShaderResourceView* nullSRV = nullptr;
			ID3D11UnorderedAccessView* nullUAV = nullptr;
			context11->CSSetShaderResources(0, 1, &nullSRV);
			context11->CSSetUnorderedAccessViews(0, 1, &nullUAV, nullptr);
			context11->CSSetShader(nullptr, nullptr, 0);
		}
		if (directGuides)
			commandContext->prepared = prepared->guides;
		else
			for (uint32_t i = 0; i < kOutput; ++i)
				context11->CopySubresourceRegion(shared[i]->resource11, 0, 0, 0, 0, sources[i], 0, &inputBox);
		if (globals::features::dx12Control.UsesExclusiveMaterials())
			commandContext->refraction = upscaling.nativeRefraction.Acquire(shared[kOutput]->resource.get(), a_extentIn.width, a_extentIn.height, a_extentOut.width, a_extentOut.height);
		const uint64_t inputsCopied = fence.Next();
		// The DX11 acquisitions are submitted work, even if DX12 never dispatches.
		DX::ThrowIfFailed(context11->Signal(fence.fence11.get(), inputsCopied));
		lastSubmitted = inputsCopied;
		DX::ThrowIfFailed(queue->Wait(fence.fence12.get(), inputsCopied));
		DX::ThrowIfFailed(queue->Wait(composite->producerFence.get(), composite->producerValue));

		const uint64_t done = fence.Next();
		if (!upscaling.nativeComposite.Retain(composite, fence.fence12.get(), done))
			return false;
		retained = true;

		auto* commandList = commandContext->commandList.get();
		DX::ThrowIfFailed(commandContext->allocator->Reset());
		DX::ThrowIfFailed(commandList->Reset(commandContext->allocator.get(), nullptr));

		constexpr size_t kInputCount = kOutput + 1;
		const auto guide = [&](uint32_t index) { return directGuides ? prepared->guides->resources[index].get() : shared[index]->resource.get(); };
		const std::array<ID3D12Resource*, kInputCount> inputs{ composite->color.get(), guide(kDepth),
			guide(kMotionVectors), guide(kReactiveMask), guide(kTransparencyMask) };
		// DLSS writes a private working texture only when RCAS will consume it.
		// The sharpened result lands in the existing shared output allocation.
		auto* output = sharpen ? rcasResources->input.get() : shared[kOutput]->resource.get();
		const auto transition = [&](bool a_toDLSS) {
			std::array<D3D12_RESOURCE_BARRIER, kInputCount + 1> barriers{};
			for (size_t i = 0; i < inputs.size(); ++i)
				barriers[i] = a_toDLSS ?
				                  CD3DX12_RESOURCE_BARRIER::Transition(inputs[i], D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE) :
				                  CD3DX12_RESOURCE_BARRIER::Transition(inputs[i], D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_COMMON);
			barriers.back() = a_toDLSS ?
			                      CD3DX12_RESOURCE_BARRIER::Transition(output, D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_UNORDERED_ACCESS) :
			                      CD3DX12_RESOURCE_BARRIER::Transition(output, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COMMON);
			commandList->ResourceBarrier(static_cast<UINT>(barriers.size()), barriers.data());
		};
		transition(true);
		streamline.pendingHistoryReset |= resumed || (prepared && prepared->frame == state->frameCount && prepared->resetHistory);
		const bool evaluated = streamline.EvaluateDLSSDX12(commandList, inputs[0], output, inputs[1], inputs[2], inputs[3], inputs[4], a_extentIn, a_extentOut);
		if (!evaluated && globals::features::dx12Control.RequiresNativeUpscaler())
			return abandon("the DX12 DLSS evaluate failed before submission");
		transition(false);
		if (evaluated && sharpen) {
			auto& rcas = *rcasResources;
			auto* luminance = rcas.luminance->resource.get();
			std::array<D3D12_RESOURCE_BARRIER, 3> barriers{
				CD3DX12_RESOURCE_BARRIER::Transition(output, D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE),
				CD3DX12_RESOURCE_BARRIER::Transition(luminance, D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE),
				CD3DX12_RESOURCE_BARRIER::Transition(rcas.output.get(), D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_UNORDERED_ACCESS)
			};
			commandList->ResourceBarrier(static_cast<UINT>(barriers.size()), barriers.data());
			ID3D12DescriptorHeap* heaps[]{ rcas.descriptors.get() };
			commandList->SetDescriptorHeaps(1, heaps);
			commandList->SetComputeRootSignature(rcas.root.get());
			commandList->SetPipelineState(rcas.pipeline.get());
			commandList->SetComputeRootDescriptorTable(0, rcas.descriptors->GetGPUDescriptorHandleForHeapStart());
			commandList->SetComputeRoot32BitConstants(1, 8, &rcasConstants, 0);
			commandList->Dispatch((a_extentOut.width + 7) / 8, (a_extentOut.height + 7) / 8, 1);
			for (auto& barrier : barriers)
				std::swap(barrier.Transition.StateBefore, barrier.Transition.StateAfter);
			commandList->ResourceBarrier(static_cast<UINT>(barriers.size()), barriers.data());
		}
		if (evaluated && globals::features::dx12Control.UsesExclusiveMaterials())
			commandContext->rain = upscaling.rainLayer.RecordNative(commandList, shared[kOutput]->resource.get(), a_extentOut.width, a_extentOut.height);
		if (evaluated && commandContext->refraction)
			NativeRefraction::Record(commandList, *commandContext->refraction);
		DX::ThrowIfFailed(commandList->Close());

		ID3D12CommandList* lists[]{ commandList };
		queue->ExecuteCommandLists(1, lists);
		submitted = true;
		DX::ThrowIfFailed(queue->Signal(fence.fence12.get(), done));
		commandContext->fenceValue = done;
		lastSubmitted = done;
		DX::ThrowIfFailed(context11->Wait(fence.fence11.get(), done));

		if (!evaluated) {
			Latch("the DX12 DLSS evaluate failed");
			return false;
		}

		const D3D11_BOX outputBox{ 0, 0, 0, a_extentOut.width, a_extentOut.height, 1 };
		context11->CopySubresourceRegion(a_colorOut, 0, 0, 0, 0, shared[kOutput]->resource11, 0, &outputBox);
		if (commandContext->refraction)
			upscaling.nativeRefractionFrame = state->frameCount;
		active = true;
		return true;
	} catch (const std::exception& e) {
		return abandon(e.what());
	} catch (...) {
		return abandon("an unknown exception");
	}
}

NativeDLSS::~NativeDLSS()
{
	if (!lastSubmitted || SubmittedComplete())
		return;

	// The owner contains both the shared texture interfaces and all command
	// contexts. No SDK calls are made by the asynchronous retirement callback.
	winrt::com_ptr<ID3D12Device> device;
	if (fence.fence12)
		(void)fence.fence12->GetDevice(IID_PPV_ARGS(device.put()));
	DX12Native::RetireAfterFences(
		std::make_pair(std::move(shared), std::move(commandContexts)),
		std::move(device), { DX12Native::FencePoint(fence.fence12.get(), lastSubmitted) });
}

void NativeDLSS::Reset()
{
	active = false;
	if (!featureKey && !shared[kOutput] && !lastSubmitted)
		return;
	resetPending = true;
	ServiceReset();
}

void NativeDLSS::ServiceReset()
{
	if (!resetPending)
		return;
	const bool removed = fence.fence12 &&
	                     fence.fence12->GetCompletedValue() == DX12Native::kUntrackedFenceValue;
	if (!removed && !SubmittedComplete())
		return;

	// Streamline destruction stays on the rendering thread, after its work
	// completed. Device loss must not be treated as successful evaluation.
	if (!removed)
		globals::features::upscaling.streamlineDX12.DestroyDLSSResources();
	else
		Latch("the DX12 device was removed during DLSS retirement");
	for (auto& resource : shared)
		resource.reset();
	rcasResources.reset();
	for (auto& context : commandContexts) {
		context.prepared.reset();
		context.rcas.reset();
		context.rain.reset();
		context.refraction.reset();
		if (globals::features::dx12Control.RequiresNativeUpscaler()) {
			// A failed, unsubmitted list must not be reset while still recording.
			context.commandList = nullptr;
			context.allocator = nullptr;
			context.fenceValue = 0;
		}
	}
	sharedDescs = {};
	sharedBytes = 0;
	featureKey.reset();
	lastSubmitted = 0;
	resetPending = false;
}

bool NativeDLSS::EnsureStreamline()
{
	auto& upscaling = globals::features::upscaling;
	auto& streamline = upscaling.streamlineDX12;
	auto& swapChain = upscaling.dx12SwapChain;
	if (!streamline.initialized || !swapChain.EnsureSharedDevice())
		return false;

	if (!streamline.d3d12DeviceBound) {
		winrt::com_ptr<IDXGIDevice> dxgiDevice;
		winrt::com_ptr<IDXGIAdapter> adapter;
		if (FAILED(swapChain.d3d11Device->QueryInterface(IID_PPV_ARGS(dxgiDevice.put()))) || FAILED(dxgiDevice->GetAdapter(adapter.put()))) {
			Latch("the D3D11 device's adapter could not be read");
			return false;
		}
		streamline.SetD3DDevice12(swapChain.d3d12Device.get());
		if (!streamline.d3d12DeviceBound) {
			Latch("the DX12 Streamline instance could not bind the D3D12 device");
			return false;
		}
		streamline.CheckFeatures(adapter.get());
		streamline.PostDevice();
	}

	if (!streamline.featureDLSS || !streamline.slDLSSSetOptions || !streamline.slEvaluateFeature) {
		Latch("DLSS is not available on the DX12 Streamline instance");
		return false;
	}
	return true;
}

bool NativeDLSS::EnsureCommandContexts()
{
	if (fence.fence12 && commandContexts.back().commandList)
		return true;

	auto& swapChain = globals::features::upscaling.dx12SwapChain;
	auto* device = swapChain.d3d12Device.get();
	try {
		fence.Create(device, swapChain.d3d11Device.get(), "NativeDLSS::Fence");
		for (auto& commandContext : commandContexts) {
			DX::ThrowIfFailed(device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(commandContext.allocator.put())));
			DX::ThrowIfFailed(device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, commandContext.allocator.get(), nullptr, IID_PPV_ARGS(commandContext.commandList.put())));
			DX::ThrowIfFailed(commandContext.commandList->Close());
		}
	} catch (const std::exception& e) {
		Latch(std::format("the DX12 DLSS command lists could not be created: {}", e.what()));
		return false;
	} catch (...) {
		Latch("the DX12 DLSS command lists could not be created");
		return false;
	}
	return true;
}

bool NativeDLSS::EnsureSharedResources(const std::array<ID3D11Resource*, kSharedCount>& a_sources)
{
	std::array<D3D11_TEXTURE2D_DESC, kSharedCount> descs{};
	for (uint32_t i = 0; i < kSharedCount; ++i) {
		winrt::com_ptr<ID3D11Texture2D> texture;
		if (FAILED(a_sources[i]->QueryInterface(IID_PPV_ARGS(texture.put()))))
			return false;
		auto& desc = descs[i];
		texture->GetDesc(&desc);
		desc.MipLevels = 1;
		desc.ArraySize = 1;
		desc.SampleDesc = { 1, 0 };
		desc.Usage = D3D11_USAGE_DEFAULT;
		desc.BindFlags = i == kOutput ? D3D11_BIND_UNORDERED_ACCESS : 0;
		desc.CPUAccessFlags = 0;
		desc.MiscFlags = 0;
	}

	if (std::ranges::all_of(shared, [](const auto& a_resource) { return a_resource != nullptr; }) &&
		std::memcmp(descs.data(), sharedDescs.data(), sizeof(descs)) == 0)
		return true;

	if (!SubmittedComplete())
		return false;
	auto& swapChain = globals::features::upscaling.dx12SwapChain;
	auto* device12 = swapChain.d3d12Device.get();
	uint64_t bytes = 0;
	for (const auto& desc : descs) {
		const auto allocation = CD3DX12_RESOURCE_DESC::Tex2D(desc.Format, desc.Width, desc.Height, 1, 1, 1, 0,
			desc.BindFlags & D3D11_BIND_UNORDERED_ACCESS ? D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS : D3D12_RESOURCE_FLAG_NONE);
		const uint64_t size = device12->GetResourceAllocationInfo(0, 1, &allocation).SizeInBytes;
		if (size == UINT64_MAX || bytes > UINT64_MAX - size) {
			Latch("a DX12 DLSS shared texture has no supported allocation size");
			return false;
		}
		bytes += size;
	}
	const auto before = videoBudget.Query(device12, sharedBytes);
	if (bytes > before.effectiveBytes) {
		Latch(std::format("its shared textures need {} MiB, over the DXGI budget's {} MiB", bytes / DX12Native::VideoMemoryBudget::kMiB,
			before.effectiveBytes / DX12Native::VideoMemoryBudget::kMiB));
		return false;
	}
	static constexpr std::array<const char*, kSharedCount> kNames{ "NativeDLSS::Depth", "NativeDLSS::MotionVectors",
		"NativeDLSS::ReactiveMask", "NativeDLSS::TransparencyMask", "NativeDLSS::Output" };
	for (uint32_t i = 0; i < kSharedCount; ++i)
		shared[i] = std::make_unique<WrappedResource>(descs[i], swapChain.d3d11Device.get(), device12, kNames[i]);
	sharedDescs = descs;
	sharedBytes = bytes;
	logger::info("[Upscaling] DX12 DLSS shared textures {} MiB; DXGI local usage {} MiB before, {} MiB after, of {} MiB",
		bytes / DX12Native::VideoMemoryBudget::kMiB, before.localUsage / DX12Native::VideoMemoryBudget::kMiB,
		videoBudget.Query(device12, bytes).localUsage / DX12Native::VideoMemoryBudget::kMiB, before.localBudget / DX12Native::VideoMemoryBudget::kMiB);
	return true;
}

bool NativeDLSS::EnsureRCAS()
{
	auto& swapChain = globals::features::upscaling.dx12SwapChain;
	auto* device = swapChain.d3d12Device.get();
	auto* output = shared[kOutput]->resource.get();
	if (rcasResources && rcasResources->output.get() == output)
		return true;
	const auto desc = output->GetDesc();
	const auto inputDesc = CD3DX12_RESOURCE_DESC::Tex2D(desc.Format, desc.Width, desc.Height, 1, 1, 1, 0, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS);
	const auto luminanceDesc = CD3DX12_RESOURCE_DESC::Tex2D(DXGI_FORMAT_R32_FLOAT, 1, 1, 1, 1, 1, 0, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS);
	const auto inputBytes = device->GetResourceAllocationInfo(0, 1, &inputDesc).SizeInBytes;
	const auto luminanceBytes = device->GetResourceAllocationInfo(0, 1, &luminanceDesc).SizeInBytes;
	if (inputBytes == UINT64_MAX || luminanceBytes == UINT64_MAX || inputBytes > UINT64_MAX - luminanceBytes ||
		inputBytes + luminanceBytes > videoBudget.Query(device, 0).effectiveBytes)
		return false;

	auto replacement = std::make_shared<RCASResources>();
	replacement->output.copy_from(output);
	const CD3DX12_HEAP_PROPERTIES properties(D3D12_HEAP_TYPE_DEFAULT);
	DX::ThrowIfFailed(device->CreateCommittedResource(&properties, D3D12_HEAP_FLAG_NONE, &inputDesc,
		D3D12_RESOURCE_STATE_COMMON, nullptr, IID_PPV_ARGS(replacement->input.put())));
	replacement->input->SetName(L"NativeDLSS::RCASInput");
	D3D11_TEXTURE2D_DESC scalar{};
	scalar.Width = scalar.Height = scalar.MipLevels = scalar.ArraySize = 1;
	scalar.Format = DXGI_FORMAT_R32_FLOAT;
	scalar.SampleDesc = { 1, 0 };
	scalar.Usage = D3D11_USAGE_DEFAULT;
	scalar.BindFlags = D3D11_BIND_UNORDERED_ACCESS | D3D11_BIND_SHADER_RESOURCE;
	replacement->luminance = std::make_unique<WrappedResource>(scalar, swapChain.d3d11Device.get(), device, "NativeDLSS::RCASAdaptedLuminance");
	replacement->exportLuminance.attach(reinterpret_cast<ID3D11ComputeShader*>(Util::CompileShader(
		L"Data\\Shaders\\Upscaling\\RCAS\\RCAS.hlsl", { { "RCAS_EXPORT_LUMINANCE", "1" } }, "cs_5_0")));
	if (!replacement->exportLuminance)
		throw std::runtime_error("Native RCAS luminance publication shader unavailable");

	CD3DX12_DESCRIPTOR_RANGE ranges[2];
	ranges[0].Init(D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 2, 0);
	ranges[1].Init(D3D12_DESCRIPTOR_RANGE_TYPE_UAV, 1, 0);
	CD3DX12_ROOT_PARAMETER parameters[2];
	parameters[0].InitAsDescriptorTable(2, ranges);
	parameters[1].InitAsConstants(8, 0);
	const CD3DX12_ROOT_SIGNATURE_DESC signature(2, parameters);
	winrt::com_ptr<ID3DBlob> blob, errors;
	DX::ThrowIfFailed(D3D12SerializeRootSignature(&signature, D3D_ROOT_SIGNATURE_VERSION_1, blob.put(), errors.put()));
	DX::ThrowIfFailed(device->CreateRootSignature(0, blob->GetBufferPointer(), blob->GetBufferSize(), IID_PPV_ARGS(replacement->root.put())));
	const auto shader = Util::FileHelpers::ReadBoundedBinary(Util::PathHelpers::GetShadersPath() / "NativeComposite" / "NativeRCAS.dxil", 16 * DX12Native::VideoMemoryBudget::kMiB);
	D3D12_COMPUTE_PIPELINE_STATE_DESC pso{};
	pso.pRootSignature = replacement->root.get();
	pso.CS = { shader.data(), shader.size() };
	DX::ThrowIfFailed(device->CreateComputePipelineState(&pso, IID_PPV_ARGS(replacement->pipeline.put())));
	const D3D12_DESCRIPTOR_HEAP_DESC heap{ D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, 3, D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE, 0 };
	DX::ThrowIfFailed(device->CreateDescriptorHeap(&heap, IID_PPV_ARGS(replacement->descriptors.put())));
	auto handle = replacement->descriptors->GetCPUDescriptorHandleForHeapStart();
	const auto increment = device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
	D3D12_SHADER_RESOURCE_VIEW_DESC srv{};
	srv.Format = desc.Format;
	srv.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
	srv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
	srv.Texture2D.MipLevels = 1;
	device->CreateShaderResourceView(replacement->input.get(), &srv, handle);
	handle.ptr += increment;
	srv.Format = DXGI_FORMAT_R32_FLOAT;
	device->CreateShaderResourceView(replacement->luminance->resource.get(), &srv, handle);
	handle.ptr += increment;
	D3D12_UNORDERED_ACCESS_VIEW_DESC uav{};
	uav.Format = desc.Format;
	uav.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D;
	device->CreateUnorderedAccessView(output, nullptr, &uav, handle);
	rcasResources = std::move(replacement);
	return true;
}

NativeDLSS::CommandContext* NativeDLSS::AcquireCommandContext()
{
	auto& oldest = *std::ranges::min_element(commandContexts, {}, &CommandContext::fenceValue);
	const uint64_t completed = fence.fence12->GetCompletedValue();
	if (completed == UINT64_MAX || completed < oldest.fenceValue)
		return nullptr;
	oldest.fenceValue = 0;
	oldest.prepared.reset();
	oldest.rcas.reset();
	oldest.rain.reset();
	oldest.refraction.reset();
	return &oldest;
}

bool NativeDLSS::SubmittedComplete() const
{
	return DX12Native::FenceValueCompleted(fence.fence12 != nullptr,
		fence.fence12 && lastSubmitted ? fence.fence12->GetCompletedValue() : 0, lastSubmitted);
}

void NativeDLSS::Latch(std::string a_reason)
{
	if (globals::features::dx12Control.RequiresNativeUpscaler()) {
		if (!resetPending)
			logger::warn("[Upscaling] Native DLSS generation failed; retiring for DX12 retry: {}", a_reason);
		active = false;
		resetPending = true;
		return;
	}
	if (!failure.empty())
		return;
	failure = std::move(a_reason);
	logger::error("[Upscaling] DX12 DLSS is off for this session and DX11 DLSS takes over: {}", failure);
}
