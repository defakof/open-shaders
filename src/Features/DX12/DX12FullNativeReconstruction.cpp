#include "DX12FullNativeReconstruction.h"
#include "DX12NativeDiagnosticGates.h"
#include <unordered_map>
#include "DX12Control.h"
#include "Globals.h"
#include <bit>
#include "DX12GpuRetirement.h"
#include "Utils/FileSystem.h"

#include <directx/d3dx12.h>
#include <cstring>

namespace DX12Native
{
	using Eval = NativeMaterialEvaluation;
	using namespace MaterialFrameContract;

	// Only immutable shape identity plus unchanged geometry can map instance
	// ordinals across independently published acceleration generations.
	// Header 1 = same immutable scene, 0 = explicit remap, UINT32_MAX = absent.
	// Canonical classes compare the full original indexed draw range, not
	// draw ordinals. Only lifetime-owned static topology tokens are admitted.
	using HistoryDrawKey = std::array<uint64_t, 9>;
	struct HistoryDrawHash {
		size_t operator()(const HistoryDrawKey& key) const noexcept
		{
			size_t result=0;
			for(auto value:key) result ^= std::hash<uint64_t>{}(value)+size_t(0x9e3779b9u)+(result<<6u)+(result>>2u);
			return result;
		}
	};
	static std::vector<uint32_t> BuildHistoryDrawRemap(const NativePBR::RawInputFrame* now, const NativePBR::RawInputFrame* old)
	{
		if(!now || !old || !now->evidence || !old->evidence || !now->evidence->winnerCertified || !old->evidence->winnerCertified)
			return {0u,0u};
		ZoneScopedN("NativeTemporal::DrawRemap");
		const auto nc=uint32_t(now->drawRecords.size()), oc=uint32_t(old->drawRecords.size());
		if(uint64_t(nc)+oc+2u>UINT32_MAX/4u) return {0u,0u};
		std::vector<uint32_t> result(size_t(nc)+oc+2u,0u);
		result[0]=nc; result[1]=oc;
		std::unordered_map<HistoryDrawKey,uint32_t,HistoryDrawHash> classes;
		classes.reserve(oc);
		const auto key=[](const NativePBR::RawInputFrame& frame,const NativePBR::RasterDrawRecord& draw) -> std::optional<HistoryDrawKey> {
			if(!draw.geometryOrdinal || draw.geometryOrdinal>frame.historyGeometryIdentities.size() ||
				!draw.indexed || draw.instanceCount!=1u || draw.firstInstance || draw.reserved ||
				!draw.primitiveCount || !draw.indexCount) return {};
			const auto identity=frame.historyGeometryIdentities[draw.geometryOrdinal-1u];
			if(!identity) return {};
			return HistoryDrawKey{identity, draw.primitiveCount,draw.primitiveBase,draw.indexCount,
				draw.startIndex,draw.indexBufferByteOffset,draw.indexElementBytes,uint32_t(draw.baseVertex),draw.vertexDescriptor};
		};
		for(uint32_t i=0;i<oc;++i) {
			if(auto k=key(*old,old->drawRecords[i])) {
				const auto [it,inserted]=classes.try_emplace(*k,i+1u);
				result[size_t(nc)+2u+i]=it->second;
			}
		}
		for(uint32_t i=0;i<nc;++i) {
			if(auto k=key(*now,now->drawRecords[i])) {
				if(auto it=classes.find(*k);it!=classes.end()) result[2u+i]=it->second;
			}
		}
		return result;
	}

	static std::vector<uint32_t> BuildHistoryGeometryRemap(const TopLevel* now, const TopLevel* old)
	{
		if (!now || !old || !now->inputs || !old->inputs) return { UINT32_MAX };
		if (now == old) return { 1u };
		const auto& current = now->inputs->geometry;
		const auto& previous = old->inputs->geometry;
		ZoneScopedN("NativeTemporal::GeometryRemap");
		// Material-only republication preserves immutable geometry order.
		if (current == previous) return { 1u };
		std::vector<uint32_t> result(current.size()+1u, UINT32_MAX);
		result[0] = 0u;
		std::unordered_map<uint64_t,uint32_t> oldRows;
		oldRows.reserve(previous.size());
		for (uint32_t i=0; i<previous.size(); ++i) {
			const auto& shape=previous[i];
			if (!shape || !shape->identity) continue;
			const auto [it,inserted]=oldRows.try_emplace(shape->identity,i);
			if (!inserted) it->second=UINT32_MAX;
		}
		for (uint32_t i=0; i<current.size(); ++i) {
			const auto& shape=current[i];
			if (!shape || !shape->identity) continue;
			const auto it=oldRows.find(shape->identity);
			if (it==oldRows.end() || it->second==UINT32_MAX) continue;
			const auto& prior=previous[it->second];
			// Recreated shapes are admitted only when exact vertex/index/transform
			// evidence matches; moving/rebuilt geometry rejects locally.
			if (shape==prior || (shape->transform==prior->transform &&
				shape->indices==prior->indices && shape->positions.size()==prior->positions.size() &&
				std::memcmp(shape->positions.data(),prior->positions.data(),shape->positions.size()*sizeof(shape->positions[0]))==0))
				result[i+1u]=it->second;
		}
		return result;
	}

