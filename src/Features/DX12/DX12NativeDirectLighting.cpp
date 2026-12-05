#include "DX12NativeDirectLighting.h"
#include "DX12GpuRetirement.h"
#include "DX12TaskScheduler.h"
#include "GpuPass.h"
#include "Utils/FileSystem.h"

#include <algorithm>
#include <cmath>
#include <cstring>
#include <directx/d3dx12.h>
#include <ranges>
#include <stdexcept>
#include <utility>

namespace DX12Native
{
	namespace
	{
		using Eval = NativeMaterialEvaluation;
		constexpr uint32_t kLightingStride = MaterialFrameContract::kLightingStride;
		constexpr uint64_t kCounterBytes = 8 * sizeof(uint32_t);
		constexpr size_t kLightRecordVectors = kDirectLightRecordVectors;
		constexpr uint64_t kLightUploadBytes = uint64_t(DX12::kMaxPreparedLights) * kLightRecordVectors * sizeof(std::array<float, 4>);
		struct Constants
		{
			Matrix projectionInverse, viewInverse;
			float4 positionAdjust;
			uint32_t width, height, materialPitch, lightCount;
			float nearLightRadius;
			uint32_t nearLightExclusion, instanceCount, parallaxShadows = 0;
			float4 directionalDirection, directionalRadiance;
			uint32_t foliageScatteringEnabled, characterCastersEnabled, quality, frame;
			uint32_t staticVisibilityEnabled;
			uint32_t terrainSourceCount, terrainBindingCount, terrainRecordCount;
			uint32_t authoredEnvironmentEnabled;
			uint32_t collectStats;
		};
		static_assert(sizeof(Constants) <= 256);

		void WriteConstants(ID3D12Resource* resource, const Constants& constants)
		{
			void* mapped = nullptr;
			const D3D12_RANGE noRead{};
			Eval::Check(resource->Map(0, &noRead, &mapped));
			std::memcpy(mapped, &constants, sizeof(constants));
			resource->Unmap(0, nullptr);
		}
	}

	DirectLightingTrace::~DirectLightingTrace()
	{
		current.reset();
		for (auto& slot : slots) {
			if (!slot || GpuFenceRetired(slot->readyFence.get(), slot->readyValue))
				continue;
			std::vector<FenceDependency> dependencies{ FencePoint(slot->readyFence.get(), slot->readyValue) };
			RetireAfterFences(std::move(slot), owner.d3d12Device, std::move(dependencies));
		}
	}

	void DirectLightingTrace::Poll(uint32_t frame)
	{
		if (pendingRecord && pendingRecord->slot->frame != frame) pendingRecord.reset();
		if (current && current->frame != frame) current.reset();
		for (auto& slot : slots) {
			if (!slot) continue;
			if (slot->readyValue == UINT64_MAX && slot->readyFence && owner.commandQueue &&
				slot->readyFence->GetCompletedValue() != UINT64_MAX) {
				const uint64_t rescue = nextFence + 1;
				if (SUCCEEDED(owner.commandQueue->Signal(slot->readyFence.get(), rescue))) {
					nextFence = rescue;
					slot->readyValue = rescue;
				}
			}
			if (!GpuFenceRetired(slot->readyFence.get(), slot->readyValue)) continue;
			if (slot->statsPending) {
				slot->statsPending = false;
				if(slot->timingSample && slot->readyFence->GetCompletedValue()!=UINT64_MAX && (stats.gpuMilliseconds<0.0 || int32_t(slot->frame-stats.timingFrame)>=0)) {
					stats.gpuMilliseconds=slot->timing.Read(slot->readback.get(),kCounterBytes); stats.timingFrame=slot->frame;
				}
				if (slot->readyFence->GetCompletedValue() != UINT64_MAX &&
					(stats.frame == 0 || int32_t(slot->frame - stats.frame) >= 0)) {
					void* mapped = nullptr;
					const D3D12_RANGE read{ 0, SIZE_T(kCounterBytes) };
					if (SUCCEEDED(slot->readback->Map(0, &read, &mapped))) {
						stats.frame = slot->frame;
						std::memcpy(stats.counts.data(), mapped, kCounterBytes);
						const D3D12_RANGE noWrite{};
						slot->readback->Unmap(0, &noWrite);
					}
				}
			}
			if (slot != current && slot.use_count() == 1) {
				slot->material.reset();
				slot->characters.reset();
				slot->clusters.reset();
				slot->lights = nullptr;
			}
		}
	}