	FullNativeReconstruction::~FullNativeReconstruction()
	{
		current.reset();
		history.reset();
		for (auto& slot : slots) {
			if (!slot || GpuFenceRetired(slot->readyFence.get(), slot->readyValue))
				continue;
			std::vector<FenceDependency> dependencies{ FencePoint(slot->readyFence.get(), slot->readyValue) };
			RetireAfterFences(std::move(slot), owner.d3d12Device, std::move(dependencies));
		}
	}

	void FullNativeReconstruction::Poll(uint32_t frame)
	{
		if (current && current->frame != frame) {
			history = frame - current->frame == 1u ? current : nullptr;
			current.reset();
		}
		if (history && frame - history->frame != 1u)
			history.reset();
		// A completed consumer no longer needs its predecessor. Break history
		// chains before choosing reusable slots, even if the latest frame is held.
		for (auto& slot : slots) {
			if (!slot)
				continue;
			if (slot->readyValue == UINT64_MAX && completion && owner.commandQueue &&
				completion->GetCompletedValue() != UINT64_MAX) {
				const auto rescue = nextValue + 1;
				if (SUCCEEDED(owner.commandQueue->Signal(completion.get(), rescue))) {
					nextValue = rescue;
					slot->readyValue = rescue;
				}
			}
			if (GpuFenceRetired(slot->readyFence.get(), slot->readyValue)) {
				slot->historyInput.reset();
				slot->historyGeometryRemap=nullptr;
				slot->historyDrawRemap=nullptr;
			}
		}
		for (auto& slot : slots) {
			if (slot && slot.use_count() == 1 && GpuFenceRetired(slot->readyFence.get(), slot->readyValue)) {
				slot->material.reset();
				slot->direct.reset();
				slot->indirect.reset();
				slot->rasterEvidence.reset();
			}
		}
	}

	std::shared_ptr<const FullNativeReconstructionFrame> FullNativeReconstruction::Get(uint32_t frame) const
	{
		return current && current->frame == frame && current->readyFence &&
			ValidProducerSignal(current->readyValue, current->readyFence->GetCompletedValue()) ? current : nullptr;
	}