	void DirectLightingTrace::Initialize(const GraphicsBackend& backend)
	{
		if (pipeline) {
			if (owner.d3d12Device.get() != backend.d3d12Device.get() || owner.commandQueue.get() != backend.commandQueue.get())
				throw std::runtime_error("Direct lighting device changed; restart required");
			return;
		}
		auto* device = backend.d3d12Device.get();
		const auto shader = Util::FileHelpers::ReadBoundedBinary(Util::PathHelpers::GetShadersPath() / "NativeComposite" / "DirectLightingV2.dxil", 16 * VideoMemoryBudget::kMiB);
		CD3DX12_DESCRIPTOR_RANGE ranges[4];
		ranges[0].Init(D3D12_DESCRIPTOR_RANGE_TYPE_SRV, NativePBR::kGpuTextureDescriptorCapacity, 7, 0, 0);
		ranges[1].Init(D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 1, 3, 0, NativePBR::kGpuTextureDescriptorCapacity);
		ranges[2].Init(D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 1, 0);
		ranges[3].Init(D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 1, 520);
		CD3DX12_ROOT_PARAMETER parameters[22];
		parameters[0].InitAsDescriptorTable(1, &ranges[2]);
		parameters[1].InitAsShaderResourceView(1);
		parameters[2].InitAsShaderResourceView(2);
		parameters[3].InitAsDescriptorTable(2, ranges);
		parameters[4].InitAsUnorderedAccessView(0);
		parameters[5].InitAsConstantBufferView(0);
		parameters[6].InitAsShaderResourceView(4);
		parameters[7].InitAsShaderResourceView(5);
		parameters[8].InitAsShaderResourceView(6);
		parameters[9].InitAsUnorderedAccessView(1);
		parameters[10].InitAsShaderResourceView(519);
		parameters[11].InitAsDescriptorTable(1, &ranges[3]);
		parameters[12].InitAsUnorderedAccessView(2);
		parameters[13].InitAsShaderResourceView(521);
		parameters[14].InitAsShaderResourceView(522);
		parameters[15].InitAsConstants(2,1);
		parameters[16].InitAsShaderResourceView(523);
		parameters[17].InitAsShaderResourceView(524);
		parameters[18].InitAsShaderResourceView(525);
		parameters[19].InitAsShaderResourceView(526);
		parameters[20].InitAsShaderResourceView(527);
		parameters[21].InitAsConstants(8, 2);
		std::array<CD3DX12_STATIC_SAMPLER_DESC, 4> samplers;
		for (uint32_t mode = 0; mode < 4; ++mode)
			samplers[mode] = CD3DX12_STATIC_SAMPLER_DESC(mode, D3D12_FILTER_MIN_MAG_MIP_LINEAR,
				(mode & 2) ? D3D12_TEXTURE_ADDRESS_MODE_WRAP : D3D12_TEXTURE_ADDRESS_MODE_CLAMP,
				(mode & 1) ? D3D12_TEXTURE_ADDRESS_MODE_WRAP : D3D12_TEXTURE_ADDRESS_MODE_CLAMP,
				D3D12_TEXTURE_ADDRESS_MODE_CLAMP);
		const CD3DX12_ROOT_SIGNATURE_DESC signature(UINT(std::size(parameters)), parameters, UINT(samplers.size()), samplers.data());
		winrt::com_ptr<ID3DBlob> blob, errors;
		winrt::com_ptr<ID3D12RootSignature> newRoot;
		winrt::com_ptr<ID3D12PipelineState> newPipeline;
		winrt::com_ptr<ID3D12Fence> newFence;
		Eval::Check(D3D12SerializeRootSignature(&signature, D3D_ROOT_SIGNATURE_VERSION_1, blob.put(), errors.put()));
		Eval::Check(device->CreateRootSignature(0, blob->GetBufferPointer(), blob->GetBufferSize(), IID_PPV_ARGS(newRoot.put())));
		D3D12_COMPUTE_PIPELINE_STATE_DESC pso{};
		pso.pRootSignature = newRoot.get();
		pso.CS = { shader.data(), shader.size() };
		Eval::Check(device->CreateComputePipelineState(&pso, IID_PPV_ARGS(newPipeline.put())));
		Eval::Check(device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(newFence.put())));
		owner = backend;
		root = std::move(newRoot);
		pipeline = std::move(newPipeline);
		completion = std::move(newFence);
	}

	std::shared_ptr<DirectLightingFrame>* DirectLightingTrace::FindSlot(uint32_t width, uint32_t height)
	{
		std::shared_ptr<DirectLightingFrame>* empty = nullptr;
		std::shared_ptr<DirectLightingFrame>* reusable = nullptr;
		for (auto& slot : slots) {
			if (!slot) {
				if (!empty) empty = &slot;
				continue;
			}
			if (slot.use_count() != 1 || !GpuFenceRetired(slot->readyFence.get(), slot->readyValue))
				continue;
			if (slot->width == width && slot->height == height)
				return &slot;
			if (!reusable) reusable = &slot;
		}
		return empty ? empty : reusable;
	}

	std::shared_ptr<DirectLightingFrame> DirectLightingTrace::AllocateSlot(ID3D12Device* device, uint32_t width, uint32_t height)
	{
		const uint64_t bytes = uint64_t(width) * height * kLightingStride;
		const uint64_t visibilityBytes = uint64_t(width) * height * sizeof(uint32_t);
		if (!width || !height || uint64_t(width) * height > UINT32_MAX / kLightingStride)
			throw std::runtime_error("Invalid direct lighting extent");
		const auto desc = CD3DX12_RESOURCE_DESC::Buffer(bytes, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS);
		const uint64_t allocation = device->GetResourceAllocationInfo(0, 1, &desc).SizeInBytes;
		const auto visibilityDesc = CD3DX12_RESOURCE_DESC::Buffer(visibilityBytes, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS);
		const uint64_t visibilityAllocation = device->GetResourceAllocationInfo(0, 1, &visibilityDesc).SizeInBytes;
		if (allocation == UINT64_MAX || visibilityAllocation == UINT64_MAX || visibilityAllocation > UINT64_MAX - 1024 * 1024 || allocation > UINT64_MAX - visibilityAllocation - 1024 * 1024)
			throw std::runtime_error("Direct lighting allocation unsupported");
		const uint64_t required = allocation + visibilityAllocation + 1024 * 1024;
		uint64_t tracked = 0;
		for (const auto& held : slots) if (held) tracked += held->allocationBytes;
		const auto budget = videoBudget.Query(device, tracked);
		if (!budget.localBudget || required > budget.effectiveBytes || tracked > budget.effectiveBytes - required)
			throw std::runtime_error("Direct lighting deferred by DXGI budget");
		std::shared_ptr<DirectLightingFrame> replacement;
		if (pendingPreparation && pendingPreparation->finished.load(std::memory_order_acquire))
			replacement = std::move(pendingPreparation->slot);
		pendingPreparation.reset();
		if (!replacement)
			replacement = AllocateFixedSlot(device, root.get(), pipeline.get());
		replacement->allocationBytes = required;
		replacement->width = width; replacement->height = height; replacement->rowPitch = width * kLightingStride;
		replacement->samples = Eval::Buffer(device, bytes, D3D12_HEAP_TYPE_DEFAULT,
			D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS);
		replacement->samples->SetName(L"NativeLighting::DiffuseSpecular");
		replacement->visibilityRowPitch = width * sizeof(uint32_t);
		replacement->visibility = Eval::Buffer(device, visibilityBytes, D3D12_HEAP_TYPE_DEFAULT,
			D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS);
		replacement->visibility->SetName(L"NativeLighting::VisibilityEvidence");
		return replacement;
	}

	std::shared_ptr<DirectLightingFrame> DirectLightingTrace::AllocateFixedSlot(ID3D12Device* device, ID3D12RootSignature* signature, ID3D12PipelineState* state)
	{
		auto replacement = std::make_shared<DirectLightingFrame>();
		D3D12_DESCRIPTOR_HEAP_DESC heapDesc{};
		heapDesc.Type = D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;
		heapDesc.NumDescriptors = NativePBR::kGpuTextureDescriptorCapacity + 3;
		heapDesc.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE;
		Eval::Check(device->CreateDescriptorHeap(&heapDesc, IID_PPV_ARGS(replacement->descriptors.put())));
		replacement->camera = Eval::Buffer(device, 256, D3D12_HEAP_TYPE_UPLOAD, D3D12_RESOURCE_STATE_GENERIC_READ);
		replacement->emptyClusterTable = Eval::Table(device, std::vector<uint32_t>(WorldClusters::kMaskHeaderWords, 0u));
		replacement->counters = Eval::Buffer(device, kCounterBytes, D3D12_HEAP_TYPE_DEFAULT,
			D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS);
		replacement->readback = Eval::Buffer(device, kCounterBytes+16, D3D12_HEAP_TYPE_READBACK, D3D12_RESOURCE_STATE_COPY_DEST);
		replacement->counterInit = Eval::Table(device, std::vector<uint32_t>(8, 0));
		replacement->root.copy_from(signature);
		replacement->pipeline.copy_from(state);
		CreateCommands(*replacement, device);
		replacement->descriptors->SetName(L"NativeLighting::DirectDescriptors");
		replacement->camera->SetName(L"NativeLighting::DirectCamera");
		replacement->emptyClusterTable->SetName(L"NativeLighting::EmptyClusterTable");
		replacement->counters->SetName(L"NativeLighting::DirectCounters");
		replacement->readback->SetName(L"NativeLighting::DirectReadback");
		replacement->counterInit->SetName(L"NativeLighting::DirectCounterInit");
		RecordFixedBindings(*replacement, device);
		return replacement;
	}

	void DirectLightingTrace::CreateCommands(DirectLightingFrame& slot, ID3D12Device* device)
	{
		Eval::Check(device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(slot.allocator.put())));
		Eval::Check(device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, slot.allocator.get(), slot.pipeline.get(), IID_PPV_ARGS(slot.commands.put())));
		slot.allocator->SetName(L"NativeLighting::DirectAllocator");
		slot.commands->SetName(L"NativeLighting::DirectCommands");
	}

	void DirectLightingTrace::RecordFixedBindings(DirectLightingFrame& slot, ID3D12Device* device)
	{
		auto* command = slot.commands.get();
		ID3D12DescriptorHeap* heaps[]{ slot.descriptors.get() };
		const auto gpu = slot.descriptors->GetGPUDescriptorHandleForHeapStart();
		const auto step = device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
		const auto cap = NativePBR::kGpuTextureDescriptorCapacity;
		command->SetDescriptorHeaps(1, heaps);
		command->SetComputeRootSignature(slot.root.get());
		command->SetComputeRootDescriptorTable(0, {gpu.ptr + UINT64(cap + 1) * step});
		command->SetComputeRootDescriptorTable(3, gpu);
		command->SetComputeRootConstantBufferView(5, slot.camera->GetGPUVirtualAddress());
		command->SetComputeRootUnorderedAccessView(9, slot.counters->GetGPUVirtualAddress());
		command->SetComputeRootDescriptorTable(11, {gpu.ptr + UINT64(cap + 2) * step});
		slot.fixedBindingsRecorded = true;
	}

	void DirectLightingTrace::QueuePreparation()
	{
		const auto scheduler = DX12::GetTaskScheduler();
		if (!scheduler || pendingPreparation) return;
		auto job = std::make_shared<PreparedCommands>();
		std::weak_ptr<PreparedCommands> weak = job;
		if (!scheduler->TrySubmit(DX12::TaskLane::SurfaceVisibility,
			[weak, device = owner.d3d12Device, signature = root, state = pipeline] {
				const auto work = weak.lock();
				if (!work) return;
				try {
					work->slot = AllocateFixedSlot(device.get(), signature.get(), state.get());
				} catch (...) {
					work->slot.reset();
				}
				work->finished.store(true, std::memory_order_release);
			}))
			return;
		pendingPreparation = std::move(job);
	}

	void DirectLightingTrace::QueueReuse(const std::shared_ptr<DirectLightingFrame>& slot)
	{
		const auto scheduler = DX12::GetTaskScheduler();
		if (!scheduler || pendingReuse || !slot || slot.use_count() != 1 ||
			slot->fixedBindingsRecorded || !slot->allocator || !slot->commands ||
			!GpuFenceRetired(slot->readyFence.get(), slot->readyValue)) return;
		auto job = std::make_shared<ReusableCommands>();
		job->target = slot;
		auto& packet = job->slot = std::make_shared<DirectLightingFrame>();
		packet->root = slot->root; packet->pipeline = slot->pipeline;
		packet->descriptors = slot->descriptors; packet->camera = slot->camera; packet->counters = slot->counters;
		packet->allocator = std::move(slot->allocator); packet->commands = std::move(slot->commands);
		const auto restore = [&] {
			slot->allocator = std::move(packet->allocator);
			slot->commands = std::move(packet->commands);
		};
		bool accepted = false;
		try {
			accepted = scheduler->TrySubmit(DX12::TaskLane::SurfaceVisibility, [weak = std::weak_ptr<ReusableCommands>(job), device = owner.d3d12Device] {
				const auto job = weak.lock();
				if (!job) return;
				try {
					Eval::Check(job->slot->allocator->Reset());
					Eval::Check(job->slot->commands->Reset(job->slot->allocator.get(), job->slot->pipeline.get()));
					RecordFixedBindings(*job->slot, device.get());
				} catch (...) {
					job->slot.reset();
				}
				job->finished.store(true, std::memory_order_release);
			});
		} catch (...) {}
		if (!accepted) { restore(); return; }
		pendingReuse = std::move(job);
	}

	void DirectLightingTrace::AdoptReuse()
	{
		if (!pendingReuse || !pendingReuse->finished.load(std::memory_order_acquire)) return;
		auto job = std::exchange(pendingReuse, nullptr);
		const auto target = job->target.lock();
		if (!target || target.use_count() != 2 || target->commands || !job->slot || !job->slot->fixedBindingsRecorded ||
			!GpuFenceRetired(target->readyFence.get(), target->readyValue)) return;
		target->allocator = std::move(job->slot->allocator);
		target->commands = std::move(job->slot->commands);
		target->fixedBindingsRecorded = true;
	}

	void DirectLightingTrace::Prepare(const GraphicsBackend& backend, uint32_t frame, uint32_t width, uint32_t height)
	{
		if (!width || !height || uint64_t(width) * height > UINT32_MAX / kLightingStride)
			return;
		CS_GPU_PASS("NativeLighting::PrepareDirect");
		Poll(frame);
		try {
			Initialize(backend);
			if (completion->GetCompletedValue() == UINT64_MAX)
				return;
			AdoptReuse();
			auto* selected = FindSlot(width, height);
			if (selected && (!*selected || (*selected)->width != width || (*selected)->height != height)) {
				if (!pendingPreparation)
					QueuePreparation();
				if (!pendingPreparation || pendingPreparation->finished.load(std::memory_order_acquire))
					*selected = AllocateSlot(backend.d3d12Device.get(), width, height);
			} else if (selected) {
				QueueReuse(*selected);
			}
		} catch (const std::exception& error) {
			failure = error.what();
		}
	}

	void DirectLightingTrace::Dispatch(const GraphicsBackend& backend,
		std::shared_ptr<const NativeScreenProbe::MaterialFrame> material,
		std::span<const DirectPointLight> lights, bool inputsAvailable, const DirectDirectionalLight& directional,
		uint32_t viewportWidth, uint32_t viewportHeight, bool foliageScatteringEnabled, std::shared_ptr<const CharacterCasterFrame> characters, uint32_t quality,
		std::shared_ptr<const WorldLightClusterFrame> clusters, std::span<const DirectLightRecord> prepacked,
		std::shared_ptr<const PublishedDirectLights> published, bool deferRecording)
	{
		CS_GPU_PASS("NativeLighting::Direct");
		if (!material || (current && current->material == material) ||
			(pendingRecord && pendingRecord->slot->material == material)) return;
		Poll(material->frame);
		dispatchedLights = 0;
		if (!inputsAvailable) { failure = "Waiting for native light inputs"; return; }
		if (!material->IsCoherent(material->frame, viewportWidth, viewportHeight) ||
			!material->descriptors ||
			!material->raster->depth || !material->raster->depth->resource || !material->raster->cameraValid) {
			failure = "Incompatible native material frame";
			return;
		}
		const uint32_t width = material->width, height = material->height;
		if (!width || !height || uint64_t(width) * height > UINT32_MAX / kLightingStride) return;

		std::shared_ptr<DirectLightingFrame>* selected = nullptr;
		try {
			Initialize(backend);
			if (completion->GetCompletedValue() == UINT64_MAX)
				throw std::runtime_error("Direct lighting device removed");
			AdoptReuse();
			selected = FindSlot(width, height);
			if (!selected) { failure = "Direct lighting frame pool busy"; return; }
			auto& slot = *selected;
			auto* device = backend.d3d12Device.get();
			if (!slot || slot->width != width || slot->height != height)
				slot = AllocateSlot(device, width, height);
			const bool fresh = slot->readyValue == 0;
			if (!slot->fixedBindingsRecorded) {
				if (!slot->commands) {
					CreateCommands(*slot, device);
				} else {
					Eval::Check(slot->allocator->Reset());
					Eval::Check(slot->commands->Reset(slot->allocator.get(), pipeline.get()));
				}
				RecordFixedBindings(*slot, device);
			}
			slot->fixedBindingsRecorded = false;
			slot->readyFence = completion; slot->statsPending = false;
			slot->root = root; slot->pipeline = pipeline;
			slot->frame = material->frame; slot->quality = SanitizeNativeQuality(quality); slot->material = std::move(material);
			const bool collectStats = slot->frame % 120u == 0u;
			slot->timingSample = collectStats && (slot->timing.heap || slot->timing.Initialize(device,backend.commandQueue.get()));
			slot->characters = characters && characters->Submitted(slot->frame, slot->material->scope) ? std::move(characters) : nullptr;
			slot->staticVisibilityAvailable = slot->material->HasSecondaryGeometry();
			slot->dynamicVisibilityAvailable = bool(slot->characters);
			const auto& raster = *slot->material->raster;
			auto& records = slot->lightScratch;
			records.clear();
			uint32_t shadowCount = 0, rejectedCount = 0, lightCount = 0;
			const bool packedComplete = lights.size() <= DX12::kMaxPreparedLights &&
				prepacked.size() == lights.size() * kLightRecordVectors;
			bool shared = packedComplete && published && published->Matches(device, prepacked);
			for (const auto& light : lights) {
				if (lightCount >= DX12::kMaxPreparedLights || !ValidDirectLight(light)) { ++rejectedCount; continue; }
				++lightCount;
				shadowCount += light.castsShadow ? 1u : 0u;
			}
			shared = shared && !rejectedCount;
			slot->clusters = clusters && clusters->table && !rejectedCount && clusters->lightCount == lightCount &&
				clusters->scope == slot->material->scope && clusters->device.get() == device ? std::move(clusters) : nullptr;
			slot->lightUploadUpdated = false;
			if (shared) {
				slot->lights = published->buffer;
			} else {
				records.reserve(std::max<size_t>(1, lightCount) * kLightRecordVectors);
				for (const auto& light : lights) {
					if (records.size() / kLightRecordVectors >= DX12::kMaxPreparedLights) break;
					if (!ValidDirectLight(light)) continue;
					if (!packedComplete) AppendDirectLightRecords(records, light);
					else {
						const auto offset = size_t(&light - lights.data()) * kLightRecordVectors;
						records.insert(records.end(), prepacked.begin() + offset, prepacked.begin() + offset + kLightRecordVectors);
					}
				}
				if (records.empty()) records.resize(kLightRecordVectors);
				if (!slot->localLights) {
					slot->localLights = Eval::Buffer(device, kLightUploadBytes, D3D12_HEAP_TYPE_UPLOAD, D3D12_RESOURCE_STATE_GENERIC_READ);
					slot->localLights->SetName(L"NativeLighting::LocalEmitterUpload");
					slot->packedLights.clear();
				}
				slot->lights = slot->localLights;
				slot->lightUploadUpdated = records != slot->packedLights;
				if (slot->lightUploadUpdated) {
					void* lightUpload = nullptr;
					const D3D12_RANGE noRead{};
					Eval::Check(slot->lights->Map(0, &noRead, &lightUpload));
					const auto writtenBytes = records.size() * sizeof(records.front());
					std::memcpy(lightUpload, records.data(), writtenBytes);
					const D3D12_RANGE written{0, writtenBytes};
					slot->lights->Unmap(0, &written);
					slot->packedLights.swap(records);
				}
			}
			slot->shadowLightCount = shadowCount;
			slot->rejectedLightCount = rejectedCount;
			const Constants constants{ raster.camera.CameraProjInverse, raster.camera.CameraViewInverse,
				raster.camera.CameraPosAdjust, width, height, slot->material->rowPitch, lightCount,
				0.0f, 0u, slot->staticVisibilityAvailable ? slot->material->scene->materialEvaluation->instanceCount : 0u, (slot->material->parallaxShadows ? 1u : 0u)|(slot->material->terrainHeightShadows ? 2u : 0u), directional.direction, directional.radiance, foliageScatteringEnabled ? 1u : 0u, slot->characters ? 1u : 0u, slot->quality, slot->frame, slot->staticVisibilityAvailable ? 1u : 0u,
				slot->material->rasterMaterialEvaluation->rasterSourceCount,
				slot->material->rasterMaterialEvaluation->instanceCount,
				slot->material->rasterMaterialEvaluation->recordCount, slot->material->HasAuthoredEnvironment()?1u:0u, collectStats?1u:0u };
			slot->directionalIncluded = directional.direction.w != 0.0f;
			slot->directional = directional;
			slot->lightCount = lightCount;
			slot->foliageScattering = foliageScatteringEnabled;
			WriteConstants(slot->camera.get(), constants);
			auto* depthResource = raster.depth->resource.get();
			const auto* scene = slot->staticVisibilityAvailable ? slot->material->scene.get() : nullptr;
			const auto cpu = slot->descriptors->GetCPUDescriptorHandleForHeapStart();
			const auto step = device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
			const auto cap = NativePBR::kGpuTextureDescriptorCapacity;
			// Copy the immutable CPU material descriptor publication into this slot.
			slot->material->rasterMaterialEvaluation->WriteTextureViews(device, cpu);
			D3D12_SHADER_RESOURCE_VIEW_DESC depthView{};
			depthView.Format = DXGI_FORMAT_R32_FLOAT;
			depthView.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
			depthView.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
			depthView.Texture2D.MipLevels = 1;
			device->CreateShaderResourceView(depthResource, &depthView, {cpu.ptr + SIZE_T(cap) * step});
			D3D12_SHADER_RESOURCE_VIEW_DESC as{};
			as.ViewDimension = D3D12_SRV_DIMENSION_RAYTRACING_ACCELERATION_STRUCTURE;
			as.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
			as.RaytracingAccelerationStructure.Location = scene ? scene->acceleration->GetGPUVirtualAddress() : 0;
			device->CreateShaderResourceView(nullptr, &as, {cpu.ptr + SIZE_T(cap + 1) * step});
			as.RaytracingAccelerationStructure.Location = slot->characters ? slot->characters->acceleration->GetGPUVirtualAddress() : 0;
			device->CreateShaderResourceView(nullptr, &as, {cpu.ptr + SIZE_T(cap + 2) * step});
			auto work = std::make_shared<RecordWork>();
			work->slot = slot;
			work->allocator = std::move(slot->allocator);
			work->commands = std::move(slot->commands);
			work->fresh = fresh; work->collectStats = collectStats;
			pendingRecord = work;
			bool queued = false;
			if (deferRecording) {
				try {
					if (const auto scheduler = DX12::GetTaskScheduler())
						queued = scheduler->TrySubmit(DX12::TaskLane::SurfaceVisibility, [weak = std::weak_ptr<RecordWork>(work)] {
							if (const auto pending = weak.lock()) TryRecord(pending);
						});
				} catch (...) {}
			}
			if (!queued) SubmitPending(slot->frame);
		} catch (const std::exception& error) {
			failure = error.what();
			if (selected) selected->reset();
		}
	}

	bool DirectLightingTrace::TryRecord(const std::shared_ptr<RecordWork>& work) noexcept
	{
		auto expected = RecordState::Queued;
		if (!work->state.compare_exchange_strong(expected, RecordState::Recording, std::memory_order_acq_rel)) return false;
		try {
			RecordDispatch(work->slot, work->commands.get(), work->fresh, work->collectStats);
			work->state.store(RecordState::Ready, std::memory_order_release);
		} catch (...) {
			work->state.store(RecordState::Failed, std::memory_order_release);
		}
		return true;
	}

	void DirectLightingTrace::RecordDispatch(const std::shared_ptr<DirectLightingFrame>& slot,
		ID3D12GraphicsCommandList* command, bool fresh, bool collectStats)
	{
		const auto* scene = slot->staticVisibilityAvailable ? slot->material->scene.get() : nullptr;
		auto* depthResource = slot->material->raster->depth->resource.get();
		const auto width = slot->width, height = slot->height;
		command->SetComputeRootShaderResourceView(1, slot->material->samples->GetGPUVirtualAddress());
		command->SetComputeRootShaderResourceView(2, slot->lights->GetGPUVirtualAddress());
		command->SetComputeRootUnorderedAccessView(4, slot->samples->GetGPUVirtualAddress());
		const auto unusedAddress = slot->material->samples->GetGPUVirtualAddress();
		command->SetComputeRootShaderResourceView(6, scene ? scene->shadingGeometry->buffer->GetGPUVirtualAddress() : unusedAddress);
		command->SetComputeRootShaderResourceView(7, scene ? scene->materialEvaluation->records->GetGPUVirtualAddress() : unusedAddress);
		command->SetComputeRootShaderResourceView(8, scene ? scene->materialEvaluation->bindings->GetGPUVirtualAddress() : unusedAddress);
		command->SetComputeRootShaderResourceView(10, slot->material->materialLobes->GetGPUVirtualAddress());
		command->SetComputeRootUnorderedAccessView(12, slot->visibility->GetGPUVirtualAddress());
		const auto specialized=slot->material->HasSpecialized();
		command->SetComputeRootShaderResourceView(13, slot->material->specializedDirectory->GetGPUVirtualAddress());
		command->SetComputeRootShaderResourceView(14, slot->material->specializedPool->GetGPUVirtualAddress());
		const uint32_t specializedConstants[]{slot->material->specializedCapacity,specialized?1u:0u};
		command->SetComputeRoot32BitConstants(15,2,specializedConstants,0);
		command->SetComputeRootShaderResourceView(16,slot->material->rasterMaterialEvaluation->rasterLandscapeRows->GetGPUVirtualAddress());
		command->SetComputeRootShaderResourceView(17,slot->material->rasterMaterialEvaluation->bindings->GetGPUVirtualAddress());
		command->SetComputeRootShaderResourceView(18,slot->material->rasterMaterialEvaluation->records->GetGPUVirtualAddress());
		command->SetComputeRootShaderResourceView(19,slot->material->HasAuthoredEnvironment()?slot->material->authoredEnvironment->GetGPUVirtualAddress():unusedAddress);
		command->SetComputeRootShaderResourceView(20, (slot->clusters ? slot->clusters->table : slot->emptyClusterTable)->GetGPUVirtualAddress());
		const auto dynamicBounds = slot->characters ? slot->characters->bounds.Pack() : CasterBounds::Packed{};
		static_assert(sizeof(dynamicBounds) == 8 * sizeof(uint32_t));
		command->SetComputeRoot32BitConstants(21, 8, &dynamicBounds, 0);
		if (collectStats) {
			const auto counterStart = CD3DX12_RESOURCE_BARRIER::Transition(slot->counters.get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_DEST);
			command->ResourceBarrier(1, &counterStart);
			command->CopyBufferRegion(slot->counters.get(), 0, slot->counterInit.get(), 0, kCounterBytes);
			const auto counterUav = CD3DX12_RESOURCE_BARRIER::Transition(slot->counters.get(), D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
			command->ResourceBarrier(1, &counterUav);
		}
		const auto depthStart = CD3DX12_RESOURCE_BARRIER::Transition(depthResource, D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
		command->ResourceBarrier(1, &depthStart);
		if (!fresh) {
			const auto outputStart = CD3DX12_RESOURCE_BARRIER::Transition(slot->samples.get(), D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
			command->ResourceBarrier(1, &outputStart);
			const auto visibilityStart = CD3DX12_RESOURCE_BARRIER::Transition(slot->visibility.get(), D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
			command->ResourceBarrier(1, &visibilityStart);
		}
		if(slot->timingSample) slot->timing.Begin(command);
		command->Dispatch((width + 7) / 8, (height + 7) / 8, 1);
		if(slot->timingSample) slot->timing.End(command,slot->readback.get(),kCounterBytes);
		const std::array end{
			CD3DX12_RESOURCE_BARRIER::Transition(slot->samples.get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COMMON),
			CD3DX12_RESOURCE_BARRIER::Transition(slot->visibility.get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COMMON),
			CD3DX12_RESOURCE_BARRIER::Transition(depthResource, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_COMMON)
		};
		command->ResourceBarrier(UINT(end.size()), end.data());
		if (collectStats) {
			const auto counterEnd = CD3DX12_RESOURCE_BARRIER::Transition(slot->counters.get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_SOURCE);
			command->ResourceBarrier(1, &counterEnd);
			command->CopyBufferRegion(slot->readback.get(), 0, slot->counters.get(), 0, kCounterBytes);
			const auto restore = CD3DX12_RESOURCE_BARRIER::Transition(slot->counters.get(), D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
			command->ResourceBarrier(1, &restore);
		}
		Eval::Check(command->Close());
	}

	void DirectLightingTrace::SubmitPending(uint32_t frame)
	{
		if (!pendingRecord || pendingRecord->slot->frame != frame) return;
		CS_GPU_PASS("NativeLighting::SubmitDirect");
		auto work = std::exchange(pendingRecord, nullptr);
		auto& slot = work->slot;
		bool submitted = false;
		try {
			const bool tryInline = TryRecord(work);
			const auto state = work->state.load(std::memory_order_acquire);
			if (state == RecordState::Ready) {
				slot->allocator = std::move(work->allocator);
				slot->commands = std::move(work->commands);
				if (tryInline) ++stats.inlineRecords;
				else ++stats.asyncRecords;
			} else {
				++stats.duplicateRecords;
				CreateCommands(*slot, owner.d3d12Device.get());
				RecordFixedBindings(*slot, owner.d3d12Device.get());
				slot->fixedBindingsRecorded = false;
				RecordDispatch(slot, slot->commands.get(), work->fresh, work->collectStats);
			}
			Eval::Check(WaitForPublishedFence(owner.commandQueue.get(), slot->material->producerQueue.get(), slot->material->producerFence.get(), slot->material->producerValue));
			if (slot->characters) Eval::Check(WaitForPublishedFence(owner.commandQueue.get(), slot->characters->producerQueue.get(), slot->characters->readyFence.get(), slot->characters->readyValue));
			ID3D12CommandList* lists[]{ slot->commands.get() };
			slot->readyValue = UINT64_MAX;
			owner.commandQueue->ExecuteCommandLists(1, lists);
			submitted = true;
			const uint64_t value = nextFence + 1;
			Eval::Check(owner.commandQueue->Signal(completion.get(), value));
			nextFence = value; slot->producerQueue = owner.commandQueue; slot->readyValue = value; slot->statsPending = work->collectStats;
			current = slot;
			dispatchedLights = slot->lightCount;
			failure.clear();
		} catch (const std::exception& error) {
			failure = error.what();
			if (submitted) {
				const uint64_t value = nextFence + 1;
				if (SUCCEEDED(owner.commandQueue->Signal(completion.get(), value))) {
					nextFence = value; slot->readyValue = value;
				}
			} else {
				for (auto& held : slots)
					if (held == slot) { held.reset(); break; }
			}
		}
	}
}