	void FullNativeReconstruction::Initialize(const GraphicsBackend& backend)
	{
		if (pipeline) {
			if (owner.d3d12Device.get() != backend.d3d12Device.get() || owner.commandQueue.get() != backend.commandQueue.get())
				throw std::runtime_error("Full Native reconstruction backend changed");
			return;
		}
		auto* device = backend.d3d12Device.get();
		const auto shader = Util::FileHelpers::ReadBoundedBinary(Util::PathHelpers::GetShadersPath() / "NativeComposite" / "FullNativeReconstructionV2.dxil", 16 * VideoMemoryBudget::kMiB);
		CD3DX12_DESCRIPTOR_RANGE depthRanges[11];
		depthRanges[0].Init(D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 1, 3, 0, 0);
		depthRanges[1].Init(D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 1, 6, 0, 1);
		depthRanges[2].Init(D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 1, 9, 0, 2);
		depthRanges[3].Init(D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 1, 11, 0, 3);
		depthRanges[4].Init(D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 1, 12, 0, 4);
		depthRanges[5].Init(D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 1, 13, 0, 5);
		depthRanges[6].Init(D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 1, 20, 0, 6);
		depthRanges[7].Init(D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 1, 21, 0, 7);
		depthRanges[8].Init(D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 1, 22, 0, 8);
		// Visibility evidence uses the existing table: no extra root DWORDs.
		depthRanges[9].Init(D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 1, 23, 0, 9);
		depthRanges[10].Init(D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 1, 24, 0, 10);
		CD3DX12_ROOT_PARAMETER parameters[21];
		parameters[0].InitAsShaderResourceView(0);
		parameters[1].InitAsShaderResourceView(1);
		parameters[2].InitAsShaderResourceView(2);
		parameters[3].InitAsDescriptorTable(11, depthRanges);
		parameters[4].InitAsUnorderedAccessView(0);
		parameters[5].InitAsConstants(23, 0);
		parameters[6].InitAsShaderResourceView(4);
		parameters[7].InitAsShaderResourceView(5);
		parameters[8].InitAsShaderResourceView(7);
		parameters[9].InitAsShaderResourceView(8);
		parameters[10].InitAsShaderResourceView(10);
		parameters[11].InitAsUnorderedAccessView(1);
		parameters[12].InitAsUnorderedAccessView(2);
		parameters[13].InitAsUnorderedAccessView(3);
		for(UINT n=0;n<4;++n) parameters[14+n].InitAsShaderResourceView(14+n);
		parameters[18].InitAsConstants(4,1);
		parameters[19].InitAsShaderResourceView(18);
		parameters[20].InitAsShaderResourceView(19);
		// 64 DWORDs including the two authored-environment SRVs.
		CD3DX12_ROOT_SIGNATURE_DESC signature(UINT(std::size(parameters)), parameters);
		winrt::com_ptr<ID3DBlob> blob, errors;
		winrt::com_ptr<ID3D12RootSignature> newRoot;
		winrt::com_ptr<ID3D12PipelineState> newPipeline;
		winrt::com_ptr<ID3D12Fence> newFence;
		DX::ThrowIfFailed(D3D12SerializeRootSignature(&signature, D3D_ROOT_SIGNATURE_VERSION_1, blob.put(), errors.put()));
		DX::ThrowIfFailed(device->CreateRootSignature(0, blob->GetBufferPointer(), blob->GetBufferSize(), IID_PPV_ARGS(newRoot.put())));
		D3D12_COMPUTE_PIPELINE_STATE_DESC pso{};
		pso.pRootSignature = newRoot.get();
		pso.CS = { shader.data(), shader.size() };
		DX::ThrowIfFailed(device->CreateComputePipelineState(&pso, IID_PPV_ARGS(newPipeline.put())));
		DX::ThrowIfFailed(device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(newFence.put())));
		owner = backend;
		root = std::move(newRoot);
		pipeline = std::move(newPipeline);
		completion = std::move(newFence);
	}

	void FullNativeReconstruction::Dispatch(const GraphicsBackend& backend,
		std::shared_ptr<const NativeScreenProbe::MaterialFrame> material,
		std::shared_ptr<const DirectLightingFrame> direct, std::shared_ptr<const IndirectLightingFrame> indirect,
		uint32_t pluginFrame, bool resetHistory)
	{
		if (!globals::features::dx12Control.WantsMaterialPreparation() || !material ||
			!material->IsCoherent(material->frame, material->width, material->height))
			return;
		Poll(material->frame);
		if (current && current->frame == material->frame)
			return;
		current.reset();
		const auto matches = [&](const auto& signal) {
			return signal && signal->material == material && signal->frame == material->frame &&
				signal->width == material->width && signal->height == material->height && signal->samples &&
				ValidLayout(signal->width, signal->height, signal->rowPitch, kLightingStride) &&
				signal->readyFence && ValidProducerSignal(signal->readyValue, signal->readyFence->GetCompletedValue());
		};
		if (!matches(direct)) direct.reset();
		if (!matches(indirect)) indirect.reset();
		const uint32_t quality = material->quality;
		if (direct && direct->quality != quality) direct.reset();
		if (indirect && indirect->quality != quality) indirect.reset();
		const uint32_t available = (direct ? DirectLightingFrame::available : 0u) | (indirect ? indirect->available : 0u) |
			uint32_t(Emission);
		const uint64_t bytes = uint64_t(material->width) * material->height * kLightingStride;
		if (!available || !bytes || bytes > UINT32_MAX / 2u)
			return;
		const RasterIdentityStamp rasterStamp{ material->frame, material->scope, 0, 0 };
		const StationaryHistoryIdentity stamp{ material->frame, pluginFrame, material->width, material->height,
			material->scope, available, material->geometryRevision, material->materialRevision,
			indirect ? indirect->environmentContentRevision : 0u, resetHistory,
			indirect && indirect->environment ? indirect->environment->stamp.epoch : 0u, indirect && indirect->screenSpaceReflections };
		const auto sameCamera = [](const auto& a, const auto& b) {
			return std::memcmp(&a.CameraProjUnjitteredInverse, &b.CameraProjUnjitteredInverse, sizeof(a.CameraProjUnjitteredInverse)) == 0 &&
				std::memcmp(&a.CameraViewInverse, &b.CameraViewInverse, sizeof(a.CameraViewInverse)) == 0 &&
				std::memcmp(&a.CameraPosAdjust, &b.CameraPosAdjust, sizeof(a.CameraPosAdjust)) == 0;
		};
		const auto gates = material->rawRasterEvidence ? material->rawRasterEvidence->diagnosticGates : 0u;
		const auto oldEvidence = history && history->material ? history->material->rawRasterEvidence : nullptr;
		const auto oldGates = oldEvidence ? oldEvidence->diagnosticGates : 0u;
		// Diagnostic comparison uses a separately qualified predecessor, not
		// permission to reuse its radiance. No extra retained frame or GPU wait.
		const bool compare = (gates & DiagnosticGates::TemporalView) && history && history->material &&
			history->readyFence && ValidProducerSignal(history->readyValue, history->readyFence->GetCompletedValue()) &&
			!stamp.reset && stamp.frame - history->frame == 1u && stamp.pluginFrame - history->historyIdentity.pluginFrame == 1u &&
			stamp.scope == history->material->scope && material->width == history->width && material->height == history->height &&
			history->material->IsCoherent(history->frame, history->width, history->height) &&
			material->raster->jitter.valid && history->material->raster->jitter.valid &&
			(material->raster->motionValid || sameCamera(history->material->raster->camera, material->raster->camera));
		const bool experimentalHistory = (material->rawRasterEvidence && material->rawRasterEvidence->diagnosticBypass) ||
			(oldEvidence && oldEvidence->diagnosticBypass);
		const bool historyValid = NativeTemporalEnabled(quality) && history && history->material && history->readyFence && history->quality == quality &&
			(gates & DiagnosticGates::DefaultMask) == (oldGates & DiagnosticGates::DefaultMask) &&
			stamp.CanReuse(history->historyIdentity) &&
			!experimentalHistory && // D14: diagnostic raster evidence never admits radiance history.
			ValidProducerSignal(history->readyValue, history->readyFence->GetCompletedValue()) &&
			history->material->IsCoherent(history->frame, history->width, history->height) &&
			// Scene generation and material publication changes are resolved at
			// the reprojected receiver using immutable geometry and material evidence.
			material->raster->jitter.valid && history->material->raster->jitter.valid &&
			(material->raster->motionValid || sameCamera(history->material->raster->camera, material->raster->camera));
		if (material->frame % 120u == 0u || (gates & DiagnosticGates::TraceMask))
			logger::info("[NativeQuality] frame={} preset={} internal={}x{} trace={}x{} checkerboard={} spatial={} radius={} temporal={} blend={} singlePrevious={} historyAccepted={}",
				material->frame, quality, material->width, material->height,
				ShadowPhysicalWidth(ShadowLogicalExtent(material->width, quality), quality), ShadowLogicalExtent(material->height, quality),
				NativeCheckerboard(quality), NativeSpatialEnabled(quality), ShadowReconstructionRadius(quality), NativeTemporalEnabled(quality),
				ShadowTemporalFrames(quality), NativeSinglePreviousFrame(quality), historyValid);
		if(gates & DiagnosticGates::TraceMask)
			logger::info("[D13] frame={} historyAccepted={} comparison={} diagnostic={} predecessor={} sceneMatch={} rasterRevisionMatch={} stampMatch={} reset={}",
				material->frame,historyValid,compare,experimentalHistory,history?history->frame:UINT32_MAX,
				history&&history->material&&history->material->scene==material->scene,
				history&&history->material&&history->material->rasterMaterialRevision==material->rasterMaterialRevision,
				history&&stamp.CanReuse(history->historyIdentity),stamp.reset);
		if (gates & DiagnosticGates::TraceMask) {
			logger::info("[NativeTemporal] frame={} predecessor={} extentMatch={} qualityMatch={} scopeMatch={} consecutive={} motionOrStationary={} jitterValid={} gateMatch={} producerSignal={} environmentMatch={}",
				material->frame, history?history->frame:UINT32_MAX, history&&history->width==material->width&&history->height==material->height,
				history&&history->quality==quality, history&&history->historyIdentity.scope==stamp.scope,
				history&&stamp.frame-history->historyIdentity.frame==1u&&stamp.pluginFrame-history->historyIdentity.pluginFrame==1u,
				history&&history->material&&(material->raster->motionValid||sameCamera(history->material->raster->camera,material->raster->camera)),
				history&&history->material&&material->raster->jitter.valid&&history->material->raster->jitter.valid,
				(gates&DiagnosticGates::DefaultMask)==(oldGates&DiagnosticGates::DefaultMask),
				history&&history->readyFence&&ValidProducerSignal(history->readyValue,history->readyFence->GetCompletedValue()),
				history&&stamp.SameEnvironmentContent(history->historyIdentity));
		}
		if (!historyValid && !compare) history.reset();

		std::shared_ptr<FullNativeReconstructionFrame>* selected = nullptr;
		bool submitted = false;
		try {
			Initialize(backend);
			for (auto& slot : slots) {
				if (slot && slot->readyValue == UINT64_MAX && completion->GetCompletedValue() != UINT64_MAX) {
					const auto rescue = nextValue + 1;
					if (SUCCEEDED(owner.commandQueue->Signal(completion.get(), rescue))) {
						nextValue = rescue;
						slot->readyValue = rescue;
					}
				}
				if (!slot || (slot.use_count() == 1 && GpuFenceRetired(slot->readyFence.get(), slot->readyValue))) {
					if (slot) {
						slot->material.reset();
						slot->direct.reset();
						slot->indirect.reset();
					slot->rasterEvidence.reset();
					}
					if (!selected || (slot && slot->width == material->width && slot->height == material->height))
						selected = &slot;
				}
			}
			if (!selected || completion->GetCompletedValue() == UINT64_MAX)
				return;
			auto& slot = *selected;
			auto* device = backend.d3d12Device.get();
			const bool fresh = !slot || slot->width != material->width || slot->height != material->height;
			if (fresh) {
				const auto desc = CD3DX12_RESOURCE_DESC::Buffer(bytes, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS);
				const auto maskDesc = CD3DX12_RESOURCE_DESC::Buffer(bytes / 4, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS);
				const uint64_t radianceBytes = uint64_t(material->width) * material->height * FullNativeReconstructionFrame::environmentRadianceStride;
				const auto radianceDesc = CD3DX12_RESOURCE_DESC::Buffer(radianceBytes, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS);
				const auto radianceAllocation = device->GetResourceAllocationInfo(0, 1, &radianceDesc).SizeInBytes;
				const uint64_t historyBytes = uint64_t(material->width) * material->height * FullNativeReconstructionFrame::historySignalStride;
				const auto historyDesc = CD3DX12_RESOURCE_DESC::Buffer(historyBytes, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS);
				const auto historyAllocation = device->GetResourceAllocationInfo(0, 1, &historyDesc).SizeInBytes;
				const auto sampleAllocation = device->GetResourceAllocationInfo(0, 1, &desc).SizeInBytes;
				const auto maskAllocation = device->GetResourceAllocationInfo(0, 1, &maskDesc).SizeInBytes;
				if (sampleAllocation == UINT64_MAX || maskAllocation == UINT64_MAX || sampleAllocation > UINT64_MAX - maskAllocation ||
					radianceAllocation == UINT64_MAX || sampleAllocation + maskAllocation > UINT64_MAX - radianceAllocation ||
					historyAllocation == UINT64_MAX ||
					sampleAllocation + maskAllocation + radianceAllocation > UINT64_MAX - historyAllocation ||
					sampleAllocation + maskAllocation + radianceAllocation + historyAllocation > budget.Query(device, 0).effectiveBytes)
					return;
				auto replacement = std::make_shared<FullNativeReconstructionFrame>();
				replacement->samples = Eval::Buffer(device, bytes, D3D12_HEAP_TYPE_DEFAULT, D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS);
				replacement->ownershipMask = Eval::Buffer(device, bytes / 4, D3D12_HEAP_TYPE_DEFAULT, D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS);
				replacement->environmentRadiance = Eval::Buffer(device, radianceBytes, D3D12_HEAP_TYPE_DEFAULT, D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS);
				replacement->historySignals = Eval::Buffer(device, historyBytes, D3D12_HEAP_TYPE_DEFAULT, D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS);
				replacement->allocationBytes = sampleAllocation + maskAllocation + radianceAllocation + historyAllocation;
				const D3D12_DESCRIPTOR_HEAP_DESC heap{ D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, 11,
					D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE, 0 };
				DX::ThrowIfFailed(device->CreateDescriptorHeap(&heap, IID_PPV_ARGS(replacement->depthDescriptors.put())));
				DX::ThrowIfFailed(device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(replacement->allocator.put())));
				DX::ThrowIfFailed(device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, replacement->allocator.get(), pipeline.get(), IID_PPV_ARGS(replacement->commands.put())));
				slot = std::move(replacement);
			} else {
				DX::ThrowIfFailed(slot->allocator->Reset());
				DX::ThrowIfFailed(slot->commands->Reset(slot->allocator.get(), pipeline.get()));
			}
			slot->material = std::move(material);
			slot->direct = std::move(direct);
			slot->indirect = std::move(indirect);
			slot->frame = slot->material->frame;
			slot->width = slot->material->width;
			slot->height = slot->material->height;
			slot->rowPitch = slot->width * kLightingStride;
			slot->available = available;
			slot->nativeSessionAuthority = true; // Session-latched policy admitted dispatch.
			// Coverage is diagnostic, independent of session authority and pixel validity.
			// Selected lights and environment-only indirect are not complete raster coverage.
			slot->completeLightingCoverage = slot->direct && slot->indirect &&
				slot->direct->coverage == LightingCoverage::CompleteRasterReplacement &&
				slot->indirect->coverage == LightingCoverage::CompleteRasterReplacement &&
				(available & kOpaqueRequired) == kOpaqueRequired;
			const auto& raw = slot->material->rawRasterEvidence;
			slot->rasterEvidence = raw && raw->Matches(rasterStamp, slot->width, slot->height) ? raw : nullptr;
			if (slot->rasterEvidence && (slot->rasterEvidence->width < slot->width || slot->rasterEvidence->height < slot->height))
				slot->rasterEvidence.reset();
			slot->historyIdentity = stamp;
			slot->quality = quality;
			slot->historyInput = std::move(history);
			slot->reconstruction = historyValid ? ReconstructionState::Temporal : (NativeSpatialEnabled(quality) ? ReconstructionState::Spatial : ReconstructionState::Raw);
			slot->root = root;
			slot->pipeline = pipeline;
			slot->readyFence = completion;
			slot->readyValue = UINT64_MAX;
			auto* cmd = slot->commands.get();
			auto* depth = slot->material->raster->depth->resource.get();
			const auto address = slot->material->samples->GetGPUVirtualAddress();
			const auto* previous = slot->historyInput.get();
			auto* previousDepth = previous ? previous->material->raster->depth->resource.get() : depth;
			const auto increment = device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
			const auto cpu = slot->depthDescriptors->GetCPUDescriptorHandleForHeapStart();
			D3D12_SHADER_RESOURCE_VIEW_DESC depthView{};
			depthView.Format = DXGI_FORMAT_R32_FLOAT;
			depthView.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
			depthView.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
			depthView.Texture2D.MipLevels = 1;
			device->CreateShaderResourceView(depth, &depthView, cpu);
			device->CreateShaderResourceView(previousDepth, &depthView, { cpu.ptr + SIZE_T(increment) });
			const auto evidence = slot->rasterEvidence;
			slot->rasterWinnerCertified = evidence && evidence->evidence->winnerCertified;
			auto* evidenceTexture = evidence ? evidence->planes[0]->resource.get() : nullptr;
			auto* evidenceDepth = evidence ? evidence->planes[1]->resource.get() : nullptr;
			auto* participation = evidence ? evidence->evidence->texture->resource.get() : nullptr;
			auto integerView = depthView;
			integerView.Format = DXGI_FORMAT_R32G32B32A32_UINT;
			device->CreateShaderResourceView(evidenceTexture, &integerView, { cpu.ptr + SIZE_T(2) * increment });
			device->CreateShaderResourceView(evidenceDepth, &integerView, { cpu.ptr + SIZE_T(4) * increment });
			auto witnessView = depthView;
			witnessView.Format = DXGI_FORMAT_R16G16B16A16_UNORM;
			device->CreateShaderResourceView(participation, &witnessView, { cpu.ptr + SIZE_T(5) * increment });
			auto* motion = slot->material->raster->motionValid ? slot->material->raster->motion->resource.get() : nullptr;
			auto motionView = depthView;
			motionView.Format = motion ? motion->GetDesc().Format : DXGI_FORMAT_R16G16_FLOAT;
			device->CreateShaderResourceView(motion, &motionView, { cpu.ptr + SIZE_T(3) * increment });
			// No temporal reads in Raw or on a rejected predecessor; bind null SRVs
			// rather than allocate two upload resources on every such frame.
			const auto remap = historyValid ? BuildHistoryGeometryRemap(slot->material->scene.get(), previous->material->scene.get()) : std::vector<uint32_t>{};
			slot->historyGeometryRemap=nullptr;
			if (!remap.empty()) slot->historyGeometryRemap=Eval::Table(device,remap);
			D3D12_SHADER_RESOURCE_VIEW_DESC remapView{};
			remapView.Format = DXGI_FORMAT_R32_TYPELESS;
			remapView.ViewDimension = D3D12_SRV_DIMENSION_BUFFER;
			remapView.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
			remapView.Buffer.NumElements = static_cast<UINT>(std::max<size_t>(1u, remap.size()));
			remapView.Buffer.Flags = D3D12_BUFFER_SRV_FLAG_RAW;
			device->CreateShaderResourceView(slot->historyGeometryRemap.get(), &remapView, { cpu.ptr + SIZE_T(6) * increment });
			const auto oldEvidence=previous ? previous->rasterEvidence : nullptr;
			auto* oldIdentity=oldEvidence ? oldEvidence->planes[0]->resource.get() : nullptr;
			device->CreateShaderResourceView(oldIdentity,&integerView,{cpu.ptr+SIZE_T(7)*increment});
			const auto drawRemap=historyValid ? BuildHistoryDrawRemap(evidence.get(),oldEvidence.get()) : std::vector<uint32_t>{};
			slot->historyDrawRemap=nullptr;
			if (!drawRemap.empty()) slot->historyDrawRemap=Eval::Table(device,drawRemap);
			remapView.Buffer.NumElements=static_cast<UINT>(std::max<size_t>(2u, drawRemap.size()));
			device->CreateShaderResourceView(slot->historyDrawRemap.get(),&remapView,{cpu.ptr+SIZE_T(8)*increment});
			const auto visibility = [&](const DirectLightingFrame* frame) -> ID3D12Resource* {
				return frame && frame->visibility && frame->width == slot->width && frame->height == slot->height &&
					frame->visibilityRowPitch == slot->width * sizeof(uint32_t) ? frame->visibility.get() : nullptr;
			};
			auto* currentVisibility=historyValid ? visibility(slot->direct.get()) : nullptr;
			auto* previousVisibility=historyValid ? visibility(previous->direct.get()) : nullptr;
			const bool visibilityPair=currentVisibility && previousVisibility;
			remapView.Buffer.NumElements=visibilityPair ? slot->width*slot->height : 1u;
			device->CreateShaderResourceView(visibilityPair?currentVisibility:nullptr,&remapView,{cpu.ptr+SIZE_T(9)*increment});
			device->CreateShaderResourceView(visibilityPair?previousVisibility:nullptr,&remapView,{cpu.ptr+SIZE_T(10)*increment});
			const auto jitterDelta = previous ? HistoryJitterDelta(slot->material->raster->jitter, previous->material->raster->jitter) : PixelJitter{};
			ID3D12DescriptorHeap* heaps[]{ slot->depthDescriptors.get() };
			cmd->SetDescriptorHeaps(1, heaps);
			cmd->SetComputeRootSignature(root.get());
			cmd->SetComputeRootShaderResourceView(0, address);
			cmd->SetComputeRootShaderResourceView(1, slot->direct ? slot->direct->samples->GetGPUVirtualAddress() : address);
			cmd->SetComputeRootShaderResourceView(2, slot->indirect ? slot->indirect->samples->GetGPUVirtualAddress() : address);
			cmd->SetComputeRootDescriptorTable(3, slot->depthDescriptors->GetGPUDescriptorHandleForHeapStart());
			cmd->SetComputeRootShaderResourceView(6, previous ? previous->historySignals->GetGPUVirtualAddress() : address);
			cmd->SetComputeRootShaderResourceView(7, previous ? previous->material->samples->GetGPUVirtualAddress() : address);
			cmd->SetComputeRootShaderResourceView(8, slot->material->rayIdentity->GetGPUVirtualAddress());
			cmd->SetComputeRootShaderResourceView(9, previous ? previous->material->rayIdentity->GetGPUVirtualAddress() : slot->material->rayIdentity->GetGPUVirtualAddress());
			cmd->SetComputeRootUnorderedAccessView(4, slot->samples->GetGPUVirtualAddress());
			cmd->SetComputeRootShaderResourceView(10, evidence ? evidence->drawTable->GetGPUVirtualAddress() : slot->material->rayIdentity->GetGPUVirtualAddress());
			cmd->SetComputeRootUnorderedAccessView(11, slot->ownershipMask->GetGPUVirtualAddress());
			cmd->SetComputeRootUnorderedAccessView(12, slot->environmentRadiance->GetGPUVirtualAddress());
			cmd->SetComputeRootUnorderedAccessView(13, slot->historySignals->GetGPUVirtualAddress());
			const auto& oldMaterial=previous?previous->material:slot->material;
			cmd->SetComputeRootShaderResourceView(14,slot->material->specializedDirectory->GetGPUVirtualAddress());
			cmd->SetComputeRootShaderResourceView(15,slot->material->specializedPool->GetGPUVirtualAddress());
			cmd->SetComputeRootShaderResourceView(16,oldMaterial->specializedDirectory->GetGPUVirtualAddress());
			cmd->SetComputeRootShaderResourceView(17,oldMaterial->specializedPool->GetGPUVirtualAddress());
			const uint32_t specializedConstants[]{slot->material->specializedCapacity,oldMaterial->specializedCapacity,
				(slot->material->HasSpecialized()?1u:0u)|(slot->material->HasAuthoredEnvironment()?2u:0u),
				(previous&&oldMaterial->HasSpecialized()?1u:0u)|(previous&&oldMaterial->HasAuthoredEnvironment()?2u:0u)};
			cmd->SetComputeRoot32BitConstants(18,4,specializedConstants,0);
			cmd->SetComputeRootShaderResourceView(19,slot->material->HasAuthoredEnvironment()?slot->material->authoredEnvironment->GetGPUVirtualAddress():address);
			cmd->SetComputeRootShaderResourceView(20,previous&&oldMaterial->HasAuthoredEnvironment()?oldMaterial->authoredEnvironment->GetGPUVirtualAddress():address);
			// These are change indicators, not whole-frame history invalidation.
			const bool environmentChanged=historyValid && !stamp.SameEnvironmentContent(previous->historyIdentity);
			const bool geometryChanged=historyValid && (stamp.geometryRevision!=previous->historyIdentity.geometryRevision ||
				bool(slot->material->scene)!=bool(previous->material->scene) ||
				(slot->direct && previous->direct && (slot->direct->staticVisibilityAvailable!=previous->direct->staticVisibilityAvailable ||
					slot->direct->dynamicVisibilityAvailable!=previous->direct->dynamicVisibilityAvailable)));
			const uint32_t historyChangeFlags=(environmentChanged?1u:0u)|(geometryChanged?2u:0u)|(visibilityPair?4u:0u);
			const uint32_t constants[]{ slot->width, slot->height, slot->material->rowPitch,
				slot->direct ? slot->direct->rowPitch : 0u, slot->indirect ? slot->indirect->rowPitch : 0u, available,
				previous ? previous->material->rowPitch : 0u, historyValid ? 1u : 0u,
				slot->material->rayIdentityRowPitch, previous ? previous->material->rayIdentityRowPitch : 0u, evidence ? evidence->ConsumerDrawCount({slot->frame,slot->material->scope,slot->material->scene ? slot->material->scene->geometryRevision : 0u,slot->material->scene ? slot->material->materialRevision : 0u}) : 0u,
				(evidence && evidence->AllowsRasterEvaluation()) ? 1u : 0u, slot->completeLightingCoverage ? 1u : 0u,
				slot->direct ? DirectLightingFrame::available : 0u, slot->indirect ? slot->indirect->available : 0u, quality, slot->frame,
				motion ? 1u : 0u, std::bit_cast<uint32_t>(jitterDelta.x), std::bit_cast<uint32_t>(jitterDelta.y),
				historyValid && slot->indirect && previous->indirect ? 1u : 0u,
				historyChangeFlags, gates | (compare ? (1u << 19) : 0u) };
			cmd->SetComputeRoot32BitConstants(5, 23, constants, 0);
			const D3D12_RESOURCE_BARRIER begin[]{
				CD3DX12_RESOURCE_BARRIER::Transition(depth, D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE),
				CD3DX12_RESOURCE_BARRIER::Transition(slot->samples.get(), D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_UNORDERED_ACCESS),
				CD3DX12_RESOURCE_BARRIER::Transition(slot->ownershipMask.get(), D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_UNORDERED_ACCESS),
				CD3DX12_RESOURCE_BARRIER::Transition(slot->environmentRadiance.get(), D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_UNORDERED_ACCESS),
				CD3DX12_RESOURCE_BARRIER::Transition(slot->historySignals.get(), D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_UNORDERED_ACCESS)
			};
			cmd->ResourceBarrier(ARRAYSIZE(begin), begin);
			if (motion) {
				const auto barrier = CD3DX12_RESOURCE_BARRIER::Transition(motion, D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
				cmd->ResourceBarrier(1, &barrier);
			}
			for (auto* resource : { evidenceTexture, evidenceDepth, participation, oldIdentity!=evidenceTexture?oldIdentity:nullptr }) {
				if (!resource) continue;
				const auto barrier = CD3DX12_RESOURCE_BARRIER::Transition(resource, D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
				cmd->ResourceBarrier(1, &barrier);
			}
			if (previousDepth != depth) {
				const auto barrier = CD3DX12_RESOURCE_BARRIER::Transition(previousDepth, D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
				cmd->ResourceBarrier(1, &barrier);
			}
			cmd->Dispatch((slot->width + 7) / 8, (slot->height + 7) / 8, 1);
			const D3D12_RESOURCE_BARRIER end[]{
				CD3DX12_RESOURCE_BARRIER::Transition(depth, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_COMMON),
				CD3DX12_RESOURCE_BARRIER::Transition(slot->samples.get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COMMON),
				CD3DX12_RESOURCE_BARRIER::Transition(slot->ownershipMask.get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COMMON),
				CD3DX12_RESOURCE_BARRIER::Transition(slot->environmentRadiance.get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COMMON),
				CD3DX12_RESOURCE_BARRIER::Transition(slot->historySignals.get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COMMON)
			};
			cmd->ResourceBarrier(ARRAYSIZE(end), end);
			if (motion) {
				const auto barrier = CD3DX12_RESOURCE_BARRIER::Transition(motion, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_COMMON);
				cmd->ResourceBarrier(1, &barrier);
			}
			for (auto* resource : { evidenceTexture, evidenceDepth, participation, oldIdentity!=evidenceTexture?oldIdentity:nullptr }) {
				if (!resource) continue;
				const auto barrier = CD3DX12_RESOURCE_BARRIER::Transition(resource, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_COMMON);
				cmd->ResourceBarrier(1, &barrier);
			}
			if (previousDepth != depth) {
				const auto barrier = CD3DX12_RESOURCE_BARRIER::Transition(previousDepth, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_COMMON);
				cmd->ResourceBarrier(1, &barrier);
			}
			DX::ThrowIfFailed(cmd->Close());
			DX::ThrowIfFailed(backend.commandQueue->Wait(slot->material->producerFence.get(), slot->material->producerValue));
			if (slot->direct) DX::ThrowIfFailed(backend.commandQueue->Wait(slot->direct->readyFence.get(), slot->direct->readyValue));
			if (slot->indirect) DX::ThrowIfFailed(backend.commandQueue->Wait(slot->indirect->readyFence.get(), slot->indirect->readyValue));
			if (previous) DX::ThrowIfFailed(backend.commandQueue->Wait(previous->readyFence.get(), previous->readyValue));
			if (evidence) {
				DX::ThrowIfFailed(backend.commandQueue->Wait(evidence->readyFence.get(), evidence->readyValue));
				DX::ThrowIfFailed(backend.commandQueue->Wait(evidence->evidence->readyFence.get(), evidence->evidence->readyValue));
			}
			ID3D12CommandList* lists[]{ cmd };
			backend.commandQueue->ExecuteCommandLists(1, lists);
			submitted = true;
			const auto value = nextValue + 1;
			DX::ThrowIfFailed(backend.commandQueue->Signal(completion.get(), value));
			nextValue = value;
			slot->readyValue = value;
			current = slot;
			if (slot->frame % 120u == 0u) logger::info("[D01] frame={} reconstruction submitted fence={} contributions={} certified={}", slot->frame, value, available, slot->rasterWinnerCertified);
			failureLogged = false;
		} catch (const std::exception& error) {
			if (selected && *selected && !submitted)
				selected->reset();
			if (!failureLogged) {
				logger::warn("[NativeComposite] Full Native reconstruction unavailable: {}", error.what());
				failureLogged = true;
			}
		}
	}
}
