#pragma once

#include "Features/NativePBR/NativeExtendedMaterialSettings.h"
#include "DX12GpuTimestampPair.h"
#include "DX12NativeAcquisition.h"

#include "DX12NativeAcceleration.h"
#include "DX12NativeRasterCapture.h"
#include "DX12ProjectedInputs.h"
#include "DX12GpuRetirement.h"
#include "DX12MaterialFrameContract.h"
#include "Features/NativePBR/NativeRawInputCapture.h"
#include "Features/NativePBR/NativeFresnelPolicy.h"
#include "Features/NativePBR/NativeWetnessPolicy.h"
#include "Features/NativePBR/SpecializedMaterialAbi.h"
#include "../../../package/Shaders/Common/NativeShadowRT.hlsli"
#include "Utils/FileSystem.h"
#include "DX12TaskScheduler.h"
#include "DX12MaterialSnapshotBudget.h"
#include <atomic>
#include <unordered_map>
#include <unordered_set>

namespace DX12Native
{
	// Optional visible-pixel material generation. No final-color writes or CPU fence waits.
	// Full-resolution results stay on GPU; only aggregate counts are read back.
	class NativeScreenProbe
	{
		using Eval = NativeMaterialEvaluation;
		static constexpr uint32_t kWidth = 64, kHeight = 36;
		static constexpr uint32_t kCoverageCounterCount = 12;
		static constexpr uint32_t kDiagnosticCounterStart = kCoverageCounterCount + NativePBR::SpecializedMaterial::CounterWords;
		static constexpr uint32_t kDiagnosticCounterCount = 9;
		static_assert(kDiagnosticCounterStart == 29); // D02 shader counter offset, after unchanged specialized counters
		static constexpr uint32_t kProceduralCounterStart = kDiagnosticCounterStart + kDiagnosticCounterCount;
		static constexpr uint32_t kProceduralCounterCount = 10;
		static_assert(kProceduralCounterStart == 38);
		static constexpr uint32_t kCounterCount = kProceduralCounterStart + kProceduralCounterCount;
		static constexpr uint64_t kSpecializedCounterOffset = kCoverageCounterCount * sizeof(uint32_t);
		static constexpr uint64_t kCounterBytes = kCounterCount * sizeof(uint32_t);
		static constexpr uint64_t kTimestampOffset=(kCounterBytes+7u)&~7ull;
		static constexpr uint32_t kSampleStride = MaterialFrameContract::kMaterialStride; // four packed float4 values
		static_assert(kSampleStride == NativePBR::kPackedScreenSampleStride);
		struct Camera
		{
			Matrix projectionInverse, viewInverse;
			float4 positionAdjust;
			uint32_t width, height, gridWidth, gridHeight, collectStats, parallaxEnabled, parallaxWarpFixEnabled, parallaxShadowEnabled;
			float mipBias;
			uint32_t projectionRows, projectionFrame, hasRawInput, quality, transformCount, rasterBindingCount, rasterRecordCount, sceneRecordCount, rasterSourceCount, hasSecondaryScene, hasRasterRayMapping, rasterPreparedSourceCount;
			uint32_t diagnosticRayProbe, diagnosticGates;
			uint32_t authoredEnvironmentEnabled;
			NativePBR::FresnelPolicy fresnel;
			NativePBR::WetnessPolicy wetness;
		};
		static_assert(offsetof(Camera,fresnel)==240);
		static_assert(offsetof(Camera,wetness)==272);
		static_assert(sizeof(Camera)==976);
		static constexpr uint32_t kCameraBytes=(sizeof(Camera)+255u)&~255u;
		struct OutputAllocation
		{
			winrt::com_ptr<ID3D12Resource> resource, rayIdentity, materialLobes, specializedDirectory, specializedPool, authoredEnvironment;
			// materialLobes is now exclusively the independent parallax-shadow plane (or a 4-byte unused binding).
			uint64_t bytes=0, identityBytes=0, lobeBytes=0, allocationBytes=0, specializedAllocationBytes=0;
			uint64_t requestedShadowBytes=0, directoryBytes=0, payloadBytes=0, requestedAuthoredBytes=0, authoredBytes=0;
			uint32_t specializedCapacity=0;
			bool specializedEnabled=false;
			bool shaderReadable=false;
		};
		struct SnowBakeAttempt
		{
			std::shared_ptr<const PreparedSnowProjection> projection;
			std::shared_ptr<const DX12::Shape> shape;
			std::shared_ptr<SnowCoverageStore> store;
			std::shared_ptr<SnowBakePlan> plan;
			winrt::com_ptr<ID3D12Resource> work, readback, header;
			winrt::com_ptr<ID3D12PipelineState> pipeline;
			uint64_t bytes=0,workBytes=0;
			uint32_t scope=0,instance=0,row=0,triangles=0,startWord=0,chunkWords=0;
			bool measure=false;
		};
		struct Submission
		{
			std::shared_ptr<const RasterFrame> raster;
			std::shared_ptr<const TopLevel> scene;
			std::shared_ptr<const ProjectedInputFrame> projection;
			std::shared_ptr<const NativePBR::RawInputFrame> rawInputs;
			std::shared_ptr<const Eval> rasterEvaluation;
			std::vector<Eval::Upload> rasterUploads;
			winrt::com_ptr<ID3D12CommandAllocator> rasterUploadAllocator;
			winrt::com_ptr<ID3D12GraphicsCommandList> rasterUploadCommands;
			winrt::com_ptr<ID3D12Resource> projectionLookup, transforms, emptyTable, rasterMaterialLookup, rasterProjectionLookup;
			std::shared_ptr<OutputAllocation> output;
			std::shared_ptr<SnowBakeAttempt> snowBake;
			winrt::com_ptr<ID3D12Resource> readback, camera, counters, counterInit;
			GpuTimestampPair timing;
			winrt::com_ptr<ID3D12DescriptorHeap> descriptors;
			winrt::com_ptr<ID3D12RootSignature> root;
			winrt::com_ptr<ID3D12PipelineState> pipeline;
			winrt::com_ptr<ID3D12CommandAllocator> allocator;
			winrt::com_ptr<ID3D12GraphicsCommandList> commands;
			winrt::com_ptr<ID3D12Fence> fence;
			uint64_t value = UINT64_MAX;
			uint32_t frame = 0, width = 0, height = 0, scope = 0;
			uint64_t geometryRevision = 0;
			bool fullResolution = false, collectStats = false, specializedTileMode = false;
			uint32_t sampleQuality = 0;
			bool discard = false;
		};
		std::array<std::shared_ptr<Submission>, 3> submissions;
		std::array<std::shared_ptr<OutputAllocation>, 4> outputPool;
		VideoMemoryBudget videoBudget;
		GraphicsBackend owner;
		winrt::com_ptr<ID3D12RootSignature> root;
		winrt::com_ptr<ID3D12PipelineState> pipeline, snowBakePipeline;
		winrt::com_ptr<ID3D12Fence> fence;
		uint64_t nextValue = 0;
		uint32_t lastFrame = UINT32_MAX;
		std::weak_ptr<const TopLevel> transformScene;
		winrt::com_ptr<ID3D12Resource> transformTable;
		uint32_t transformCount = 0;
		using Source = std::shared_ptr<const DX12::PreparedMaterialSource>;
		struct RasterPreparation
		{
			uint32_t scope = 0, queuedFrame = 0, budgetRejected = 0;
			uint64_t retirementRevision=0;
			uint64_t revision = 0;
			std::vector<Source> sources, requestedSources;
			std::shared_ptr<const Eval> seed, previous;
			std::shared_ptr<const NativePBR::MaterialCatalogSnapshot> catalog;
			std::shared_ptr<const Eval> result;
			std::vector<Eval::Upload> uploads;
			winrt::com_ptr<ID3D12CommandAllocator> uploadAllocator;
			winrt::com_ptr<ID3D12GraphicsCommandList> uploadCommands;
			std::string failure;
			std::shared_ptr<Acquisition::Coordinator> authority;
			Acquisition::Ticket ticket;
			Acquisition::Status completion;
			uint64_t subscription = 0;
			std::shared_ptr<void> snapshotMemory;
			~RasterPreparation() { if (authority && ticket) (void)authority->Cancel(ticket); }
		};
		static constexpr uint64_t kRasterConsumer = 1ull << 0;
		static constexpr uint32_t kRasterMaterialProperty = 0x52415354u;
		static constexpr uint32_t kCpuPrepared = 1u, kGpuResident = 2u, kCompleteTextures = 4u;
		std::shared_ptr<Acquisition::Coordinator> rasterAuthority;
		uint64_t rasterEventGeneration = 0;
		Acquisition::Ticket rasterResidencyTicket;
		Acquisition::Status rasterRetryPermission;
		std::shared_ptr<RasterPreparation> rasterJob, failedRasterPreparation;
		std::shared_ptr<const Eval> rasterCache;
		std::shared_ptr<const Eval> unavailableRaster;
		std::weak_ptr<const Eval> unavailableSeed;
		std::shared_ptr<const NativePBR::MaterialCatalogSnapshot> rasterCatalog;
		std::vector<Source> rasterSources;
		uint64_t nextRasterRevision = 0;
		DX12::MaterialSnapshotBudget rasterSnapshotBudget;
		std::weak_ptr<DX12::TaskScheduler> blockedRasterGate;
		uint64_t blockedRasterGeneration = 0;
		uint32_t rasterCacheScope = 0, lastRasterFailure = UINT32_MAX;
		uint64_t publishedRetirementRevision=0;
		// Layer indices are 32-bit. Memory and scheduler admission, not an
		// arbitrary geometry-binding count, constrain the prepared batch.
		static constexpr uint64_t kMaxRasterSnapshotBytes = 32ull * VideoMemoryBudget::kMiB;

		// Source identities are immutable snapshots, not frame-local ordinals.
		// A value-equal replacement may reuse a cached row even after the
		// engine-side snapshot cache has evicted its original pointer.
		static std::vector<uint32_t> MapRasterSources(std::span<const Source> current, std::span<const Source> prepared)
		{
			std::vector<uint32_t> result(current.size(),UINT32_MAX);
			std::unordered_map<const DX12::PreparedMaterialSource*,uint32_t> exact;
			std::unordered_multimap<std::string_view,uint32_t> byTexture;
			exact.reserve(prepared.size()); byTexture.reserve(prepared.size());
			for (uint32_t i=0; i<prepared.size(); ++i) if (prepared[i]) {
				exact.emplace(prepared[i].get(),i);
				byTexture.emplace(prepared[i]->texturePaths[0],i);
			}
			for (uint32_t i=0; i<current.size(); ++i) {
				if (!current[i]) continue;
				if (const auto it=exact.find(current[i].get()); it!=exact.end()) { result[i]=it->second; continue; }
				const auto range=byTexture.equal_range(current[i]->texturePaths[0]);
				for (auto it=range.first; it!=range.second; ++it)
					if (*current[i]==*prepared[it->second]) { result[i]=it->second; break; }
			}
			return result;
		}

		static bool CompatibleTextureNamespace(const Eval* prepared, const Eval* scene)
		{
			return !scene || (prepared && prepared->poolTextures.size()>=scene->poolTextures.size() &&
				std::equal(scene->poolTextures.begin(),scene->poolTextures.end(),prepared->poolTextures.begin()));
		}

		// Keep a small, non-addressable GPU backing for pending/failed Lighting
		// preparation. It permits independent typed-SRV materials to execute
		// and all other raster receivers to report their real missing status.
		std::shared_ptr<const Eval> UnavailableRasterBindings(ID3D12Device* device, const std::shared_ptr<const Eval>& seed)
		{
			if (unavailableRaster && unavailableSeed.lock()==seed &&
				(seed || unavailableRaster->poolTextures.empty())) return unavailableRaster;
			auto result=std::make_shared<Eval>();
			result->revision=++nextRasterRevision;
			if (seed) {
				result->poolTextures=seed->poolTextures;
				result->descriptors=seed->descriptors;
			}
			result->records=Eval::Table(device,std::vector<NativePBR::GpuMaterialRecord>(1));
			result->bindings=Eval::Table(device,std::vector<NativePBR::GpuDrawBinding>{
				NativePBR::PackGpuDrawBinding(0,0,UINT32_MAX,0)});
			std::array<uint32_t,12> landscape{};
			for (uint32_t i=0; i<8u; ++i) landscape[i]=UINT32_MAX;
			result->rasterLandscapeRows=Eval::Table(device,std::vector<std::array<uint32_t,12>>{landscape});
			unavailableSeed=seed;
			unavailableRaster=result;
			return result;
		}

		void QueueRasterPreparation(const GraphicsBackend& backend, const std::shared_ptr<DX12::TaskScheduler>& gate,
			uint32_t scope, uint32_t frame, std::span<const Source> sources,
			std::shared_ptr<const Eval> seed, std::shared_ptr<const NativePBR::MaterialCatalogSnapshot> catalog, const AccelerationWorker* geometryOwner)
		{
			ZoneScopedN("NativePBR::AdmitRasterPreparation");
			if (!gate || !rasterAuthority || rasterJob) return;
			const uint64_t retirement=geometryOwner?geometryOwner->MaterialRetirementRevision():0u;
			const bool textureProgress = rasterCache && rasterCache->textureRequestsPending &&
				rasterCache->texturePublicationGeneration != Eval::TexturePublicationGeneration();
			if (!textureProgress && failedRasterPreparation && failedRasterPreparation->scope == scope &&
				failedRasterPreparation->catalog == catalog && failedRasterPreparation->seed == seed &&
				failedRasterPreparation->retirementRevision==retirement && !rasterRetryPermission.admitted) {
				const auto mapped = MapRasterSources(sources, failedRasterPreparation->requestedSources);
				if (std::ranges::none_of(mapped, [](uint32_t row) { return row == UINT32_MAX; })) return;
			}
			// A saturated scheduler is not a missing material revision. Wait for
			// its coalesced capacity permission before rebuilding the input batch.
			const auto capacityGeneration = [&] { return gate->CapacityGeneration() + rasterSnapshotBudget.Generation(); };
			if (blockedRasterGate.lock()==gate && blockedRasterGeneration==capacityGeneration()) return;
			uint64_t snapshotBytes = 0;
			std::unordered_set<const DX12::PreparedMaterialSource*> accountedSources;
			const auto account = [&](std::span<const Source> values) {
				for (const auto& source : values) if (source && accountedSources.insert(source.get()).second) {
					const uint64_t recipes = source->rasterLandscapeLayers == 6u ? 8u : 1u;
					snapshotBytes += source->ByteSize() + sizeof(Eval::RasterRecipeSource) +
						recipes * (sizeof(NativePBR::Recipe) + sizeof(NativePBR::GpuMaterialRecord)) + source->ByteSize() * 2u;
				}
			};
			account(sources);
			const auto ownedSources=geometryOwner ? geometryOwner->GeometryMaterialSources() : std::vector<Source>{};
			const auto ownedRows=MapRasterSources(ownedSources,rasterSources);
			account(ownedSources);
			if (rasterCacheScope == scope) account(rasterSources);
			// Reserve queue capacity before materializing the job. The byte lease
			// is retained by the resulting native material publication.
			const auto beforeReservation=capacityGeneration();
			uint64_t reservation=gate->TryReserve(DX12::TaskLane::ScenePrepare);
			if (!reservation) {
				blockedRasterGate=gate;
				blockedRasterGeneration=beforeReservation;
				return;
			}
			const SKSE::stl::scope_exit cancelReservation([&]() noexcept {
				if (reservation) (void)gate->CompleteReservation(reservation);
			});
			const auto beforeLease=rasterSnapshotBudget.Generation();
			auto snapshotMemory=rasterSnapshotBudget.TryAcquire(snapshotBytes);
			TracyPlot("NativePBR::AdmittedSnapshotBytes", int64_t(rasterSnapshotBudget.Bytes()));
			if (!snapshotMemory) {
				(void)gate->CompleteReservation(reservation);
				reservation=0;
				if (snapshotBytes > DX12::MaterialSnapshotBudget::kLimit) lastRasterFailure=frame;
				else {
					blockedRasterGate=gate;
					blockedRasterGeneration=gate->CapacityGeneration()+beforeLease;
				}
				return;
			}
			blockedRasterGate.reset();
			auto job=std::make_shared<RasterPreparation>();
			job->snapshotMemory = std::move(snapshotMemory);
			job->requestedSources.assign(sources.begin(), sources.end());
			job->scope=scope; job->queuedFrame=frame; job->revision=++nextRasterRevision; job->catalog=std::move(catalog);
			job->retirementRevision=retirement;
			job->seed=std::move(seed); job->previous=rasterCache;
			uint64_t bytes=0;
			std::unordered_set<const DX12::PreparedMaterialSource*> unique;
			const auto append=[&](const Source& source) {
				if (!source || unique.contains(source.get())) return;
				if (job->sources.size()>=size_t(UINT32_MAX)/8u) { ++job->budgetRejected; return; }
				const auto size=source->ByteSize();
				if (size>kMaxRasterSnapshotBytes-bytes) { ++job->budgetRejected; return; }
				bytes+=size; unique.insert(source.get()); job->sources.push_back(source);
			};
			// Protect current, value-equal resident rows before admitting new
			// preparation work. Reuse the immutable canonical snapshot so that
			// pointer churn cannot spend the row/byte budget twice.
			const bool reuse = rasterCache && rasterCacheScope==scope && rasterCatalog==job->catalog;
			if (reuse) {
				const auto mapped=MapRasterSources(sources,rasterSources);
				std::vector<uint8_t> visible(rasterSources.size(),0u);
				for (const auto row:mapped)
					if (row!=UINT32_MAX) visible[row]=1u;
				for (const auto row:ownedRows)
					if (row!=UINT32_MAX) visible[row]=1u;
				// Preserve existing ordering independently of current draw order.
				for (size_t row=0; row<rasterSources.size(); ++row)
					if (visible[row]) append(rasterSources[row]);
				for (size_t row=0; row<sources.size(); ++row)
					if (mapped[row]==UINT32_MAX) append(sources[row]);
				// Superseded, unowned rows need not occupy the next publication.
				// Their GPU allocation remains fence-owned by the prior generation.
			} else {
				for (const auto& source:sources) append(source);
			}
			// Admit off-screen geometry with a new source revision after current
			// resident and visible dependencies, using the same scheduler budget.
			for(size_t i=0;i<ownedSources.size();++i)
				if(!reuse || ownedRows[i]==UINT32_MAX) append(ownedSources[i]);
			static std::atomic<uint64_t> nextBatchIdentity{1};
			job->authority = rasterAuthority;
			Acquisition::Status request;
			const auto& retrySources = failedRasterPreparation ? failedRasterPreparation->sources : rasterSources;
			const auto retryMapping = MapRasterSources(job->sources, retrySources);
			const bool sameDependencies = job->sources.size() == retrySources.size() &&
				std::ranges::none_of(retryMapping, [](uint32_t row) { return row == UINT32_MAX; });
			if (rasterRetryPermission.admitted && rasterRetryPermission.ticket.key.scope == scope &&
				rasterRetryPermission.ticket.key.generation == rasterAuthority->Generation() && sameDependencies) {
				request = rasterRetryPermission;
				rasterRetryPermission = {};
			} else {
				if (rasterResidencyTicket) (void)job->authority->Cancel(rasterResidencyTicket);
				if (rasterRetryPermission.ticket) (void)job->authority->Cancel(rasterRetryPermission.ticket);
				rasterResidencyTicket = {}; rasterRetryPermission = {};
				request = job->authority->Submit({
					{scope, nextBatchIdentity.fetch_add(1, std::memory_order_relaxed), 1u, Acquisition::Dependency::Material, kRasterMaterialProperty, job->authority->Generation()},
					kRasterConsumer, 0u, kCpuPrepared | kGpuResident | kCompleteTextures});
			}
			if (!request.admitted) return;
			job->ticket = request.ticket; job->subscription = request.subscription;
			failedRasterPreparation.reset();
			// Even a frame with no acquired material metadata needs an explicit
			// invalid-material publication, not a failed raster submission.
			std::weak_ptr<RasterPreparation> weak=job;
			if (!gate->CompleteReservation(reservation,[weak,device=backend.d3d12Device, gate] {
				const auto retained=weak.lock();
				if (!retained || !retained->authority->Begin(retained->ticket)) {
					gate->RecordCancellation(DX12::TaskLane::ScenePrepare);
					return;
				}
				ZoneScopedN("NativePBR::PrepareRasterDependencies");
				try {
					const Eval::TextureCache empty;
					const auto& previous=retained->previous ? retained->previous->textures :
						(retained->seed ? retained->seed->textures : empty);
					auto result=Eval::PrepareRasterBindings(device.get(),retained->sources,retained->revision,
						retained->catalog,retained->seed.get(),previous,retained->uploads,retained->previous.get());
					if (result && !retained->uploads.empty()) {
						ZoneScopedN("NativePBR::RecordPreparedUploads");
						Eval::Check(device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(retained->uploadAllocator.put())));
						retained->uploadAllocator->SetName(L"NativePBR::PreparedUploadAllocator");
						Eval::Check(device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, retained->uploadAllocator.get(), nullptr,
							IID_PPV_ARGS(retained->uploadCommands.put())));
						retained->uploadCommands->SetName(L"NativePBR::PreparedUploadCommands");
						Eval::RecordUploads(retained->uploadCommands.get(), retained->uploads);
						Eval::Check(retained->uploadCommands->Close());
					}
					if (result) result->preparationMemory = retained->snapshotMemory;
					retained->result = std::move(result);
					if (!retained->result) retained->failure="Raster residency budget or recipe preparation unavailable";
				} catch (const std::exception& e) { retained->failure=e.what(); }
				catch (...) { retained->failure="Raster material preparation failed"; }
				if (retained->result) {
					(void)retained->authority->Publish(retained->ticket, kCpuPrepared, 0u, retained->result);
					gate->RecordPublication(DX12::TaskLane::ScenePrepare);
				} else
					(void)retained->authority->Publish(retained->ticket, 0u, 0u, {});
			})) return;
			reservation=0;
			rasterJob=std::move(job);
		}

		void CancelRasterPreparation()
		{
			if (rasterJob && rasterJob->authority) (void)rasterJob->authority->Cancel(rasterJob->ticket);
			rasterJob.reset();
		}

		// New placement acquisition is bounded to one asynchronous stage per
		// submission. Completed fields never compete for the transfer quota.
		uint32_t snowBakeCursor=0;
		static constexpr uint32_t kSnowBakeWordsPerSubmission=4096;
		void PrepareSnowBake(Submission& slot,const AccelerationWorker* geometryOwner,uint32_t frame)
		{
			if(!geometryOwner || !slot.scene || !slot.scene->inputs || !slot.scene->materialEvaluation ||
				!slot.projection || !snowBakePipeline || !slot.scope) return;
			const auto store=geometryOwner->SnowCoverage();
			const auto& scene=*slot.scene->inputs;
			const auto& evaluation=*slot.scene->materialEvaluation;
			for(uint32_t step=0;step<slot.projection->snowRows.size();++step) {
				const uint32_t row=uint32_t((uint64_t(snowBakeCursor)+step)%slot.projection->snowRows.size());
				const auto& source=slot.projection->snowRows[row];
				if(!source || !source->bakeInFlight.expired() ||
					(source->lastBakeAttempt!=UINT32_MAX && frame-source->lastBakeAttempt<120u) ||
					row>=slot.projection->instances.size() || row>=slot.projection->residentRoleMasks.size() ||
					(slot.projection->residentRoleMasks[row]&8u)==0u) continue;
				const auto instance=slot.projection->instances[row];
				if(instance>=scene.geometry.size() || instance>=evaluation.rasterMaterialIndices.size() ||
					instance>=evaluation.bindingNeedsTextureRetry.size() || evaluation.bindingNeedsTextureRetry[instance] ||
					evaluation.rasterMaterialIndices[instance]==UINT32_MAX ||
					slot.scene->shadingGeometry->HasBakedSnow(instance)) continue;
				const auto& shape=scene.geometry[instance];
				if(!shape || !shape->identity || shape->runtimeObjectKey || !shape->material ||
					shape->indices.empty() || shape->indices.size()%3u || shape->indices.size()>UINT32_MAX ||
					store->Find(slot.scope,*shape)) continue;
				source->lastBakeAttempt=frame;
				try {
					auto job=std::make_shared<SnowBakeAttempt>();
					job->projection=source; job->shape=shape; job->store=store;
					job->scope=slot.scope; job->instance=instance; job->row=row;
					job->triangles=uint32_t(shape->indices.size()/3u);
					job->plan=source->bakePlan;
					if(job->plan && (job->plan->scope!=slot.scope || job->plan->identity!=shape->identity ||
						job->plan->signature!=SnowSignature(*shape))) job->plan.reset();
					job->measure=!job->plan;
					if(job->measure) job->bytes=job->workBytes=uint64_t(job->triangles)*4u;
					else {
						if(job->plan->nextWord==job->plan->bytes/4u) {
							auto baked=std::make_shared<BakedSnowCoverage>();
							baked->identity=job->plan->identity; baked->signature=job->plan->signature;
							baked->words=job->plan->packed;
							store->Publish(slot.scope,std::move(baked));
							source->bakePlan.reset();
							continue;
						}
						job->startWord=job->plan->nextWord;
						job->chunkWords=uint32_t(std::min<uint64_t>(kSnowBakeWordsPerSubmission,job->plan->bytes/4u-job->startWord));
						job->bytes=4u+uint64_t(job->chunkWords)*4u;
						job->workBytes=uint64_t(job->plan->header.size())*4u+job->bytes;
					}
					const auto desc=CD3DX12_RESOURCE_DESC::Buffer(job->workBytes,D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS);
					auto* device=owner.d3d12Device.get();
					const auto allocated=device->GetResourceAllocationInfo(0,1,&desc).SizeInBytes;
					if(allocated==UINT64_MAX || allocated>videoBudget.Query(device,0).effectiveBytes) continue;
					job->work=Eval::Buffer(device,job->workBytes,D3D12_HEAP_TYPE_DEFAULT,
						job->measure?D3D12_RESOURCE_STATE_UNORDERED_ACCESS:D3D12_RESOURCE_STATE_COPY_DEST,D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS);
					job->readback=Eval::Buffer(device,job->bytes,D3D12_HEAP_TYPE_READBACK,D3D12_RESOURCE_STATE_COPY_DEST);
					if(!job->measure) {
						auto header=job->plan->header;
						header.push_back(job->chunkWords);
						job->header=Eval::Table(device,header);
					}
					job->pipeline=snowBakePipeline;
					source->bakeInFlight=job;
					slot.snowBake=std::move(job);
					snowBakeCursor=row+1u;
					return;
				} catch(const std::exception& e) {
					logger::warn("[NativeSnow] New coverage acquisition deferred: {}",e.what());
				}
			}
		}
		static void RecordSnowBake(ID3D12GraphicsCommandList* command,const SnowBakeAttempt& job)
		{
			if(!job.measure) {
				command->CopyBufferRegion(job.work.get(),0,job.header.get(),0,(uint64_t(job.plan->header.size())+1u)*4u);
				const auto barrier=CD3DX12_RESOURCE_BARRIER::Transition(job.work.get(),D3D12_RESOURCE_STATE_COPY_DEST,D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
				command->ResourceBarrier(1,&barrier);
			}
			const uint32_t constants[]{job.instance,job.row|(job.measure?0x80000000u:0u),job.measure?job.triangles:job.startWord};
			command->SetPipelineState(job.pipeline.get());
			command->SetComputeRootUnorderedAccessView(4,job.work->GetGPUVirtualAddress());
			command->SetComputeRoot32BitConstants(24,3,constants,0);
			const uint32_t groups=uint32_t((uint64_t(job.measure?job.triangles:job.chunkWords)+63u)/64u);
			command->Dispatch(std::min(65535u,groups),uint32_t((uint64_t(groups)+65534u)/65535u),1u);
			const auto barrier=CD3DX12_RESOURCE_BARRIER::Transition(job.work.get(),D3D12_RESOURCE_STATE_UNORDERED_ACCESS,D3D12_RESOURCE_STATE_COPY_SOURCE);
			command->ResourceBarrier(1,&barrier);
			if(job.measure) command->CopyBufferRegion(job.readback.get(),0,job.work.get(),0,job.bytes);
			else {
				command->CopyBufferRegion(job.readback.get(),0,job.work.get(),0,4u);
				command->CopyBufferRegion(job.readback.get(),4u,job.work.get(),(uint64_t(job.plan->header.size())+1u)*4u,job.bytes-4u);
			}
		}
		static void FinishSnowBake(const SnowBakeAttempt& job)
		{
			const D3D12_RANGE read{0,SIZE_T(job.bytes)},noWrite{};
			void* mapped=nullptr;
			if(FAILED(job.readback->Map(0,&read,&mapped))) return;
			const auto* words=static_cast<const uint32_t*>(mapped);
			try {
				if(job.measure) {
					auto plan=std::make_shared<SnowBakePlan>();
					plan->scope=job.scope; plan->identity=job.shape->identity; plan->signature=SnowSignature(*job.shape);
					const uint64_t headerWords=2u+uint64_t(job.triangles)*2u;
					if(headerWords>=UINT32_MAX/4u) throw std::runtime_error("Coverage header exceeds address range");
					plan->header.resize(size_t(headerWords)); plan->header[1]=job.triangles;
					uint64_t bytes=headerWords*4u;
					for(uint32_t primitive=0;primitive<job.triangles;++primitive) {
						const auto n=words[primitive];
						if(!n || n>65534u) throw std::runtime_error("Coverage texel density is not representable");
						const uint64_t count=(uint64_t(n)+1u)*(uint64_t(n)+2u)/2u;
						const uint64_t size=((count+3u)/4u)*4u;
						if(size>UINT32_MAX-bytes) throw std::runtime_error("Coverage field exceeds address range");
						plan->header[2u+size_t(primitive)*2u]=uint32_t(bytes);
						plan->header[3u+size_t(primitive)*2u]=n;
						bytes+=size;
					}
					plan->bytes=bytes;
					plan->packed=plan->header;
					plan->nextWord=uint32_t(headerWords);
					job.projection->bakePlan=std::move(plan);
					job.projection->lastBakeAttempt=UINT32_MAX;
				} else if(words[0]==0u && job.plan->nextWord==job.startWord) {
					auto& plan=*job.plan;
					plan.partial.reserve(plan.partial.size()+job.chunkWords);
					plan.packed.reserve(plan.packed.size()+plan.partial.size()+job.chunkWords);
					for(uint32_t word=0;word<job.chunkWords;++word) {
						const size_t header=2u+size_t(plan.nextPrimitive)*2u;
						const uint32_t n=plan.header[header+1u];
						const uint64_t count=(uint64_t(n)+1u)*(uint64_t(n)+2u)/2u;
						const uint64_t packedWords=(count+3u)/4u;
						plan.partial.push_back(words[1u+word]);
						++plan.nextWord;
						if(plan.partial.size()!=packedWords) continue;
						const uint32_t first=plan.partial[0]&255u, repeated=first*0x01010101u;
						bool uniform=true;
						for(uint64_t i=0;i<packedWords && uniform;++i) {
							const uint32_t used=uint32_t(std::min<uint64_t>(4u,count-i*4u));
							const uint32_t mask=used==4u?UINT32_MAX:(1u<<(used*8u))-1u;
							uniform=(plan.partial[i]&mask)==(repeated&mask);
						}
						if(uniform) { plan.packed[header]=first; plan.packed[header+1u]=0u; }
						else {
							plan.packed[header]=uint32_t(plan.packed.size()*4u);
							plan.packed.insert(plan.packed.end(),plan.partial.begin(),plan.partial.end());
						}
						plan.partial.clear(); ++plan.nextPrimitive;
					}
					if(plan.nextWord==plan.bytes/4u && plan.nextPrimitive==job.triangles) {
						auto baked=std::make_shared<BakedSnowCoverage>();
						baked->identity=plan.identity; baked->signature=plan.signature;
						baked->words=plan.packed;
						job.store->Publish(job.scope,std::move(baked));
						job.projection->bakePlan.reset();
						logger::info("[NativeSnow] Baked geometry placement {} ({} triangles)",job.shape->identity,job.triangles);
					}
					job.projection->lastBakeAttempt=UINT32_MAX;
				} else logger::warn("[NativeSnow] Incomplete coverage acquisition for geometry {}",job.shape->identity);
			} catch(const std::exception& e) {
				logger::warn("[NativeSnow] Coverage acquisition deferred: {}",e.what());
			}
			job.readback->Unmap(0,&noWrite);
		}
		void Initialize(const GraphicsBackend& backend)
		{
			if (pipeline) {
				if (owner.d3d12Device.get() != backend.d3d12Device.get() ||
					owner.commandQueue.get() != backend.commandQueue.get())
					throw std::runtime_error("Screen probe device changed; restart required");
				return;
			}
			auto* device = backend.d3d12Device.get();
			const auto shader = Util::FileHelpers::ReadBoundedBinary(Util::PathHelpers::GetShadersPath() / "NativeComposite" / "NativePBRScreenProbeV2.dxil", 16 * VideoMemoryBudget::kMiB);
			CD3DX12_DESCRIPTOR_RANGE range;
			range.Init(D3D12_DESCRIPTOR_RANGE_TYPE_SRV, NativePBR::kGpuTextureDescriptorCapacity + 1, 3);
			CD3DX12_DESCRIPTOR_RANGE projectionRange;
			projectionRange.Init(D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 1 + kProjectedTextureCapacity, 518);
			CD3DX12_DESCRIPTOR_RANGE rawRange;
			rawRange.Init(D3D12_DESCRIPTOR_RANGE_TYPE_SRV, NativePBR::InputOnly::kPlaneCount + 1, 1031);
			CD3DX12_ROOT_PARAMETER parameters[26];
			parameters[0].InitAsShaderResourceView(0);
			parameters[1].InitAsShaderResourceView(1);
			parameters[2].InitAsShaderResourceView(2);
			parameters[3].InitAsDescriptorTable(1, &range);
			parameters[4].InitAsUnorderedAccessView(2);
			parameters[5].InitAsConstants(1, 0);
			// A descriptor-table SRV can represent a null acceleration structure;
			// a root buffer address must not be repurposed as a fake TLAS.
			CD3DX12_DESCRIPTOR_RANGE sceneRange;
			sceneRange.Init(D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 1, 516);
			parameters[6].InitAsDescriptorTable(1, &sceneRange);
			parameters[7].InitAsConstantBufferView(1);
			parameters[8].InitAsUnorderedAccessView(1);
			parameters[9].InitAsUnorderedAccessView(3);
			parameters[10].InitAsUnorderedAccessView(4);
			parameters[11].InitAsShaderResourceView(517);
			parameters[12].InitAsDescriptorTable(1, &projectionRange);
			parameters[13].InitAsDescriptorTable(1, &rawRange);
			parameters[14].InitAsShaderResourceView(1036); // One record per original draw.
			parameters[15].InitAsShaderResourceView(1037);
			parameters[16].InitAsShaderResourceView(1038);
			parameters[17].InitAsShaderResourceView(1039);
			parameters[18].InitAsShaderResourceView(1040);
			parameters[19].InitAsShaderResourceView(1041);
			parameters[20].InitAsShaderResourceView(1042);
			parameters[21].InitAsUnorderedAccessView(5);
			parameters[22].InitAsUnorderedAccessView(6);
			parameters[23].InitAsUnorderedAccessView(7);
			parameters[24].InitAsConstants(3,2);
			parameters[25].InitAsUnorderedAccessView(8);
			std::array<CD3DX12_STATIC_SAMPLER_DESC, 4> samplers;
			for (uint32_t mode = 0; mode < 4; ++mode)
				samplers[mode] = CD3DX12_STATIC_SAMPLER_DESC(mode, D3D12_FILTER_MIN_MAG_MIP_LINEAR,
					(mode & 2) ? D3D12_TEXTURE_ADDRESS_MODE_WRAP : D3D12_TEXTURE_ADDRESS_MODE_CLAMP,
					(mode & 1) ? D3D12_TEXTURE_ADDRESS_MODE_WRAP : D3D12_TEXTURE_ADDRESS_MODE_CLAMP,
					D3D12_TEXTURE_ADDRESS_MODE_CLAMP);
			const CD3DX12_ROOT_SIGNATURE_DESC desc(UINT(std::size(parameters)), parameters, UINT(samplers.size()), samplers.data());
			winrt::com_ptr<ID3DBlob> blob, errors;
			winrt::com_ptr<ID3D12RootSignature> newRoot;
			winrt::com_ptr<ID3D12PipelineState> newPipeline;
			winrt::com_ptr<ID3D12Fence> newFence;
			Eval::Check(D3D12SerializeRootSignature(&desc,D3D_ROOT_SIGNATURE_VERSION_1,blob.put(),errors.put()));
			Eval::Check(device->CreateRootSignature(0,blob->GetBufferPointer(),blob->GetBufferSize(),IID_PPV_ARGS(newRoot.put())));
			D3D12_COMPUTE_PIPELINE_STATE_DESC pso{};
			pso.pRootSignature=newRoot.get(); pso.CS={shader.data(),shader.size()};
			Eval::Check(device->CreateComputePipelineState(&pso,IID_PPV_ARGS(newPipeline.put())));
			const auto snowShader=Util::FileHelpers::ReadBoundedBinary(Util::PathHelpers::GetShadersPath()/ "NativeComposite" / "NativeSnowCoverageBake.dxil",16*VideoMemoryBudget::kMiB);
			winrt::com_ptr<ID3D12PipelineState> newSnowPipeline;
			pso.CS={snowShader.data(),snowShader.size()};
			Eval::Check(device->CreateComputePipelineState(&pso,IID_PPV_ARGS(newSnowPipeline.put())));
			Eval::Check(device->CreateFence(0,D3D12_FENCE_FLAG_NONE,IID_PPV_ARGS(newFence.put())));
			owner=backend; root=std::move(newRoot); pipeline=std::move(newPipeline); snowBakePipeline=std::move(newSnowPipeline); fence=std::move(newFence);
		}
	public:
		struct Stats
		{
			uint32_t frame=0, sampled=0, evaluated=0, noHit=0, depthMismatch=0, missingMaterial=0, invalid=0, baseOnly=0;
			uint32_t width=0, height=0, unsupportedMaterial=0, missingTextures=0, rawInputPixels=0;
			uint32_t primaryRayQueries=0, rasterDerivedPixels=0, unresolvedUntracedPixels=0;
			uint64_t outputBytes=0, specializedAllocationBytes=0, retainedOutputBytes=0;
			uint32_t specializedRequested=0, specializedAllocated=0, specializedOverflow=0;
			bool specializedTileMode=false, fullResolution=false;
			uint32_t sampleQuality=0;
			std::array<uint32_t,15> specializedPropertyOverflow{};
			std::array<uint32_t,kDiagnosticCounterCount> rasterRejections{};
			std::array<uint32_t,kProceduralCounterCount> proceduralReceivers{};
			double gpuMilliseconds=-1.0;
			uint32_t reusedAllocations=0, submittedFrames=0;
		};
		struct MaterialFrame
		{
			// Keep the entire MaterialFrame alive until consumer fence retirement.
			std::shared_ptr<const OutputAllocation> allocation;
			std::shared_ptr<const RasterFrame> raster;
			std::shared_ptr<const TopLevel> scene;
			winrt::com_ptr<ID3D12DescriptorHeap> descriptors;
			winrt::com_ptr<ID3D12Resource> samples, rayIdentity, materialLobes, specializedDirectory, specializedPool, authoredEnvironment;
			bool HasAuthoredEnvironment() const
			{
				return allocation && authoredEnvironment && allocation->authoredEnvironment.get()==authoredEnvironment.get() &&
					allocation->authoredBytes>=uint64_t(rowPitch/kSampleStride)*height*MaterialFrameContract::kOpticalStride && rowPitch>0u;
			}
			uint32_t rayIdentityRowPitch = 0, materialLobeRowPitch = 0;
			uint32_t specializedVersion=NativePBR::SpecializedMaterial::Version, specializedCapacity=0;
			uint64_t specializedAllocationBytes=0;
			bool specializedEnabled=false;
			bool HasSpecialized() const
			{
				return specializedEnabled && allocation && allocation->specializedEnabled && specializedDirectory && specializedPool &&
					specializedCapacity==allocation->specializedCapacity &&
					specializedDirectory->GetDesc().Dimension==D3D12_RESOURCE_DIMENSION_BUFFER &&
					specializedPool->GetDesc().Dimension==D3D12_RESOURCE_DIMENSION_BUFFER &&
					specializedDirectory->GetDesc().Width>=allocation->directoryBytes &&
					specializedPool->GetDesc().Width>=allocation->payloadBytes &&
					allocation->specializedDirectory.get()==specializedDirectory.get() &&
					allocation->specializedPool.get()==specializedPool.get() &&
					NativePBR::SpecializedMaterial::ValidPublicationLayout(specializedVersion,width,height,rowPitch/kSampleStride,
						specializedCapacity,allocation->directoryBytes,allocation->payloadBytes);
			}
			bool parallaxEnabled = false, parallaxShadows = false, terrainHeightShadows = false;
			uint32_t materialPolicy = 0;
			NativePBR::FresnelPolicy fresnel;
			uint32_t rawInputDraws = 0;
			std::weak_ptr<const NativePBR::RawInputFrame> rawRasterEvidence;
			uint32_t diagnosticGates = 0;
			std::shared_ptr<const Eval> rasterMaterialEvaluation;
			uint64_t rasterMaterialRevision = 0;
			winrt::com_ptr<ID3D12Resource> rasterMaterialLookup;
			uint32_t rasterMaterialSourceCount = 0, rasterUnpreparedSources = 0;
			std::shared_ptr<const ProjectedInputFrame> projection;
			winrt::com_ptr<ID3D12Resource> projectionLookup;
			uint32_t abiVersion=MaterialFrameContract::kMaterialAbiVersion, sampleStride=kSampleStride, rowPitch=0;
			uint32_t quality = kNativeQualityMedium;
			static constexpr D3D12_RESOURCE_STATES publishedState = D3D12_RESOURCE_STATE_COMMON;
			MaterialFrameContract::SurfaceCorrespondence correspondence = MaterialFrameContract::SurfaceCorrespondence::DepthOnly;
			winrt::com_ptr<ID3D12CommandQueue> producerQueue;
			winrt::com_ptr<ID3D12Fence> producerFence;
			uint64_t producerValue=0, geometryRevision=0, materialRevision=0;
			uint32_t frame=0, width=0, height=0, scope=0;
			bool HasSecondaryGeometry() const
			{
				return scene && scope && scene->scope == scope && scene->geometryRevision == geometryRevision &&
					scene->acceleration && scene->producerFence &&
					MaterialFrameContract::ValidProducerSignal(scene->producerValue, scene->producerFence->GetCompletedValue()) &&
					scene->shadingGeometry && scene->shadingGeometry->buffer && scene->shadingGeometry->revision == geometryRevision &&
					scene->materialEvaluation && scene->materialEvaluation->revision == materialRevision &&
					scene->materialEvaluation->instanceCount == scene->shadingGeometry->instanceCount &&
					scene->materialEvaluation->records && scene->materialEvaluation->bindings;
			}
			/** @brief Validates the immutable full-resolution producer contract. */
			bool IsCoherent(uint32_t requestedFrame, uint32_t requestedWidth, uint32_t requestedHeight) const
			{
				if (frame != requestedFrame || width != requestedWidth || height != requestedHeight ||
					!MaterialFrameContract::ValidMaterialABI(abiVersion, sampleStride) ||
					!MaterialFrameContract::ValidLayout(width, height, rowPitch, sampleStride) ||
					!allocation || !samples || allocation->resource.get() != samples.get() ||
					!rayIdentity || allocation->rayIdentity.get() != rayIdentity.get() ||
					!MaterialFrameContract::ValidLayout(width, height, rayIdentityRowPitch, MaterialFrameContract::kRayIdentityStride) ||
					allocation->identityBytes < uint64_t(rayIdentityRowPitch) * height ||

					!allocation->shaderReadable || !descriptors ||
					!producerFence || !MaterialFrameContract::ValidProducerSignal(producerValue, producerFence->GetCompletedValue()) ||
					!raster || raster->frame != frame || !raster->cameraValid || !raster->depth || !raster->depth->resource ||
					!raster->readyFence || !MaterialFrameContract::ValidProducerSignal(raster->readyValue, raster->readyFence->GetCompletedValue()) ||
					raster->width < width || raster->height < height || !scope ||
					!rasterMaterialEvaluation)
					return false;
				if (terrainHeightShadows && !parallaxShadows) return false;
				if (parallaxShadows && (!materialLobes || allocation->materialLobes.get()!=materialLobes.get() ||
					materialLobes->GetDesc().Width < uint64_t(rowPitch)*height*(terrainHeightShadows?2u:1u))) return false;
				// Secondary geometry can be absent; its validity is not primary
				// material validity. Consumers must call HasSecondaryGeometry().
 				if (rasterMaterialEvaluation) {
					if (!rasterMaterialRevision || rasterMaterialEvaluation->revision != rasterMaterialRevision ||
						!rasterMaterialEvaluation->records || !rasterMaterialEvaluation->bindings ||
						!rasterMaterialEvaluation->rasterLandscapeRows ||
						!rasterMaterialLookup ||
						rasterMaterialLookup->GetDesc().Width < uint64_t(rasterMaterialSourceCount)*sizeof(uint32_t) ||
						rasterMaterialEvaluation->instanceCount < rasterMaterialEvaluation->rasterSourceCount)
						return false;
				} else if (rasterMaterialRevision) return false;
				const auto desc = samples->GetDesc();
				const auto identityDesc = rayIdentity->GetDesc();
				return identityDesc.Dimension == D3D12_RESOURCE_DIMENSION_BUFFER &&
					identityDesc.Width >= uint64_t(rayIdentityRowPitch) * height && desc.Dimension == D3D12_RESOURCE_DIMENSION_BUFFER &&
					desc.Width >= uint64_t(rowPitch) * height && allocation->bytes >= uint64_t(rowPitch) * height;
			}
		};
		std::shared_ptr<const MaterialFrame> GetMaterialFrame(uint32_t frame) const
		{
			return published && published->IsCoherent(frame, published->width, published->height) ? published : nullptr;
		}
	private:
		std::shared_ptr<const MaterialFrame> published;
	public:
		Stats stats{};
		uint32_t reusedAllocations=0, submittedFrames=0;
		uint32_t specializedSaturationSamples=0, specializedWidth=0, specializedHeight=0;
		bool specializedTileMode=false;
		std::string failure;

		~NativeScreenProbe()
		{
			Reset();
			for (auto& pending : submissions) {
				if (!pending || GpuFenceRetired(pending->fence.get(), pending->value))
					continue;
				std::vector<FenceDependency> dependencies{ FencePoint(pending->fence.get(), pending->value) };
				RetireAfterFences(std::move(pending), owner.d3d12Device, std::move(dependencies));
			}
		}
		void Reset()
		{
			stats={}; failure.clear(); lastFrame=UINT32_MAX; published.reset();
			transformScene.reset(); transformTable = nullptr; transformCount = 0;
			CancelRasterPreparation(); failedRasterPreparation.reset(); rasterCache.reset(); rasterCatalog.reset(); rasterSources.clear();
			unavailableRaster.reset(); unavailableSeed.reset();
			rasterCacheScope=0; lastRasterFailure=UINT32_MAX;
			publishedRetirementRevision=0;
			if (rasterAuthority && rasterResidencyTicket) (void)rasterAuthority->Cancel(rasterResidencyTicket);
			if (rasterAuthority && rasterRetryPermission.ticket) (void)rasterAuthority->Cancel(rasterRetryPermission.ticket);
			rasterResidencyTicket = {}; rasterRetryPermission = {};
			blockedRasterGate.reset(); blockedRasterGeneration=0;
			reusedAllocations=0; submittedFrames=0;
			specializedSaturationSamples=0; specializedTileMode=false; specializedWidth=0; specializedHeight=0;
			for (auto& pending : submissions) if (pending) pending->discard=true;
		}
		/** @brief Retire the oldest submitted material work when a mandatory capture needs its input slot. */
		bool WaitForInputRetirement(uint32_t frame)
		{
			uint64_t oldest = UINT64_MAX;
			for (const auto& submission : submissions)
				if (submission && submission->value && submission->value < oldest)
					oldest = submission->value;
			if (oldest == UINT64_MAX)
				return false;
			SharedFence completion;
			completion.fence12 = fence;
			if (!completion.CpuWait(oldest, SharedFence::kFenceTimeoutMs))
				return false;
			Poll(frame);
			return true;
		}

		void Poll(uint32_t frame)
		{
			if (published && published->frame != frame) published.reset();
			if (fence && fence->GetCompletedValue()==UINT64_MAX) {
				submissions = {}; published.reset(); outputPool = {}; failure="Screen probe device removed"; return;
			}
			for (auto& pending : submissions) PollSubmission(pending);
		}
	private:
		void PollSubmission(std::shared_ptr<Submission>& pending)
		{
			if (!pending) return;
			const auto done=pending->fence->GetCompletedValue();
			if (done==UINT64_MAX) { pending.reset(); published.reset(); return; }
			if (pending->value==UINT64_MAX) {
				if (pending->discard && owner.commandQueue) {
					const auto rescue=nextValue+1;
					if (SUCCEEDED(owner.commandQueue->Signal(pending->fence.get(),rescue))) {
						nextValue=rescue; pending->value=rescue;
					}
				}
				return;
			}
			if (done<pending->value) return;
			if(pending->snowBake) FinishSnowBake(*pending->snowBake);
			if (pending->collectStats && !pending->discard && (!stats.sampled || uint32_t(pending->frame-stats.frame)<0x80000000u)) {
				Stats result{};
				result.frame=pending->frame; result.width=pending->width; result.height=pending->height;
				result.sampled=result.width*result.height;
				result.outputBytes=pending->output->bytes;
				result.specializedAllocationBytes=pending->output->specializedAllocationBytes;
				result.specializedTileMode=pending->specializedTileMode;
				result.fullResolution=pending->fullResolution;
				result.sampleQuality=pending->sampleQuality;
				for(const auto& entry:outputPool) if(entry) result.retainedOutputBytes+=entry->allocationBytes;
				result.reusedAllocations=reusedAllocations; result.submittedFrames=submittedFrames;
				const D3D12_RANGE read{0,SIZE_T(kCounterBytes)};
				void* mapped=nullptr;
				if (SUCCEEDED(pending->readback->Map(0,&read,&mapped))) {
					const auto* counts=static_cast<const uint32_t*>(mapped);
					result.evaluated=counts[0]; result.noHit=counts[1]; result.depthMismatch=counts[2];
					result.missingMaterial=counts[3]; result.invalid=counts[4]; result.baseOnly=counts[5];
					result.unsupportedMaterial=counts[6]; result.missingTextures=counts[7];
					result.rawInputPixels=counts[8];
					result.primaryRayQueries=counts[9]; result.rasterDerivedPixels=counts[10]; result.unresolvedUntracedPixels=counts[11];
					result.specializedAllocated=counts[12]; result.specializedOverflow=counts[13];
					result.specializedRequested=result.specializedAllocated+result.specializedOverflow;
					for(size_t n=0;n<result.specializedPropertyOverflow.size();++n) result.specializedPropertyOverflow[n]=counts[14+n];
				for(size_t n=0;n<result.rasterRejections.size();++n) result.rasterRejections[n]=counts[kDiagnosticCounterStart+n];
					for(size_t n=0;n<result.proceduralReceivers.size();++n) result.proceduralReceivers[n]=counts[kProceduralCounterStart+n];
					const D3D12_RANGE noWrite{};
					pending->readback->Unmap(0,&noWrite);
					result.gpuMilliseconds=pending->timing.Read(pending->readback.get(),kTimestampOffset);
					if (uint64_t(result.evaluated)+result.noHit+result.depthMismatch+result.missingMaterial+result.invalid+result.baseOnly+result.unsupportedMaterial+result.missingTextures==result.sampled) {
						stats=result;
						if(pending->fullResolution && pending->width==specializedWidth && pending->height==specializedHeight) {
							const auto capacity=pending->output->specializedCapacity;
							const bool saturated=capacity && result.specializedAllocated==capacity &&
								uint64_t(result.specializedRequested)*4u>=uint64_t(capacity)*5u;
							specializedSaturationSamples=saturated?std::min(2u,specializedSaturationSamples+1u):0u;
							specializedTileMode=NativePBR::SpecializedMaterial::UseTileMode(pending->specializedTileMode,
								specializedSaturationSamples,result.specializedRequested,result.specializedAllocated,capacity);
						}
					} else failure="Screen material counter mismatch";
				} else failure="Screen material counter readback failed";
			}
			pending.reset();
		}
	public:
		void TrimObsoleteOutputAllocations(uint32_t width, uint32_t height)
		{
			if (!width || !height || width > 16384u || height > 16384u)
				return;
			const uint64_t pixels = uint64_t((width + 7u) & ~7u) * height;
			const uint64_t bytes = pixels * kSampleStride;
			const uint64_t identityBytes = pixels * MaterialFrameContract::kRayIdentityStride;
			// Submissions and downstream material frames retain their allocation.
			// Only the pool's sole-owner entries are safe to discard.
			for (auto& entry : outputPool)
				if (entry && entry.use_count() == 1 && (entry->bytes != bytes || entry->identityBytes != identityBytes))
					entry.reset();
		}
		bool WantsFrame(uint32_t frame,bool continuous=false) const
		{
			bool free = false;
			for (const auto& pending : submissions) {
				if (!pending) free = true;
				else if (pending->value==UINT64_MAX) return false;
			}
			return (continuous || free) && (lastFrame==UINT32_MAX || frame-lastFrame>=(continuous?1u:30u));
		}
		void Dispatch(const GraphicsBackend& backend,std::shared_ptr<const RasterFrame> raster,
			std::shared_ptr<const TopLevel> scene,uint32_t frame,uint32_t width,uint32_t height,bool fullResolution,bool continuous=false,bool collectStats=false,uint32_t materialPolicy=0,bool parallaxWarpFixEnabled=false,bool parallaxShadowEnabled=false,float mipBias=0.0f,std::shared_ptr<const ProjectedInputFrame> projection=nullptr,
			std::shared_ptr<const NativePBR::RawInputFrame> rawInputs=nullptr, uint32_t quality = kShadowQualityQuality,
			std::shared_ptr<Acquisition::Coordinator> authority=nullptr, const AccelerationWorker* geometryOwner=nullptr, NativePBR::FresnelPolicy fresnel={}, NativePBR::WetnessPolicy wetness={})
		{
			if (rasterAuthority != authority) {
				Reset();
				rasterAuthority = std::move(authority);
				rasterEventGeneration = 0;
			}
			if (rasterAuthority && rasterEventGeneration != rasterAuthority->EventGeneration()) {
				ZoneScopedN("NativePBR::DeliverAcquisitionPermissions");
				const auto generation = rasterAuthority->EventGeneration();
				const auto events = rasterAuthority->Drain(kRasterConsumer, Acquisition::Coordinator::kCapacity);
				for (const auto& event : events) {
					if (rasterJob && event.status.ticket.serial == rasterJob->ticket.serial &&
						event.status.subscription == rasterJob->subscription) rasterJob->completion = event.status;
					if (event.status.ticket.serial == rasterResidencyTicket.serial &&
						event.status.state == Acquisition::State::Updated &&
						(event.status.acquired & kGpuResident) && (event.status.Pending() & kCompleteTextures))
						rasterRetryPermission = rasterAuthority->Retry(event.status.ticket, true);
					if (event.status.state == Acquisition::State::Invalidated || event.status.state == Acquisition::State::Cancelled) {
						if (event.status.ticket.serial == rasterRetryPermission.ticket.serial) rasterRetryPermission = {};
						if (event.status.ticket.serial == rasterResidencyTicket.serial) rasterResidencyTicket = {};
					}
					(void)rasterAuthority->Retire(event.status.ticket, true, false);
				}
				rasterEventGeneration = generation;
			}
			if (GpuRetirementFailed()) { failure="Native GPU retirement fault; restart required"; return; }
			if (fullResolution && std::ranges::all_of(submissions, [](const auto& entry) { return bool(entry); }))
				WaitForInputRetirement(frame);
			if (!WantsFrame(frame,continuous)) {
				if (fullResolution && rawInputs && (rawInputs->diagnosticGates & DiagnosticGates::TraceMask))
					logger::info("[D13] frame={} material dispatch unavailable: submission admission",frame);
				return;
			}
			const bool trace = fullResolution && rawInputs && (rawInputs->diagnosticGates & DiagnosticGates::TraceMask);
			// Sparse occupancy is sampled at bounded cadence even outside Dev mode.
			collectStats=collectStats || (fullResolution && frame%120u==0u);
			if(fullResolution && (specializedWidth!=width || specializedHeight!=height)) {
				specializedWidth=width; specializedHeight=height; specializedSaturationSamples=0; specializedTileMode=false;
			}
			published.reset();
			auto availableSlot = std::find_if(submissions.begin(), submissions.end(), [](const auto& entry) { return !entry; });
			if (availableSlot==submissions.end()) { failure="Material submission slots are still in use"; return; }
			auto& pending = *availableSlot;
			if (!raster || raster->frame != frame || !raster->depth || !raster->depth->resource || !raster->cameraValid || !raster->readyFence ||
				!MaterialFrameContract::ValidProducerSignal(raster->readyValue, raster->readyFence->GetCompletedValue()) ||
				!width || !height || width>raster->width || height>raster->height) {
				failure="Waiting for current raster depth"; return;
			}
			if (fullResolution && (!rawInputs || !rawInputs->Matches({frame, rawInputs->stamp.scope, 0, 0}, width, height) ||
				!rawInputs->AllowsRasterEvaluation())) {
				failure="Waiting for certified raster material inputs"; return;
			}
			// A stale or unprepared scene is optional. Never reject a primary
			// raster frame on the basis of geometry or scene material revisions.
			if (scene && (!scene->scope || !scene->acceleration || !scene->producerFence ||
				!MaterialFrameContract::ValidProducerSignal(scene->producerValue, scene->producerFence->GetCompletedValue()) ||
				!scene->shadingGeometry || !scene->shadingGeometry->buffer || scene->shadingGeometry->revision != scene->geometryRevision ||
				!scene->materialEvaluation || !scene->materialEvaluation->records || !scene->materialEvaluation->bindings ||
				scene->materialEvaluation->instanceCount != scene->shadingGeometry->instanceCount ||
				(rawInputs && (scene->scope != rawInputs->stamp.scope || scene->geometryRevision != rawInputs->stamp.geometryRevision))))
				scene.reset();
			if (!fullResolution && !scene) { failure="No secondary scene for diagnostic probe"; return; }
			bool submitted=false;
			std::shared_ptr<RasterPreparation> preparedJob;
			try {
				Initialize(backend);
				auto* device=backend.d3d12Device.get();
				const auto catalog=NativePBR::MaterialCatalog::Shared().GetSnapshot();
				const auto desiredSeed=scene ? scene->materialEvaluation : nullptr;
				std::shared_ptr<const Eval> selectedRaster;
				std::vector<uint32_t> rasterRemap;
				if (fullResolution) {
					const auto& sources=rawInputs->materialSourceSnapshots;
					if (sources.size()!=rawInputs->materialSources.size()) {
						failure="Incoherent raster material source rows"; return;
					}
					const auto scope=rawInputs->stamp.scope;
					if (rasterJob && (rasterJob->scope != scope || rasterJob->catalog != catalog ||
						rasterJob->completion.state == Acquisition::State::Invalidated ||
						rasterJob->completion.state == Acquisition::State::Cancelled)) CancelRasterPreparation();
					if (rasterJob && (rasterJob->completion.state == Acquisition::State::Updated ||
						rasterJob->completion.state == Acquisition::State::Ready)) {
						if (!rasterJob->result) {
							failure=rasterJob->failure;
							rasterRetryPermission = rasterJob->authority->Retry(rasterJob->ticket, true);
							if (rasterRetryPermission.admitted) rasterJob->ticket = {};
							else (void)rasterJob->authority->Cancel(rasterJob->ticket);
							failedRasterPreparation = std::move(rasterJob); lastRasterFailure=frame;
							failedRasterPreparation->snapshotMemory.reset();
							failedRasterPreparation->uploads.clear();
							failedRasterPreparation->uploadCommands = nullptr;
							failedRasterPreparation->uploadAllocator = nullptr;
							failedRasterPreparation->previous.reset();
							logger::warn("NativePBR material preparation failed: {}", failure);
						} else preparedJob=rasterJob;
					}
					if (preparedJob && rasterCache && rasterCacheScope==scope && rasterCatalog==catalog) {
						// A job may have been queued for a different visible set.
						// Never replace its predecessor if an unchanged currently
						// visible source would lose its prepared row.
						auto protectedSources=geometryOwner ? geometryOwner->GeometryMaterialSources() : std::vector<Source>{};
						protectedSources.insert(protectedSources.end(),sources.begin(),sources.end());
						const auto before=MapRasterSources(protectedSources,rasterSources);
						const auto after=MapRasterSources(protectedSources,preparedJob->sources);
						uint32_t lost=0, lostBindings=0, lostRoleBindings=0;
						const auto& oldEval=*rasterCache;
						const auto& newEval=*preparedJob->result;
						for (size_t n=0; n<before.size(); ++n) {
							lost += before[n]!=UINT32_MAX && after[n]==UINT32_MAX;
							if (before[n]>=oldEval.rasterMaterialIndices.size() || after[n]>=newEval.rasterMaterialIndices.size()) continue;
							const bool oldReady=oldEval.rasterMaterialIndices[before[n]]!=UINT32_MAX;
							const bool newReady=newEval.rasterMaterialIndices[after[n]]!=UINT32_MAX;
							lostBindings+=oldReady && !newReady;
							if (before[n]<oldEval.bindingResidentRoles.size() && after[n]<newEval.bindingResidentRoles.size())
								lostRoleBindings+=(oldEval.bindingResidentRoles[before[n]] & ~newEval.bindingResidentRoles[after[n]])!=0u;
								if (before[n]<oldEval.rasterLandscapeBindingRows.size() && after[n]<newEval.rasterLandscapeBindingRows.size()) {
									const auto& oldRow=oldEval.rasterLandscapeBindingRows[before[n]];
									const auto& newRow=newEval.rasterLandscapeBindingRows[after[n]];
									if(oldRow[8]==6u) for(uint32_t layer=0;layer<8u;++layer) {
										const auto oi=oldRow[layer],ni=newRow[layer];
										if(oi<oldEval.bindingResidentRoles.size()) {
											const auto resident=ni<newEval.bindingResidentRoles.size()?newEval.bindingResidentRoles[ni]:0u;
											lostRoleBindings+=(oldEval.bindingResidentRoles[oi]&~resident)!=0u;
										}
									}
								}
						}
						// Retain the old generation on capacity-only regressions.
						// Asset/format/read failures are not proof that the old revision is current.
						const bool capacityOnly=!newEval.failureReasons.empty() &&
							std::ranges::all_of(newEval.failureReasons,[](const auto& item) {
								return item.first=="descriptor capacity" || item.first=="DXGI upload budget" || item.first=="source budget" || item.first=="system texture memory budget" ||
									item.first=="native texture pending" || item.first=="native texture admission deferred";
							});
						if (trace && (lostBindings || lostRoleBindings))
							logger::info("[D14] frame={} candidate={} lostBindings={} lostRoleBindings={} capacityOnly={}",frame,
								preparedJob->revision,lostBindings,lostRoleBindings,capacityOnly);
						if (lost || (capacityOnly && (lostBindings || lostRoleBindings))) {
							if (trace) logger::info("[D14] frame={} rejected material generation={} retained={} lostVisibleRows={} age={}",frame,
								preparedJob->revision,rasterCache->revision,lost,frame-preparedJob->queuedFrame);
							preparedJob.reset();
							(void)rasterJob->authority->Cancel(rasterJob->ticket);
							failedRasterPreparation = std::move(rasterJob);
							failedRasterPreparation->result.reset();
							failedRasterPreparation->uploads.clear();
							failedRasterPreparation->uploadCommands = nullptr;
							failedRasterPreparation->uploadAllocator = nullptr;
							failedRasterPreparation->snapshotMemory.reset();
							failedRasterPreparation->previous.reset();
							lastRasterFailure=frame;
						}
					}
					if (preparedJob && !CompatibleTextureNamespace(preparedJob->result.get(),desiredSeed.get())) {
						// An asynchronous fallback job can outlive the scene namespace.
						// Do not publish it over the current native scene.
						preparedJob.reset();
						CancelRasterPreparation();
					}
					if (preparedJob) {
						selectedRaster=preparedJob->result;
						rasterRemap=MapRasterSources(sources,preparedJob->sources);
					} else if (rasterCache && rasterCacheScope==scope && rasterCatalog==catalog) {
						selectedRaster=rasterCache;
						rasterRemap=MapRasterSources(sources,rasterSources);
					}
					const bool retryIncomplete=selectedRaster && !preparedJob &&
						(rasterRetryPermission.admitted || (selectedRaster->textureRequestsPending &&
							selectedRaster->texturePublicationGeneration != Eval::TexturePublicationGeneration())) &&
						std::ranges::any_of(rasterRemap,[&](uint32_t row) {
							return row<selectedRaster->bindingNeedsTextureRetry.size() && selectedRaster->bindingNeedsTextureRetry[row]!=0u;
						});
					const bool ownershipRetired=geometryOwner && !preparedJob &&
						geometryOwner->MaterialRetirementRevision()!=publishedRetirementRevision;
					if (!selectedRaster || !CompatibleTextureNamespace(selectedRaster.get(),desiredSeed.get()) || retryIncomplete || ownershipRetired ||
						[&] {
								for (size_t i=0; i<sources.size(); ++i)
									if (sources[i] && rasterRemap[i]==UINT32_MAX) return true;
								return false;
							}())
						QueueRasterPreparation(backend,DX12::GetTaskScheduler(),scope,frame,sources,desiredSeed,catalog,geometryOwner);
					if (trace) {
						if (selectedRaster && selectedRaster->failedTextures) {
							for (const auto& [reason,count]:selectedRaster->failureReasons)
								logger::info("[D14] frame={} materialRevision={} textureFailure={} count={}",frame,selectedRaster->revision,reason,count);
							if (!selectedRaster->failedExamples.empty())
								logger::info("[D14] frame={} failedTexture={} reason={}",frame,selectedRaster->failedExamples.front().first,selectedRaster->failedExamples.front().second);
						}
						const auto missing=selectedRaster ? uint32_t(std::count(rasterRemap.begin(),rasterRemap.end(),UINT32_MAX)) : uint32_t(sources.size());
						uint32_t lost=0;
						if (preparedJob && rasterCache && rasterCacheScope==scope && rasterCatalog==catalog) {
							const auto old=MapRasterSources(sources,rasterSources);
							for (size_t n=0;n<old.size();++n)
								lost += old[n]!=UINT32_MAX && rasterRemap[n]==UINT32_MAX;
						}
						logger::info("[D14] frame={} material sources={} missing={} lostOnReplacement={} selectedRevision={} cacheRevision={} queuedRevision={} queuedAge={} budgetRejected={} lastFailure={}",
							frame,sources.size(),missing,lost,selectedRaster?selectedRaster->revision:0u,rasterCache?rasterCache->revision:0u,
							rasterJob?rasterJob->revision:0u,rasterJob?frame-rasterJob->queuedFrame:0u,rasterJob?rasterJob->budgetRejected:0u,lastRasterFailure);
						for(size_t n=0;n<sources.size();++n) if(sources[n] && (!selectedRaster || rasterRemap[n]==UINT32_MAX)) {
							logger::info("[D13] frame={} first unmatched material source={} texture={}",frame,n+1,sources[n]->texturePaths[0]); break;
						}
					}
					if (!selectedRaster) {
						selectedRaster=UnavailableRasterBindings(device,desiredSeed);
						rasterRemap.assign(sources.size(),UINT32_MAX);
					}
					// A complete acceleration publication is authoritative. A stale
					// supplementary preparation must not evict it or change its
					// texture indices. Pending supplementary rows remain unavailable.
					if (!CompatibleTextureNamespace(selectedRaster.get(),desiredSeed.get())) {
						selectedRaster=UnavailableRasterBindings(device,desiredSeed);
						rasterRemap.assign(sources.size(),UINT32_MAX);
					}
				}
				const auto seed=scene ? scene->materialEvaluation : nullptr;
				const Eval emptyEvaluation{};
				const auto& evaluation=seed ? *seed : emptyEvaluation;
				const bool mappedScene=scene && rawInputs && !rawInputs->diagnosticBypass && rawInputs->MatchesRayGeneration(
					{frame,scene->scope,scene->geometryRevision,evaluation.revision});
				const uint32_t gridWidth=fullResolution?width:kWidth, gridHeight=fullResolution?height:kHeight;
				const uint64_t count=uint64_t(gridWidth)*gridHeight;
				if (count>UINT32_MAX || gridWidth>16384 || gridHeight>16384) { failure="Screen material dimensions unsupported"; return; }
				const uint32_t pitchPixels=(gridWidth+7u)&~7u;
				const uint64_t bytes=uint64_t(pitchPixels)*gridHeight*kSampleStride;
				const uint64_t identityBytes=uint64_t(pitchPixels)*gridHeight*MaterialFrameContract::kRayIdentityStride;
				const uint64_t meshShadowBytes=(materialPolicy & 7u) != 0u && parallaxShadowEnabled ?
					uint64_t(pitchPixels)*gridHeight*MaterialFrameContract::kParallaxShadowStride : 0u;
				// The optional tail plane is shared by terrain weights and mesh
				// variation witnesses; only one representation is used per receiver.
				const bool requestTerrainShadow=meshShadowBytes &&
					(((materialPolicy&5u)!=0u && selectedRaster && selectedRaster->hasRasterLandscape) ||
					 ((materialPolicy & NativePBR::ExtendedMaterialSettings::MeshVariationMask)!=0u &&
					  ((selectedRaster && selectedRaster->hasMeshVariation) ||
					   (scene && scene->materialEvaluation->hasMeshVariation))));
				const uint64_t requestedShadowBytes=meshShadowBytes*(requestTerrainShadow?2u:1u);
				const bool requestAuthoredEnvironment=wetness.Enabled() || (selectedRaster && selectedRaster->hasAuthoredEnvironment) ||
					(scene && scene->materialEvaluation->hasAuthoredEnvironment);
				const uint64_t requestedAuthoredBytes=requestAuthoredEnvironment?uint64_t(pitchPixels)*gridHeight*MaterialFrameContract::kOpticalStride:0u;
				const auto layout=NativePBR::SpecializedMaterial::Plan(gridWidth,gridHeight);
				if (bytes>UINT32_MAX || identityBytes>UINT32_MAX || requestedShadowBytes>UINT32_MAX || requestedAuthoredBytes>UINT32_MAX) {
					failure="Screen material byte address range exceeded"; return;
				}
				std::shared_ptr<OutputAllocation>* selected = nullptr;
				uint64_t tracked=0;
				for(auto& entry:outputPool) {
					if(entry) tracked+=entry->allocationBytes;
					if(!entry || entry.use_count()==1) {
						if(!selected || (entry && entry->bytes==bytes && entry->identityBytes==identityBytes &&
							entry->requestedShadowBytes==requestedShadowBytes && entry->requestedAuthoredBytes==requestedAuthoredBytes && entry->directoryBytes==layout.directoryBytes &&
							entry->specializedCapacity==layout.capacity)) selected=&entry;
					}
				}
				if(!selected) { failure="Material frame pool busy"; return; }
				auto& reusableOutput=*selected;
				const bool matching=reusableOutput && reusableOutput->bytes==bytes &&
					reusableOutput->identityBytes==identityBytes && reusableOutput->requestedShadowBytes==requestedShadowBytes &&
					reusableOutput->requestedAuthoredBytes==requestedAuthoredBytes;
				const bool reuse=matching;
				if(!reuse && reusableOutput) { tracked-=reusableOutput->allocationBytes; reusableOutput.reset(); }
				for(const auto& inFlight:submissions) if(inFlight) tracked+=6ull*65536;
				const auto available=videoBudget.Query(device,tracked);
				const uint64_t reserve=6ull*65536;
				const auto fits=[&](uint64_t additional) {
					return available.localBudget && tracked<=available.effectiveBytes &&
						reserve<=available.effectiveBytes-tracked && additional<=available.effectiveBytes-tracked-reserve;
				};
				const auto allocationSize=[&](uint64_t size) {
					const auto desc=CD3DX12_RESOURCE_DESC::Buffer(size,D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS);
					return device->GetResourceAllocationInfo(0,1,&desc).SizeInBytes;
				};
				if(!reuse) {
					auto replacement=std::make_shared<OutputAllocation>();
					const auto allocate=[&](uint64_t size) {
						const auto charge=allocationSize(size);
						if(charge==UINT64_MAX || !fits(charge)) throw std::runtime_error("Screen probe deferred by DXGI budget");
						auto resource=Eval::Buffer(device,size,D3D12_HEAP_TYPE_DEFAULT,D3D12_RESOURCE_STATE_UNORDERED_ACCESS,D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS);
						tracked+=charge; replacement->allocationBytes+=charge;
						return resource;
					};
					replacement->resource=allocate(bytes);
					replacement->rayIdentity=allocate(identityBytes);
					// Real, non-addressed backing for disabled root UAV/SRV bindings.
					replacement->materialLobes=allocate(4);
					replacement->specializedDirectory=allocate(4);
					replacement->specializedPool=allocate(4);
					replacement->authoredEnvironment=allocate(4);
					const auto dummyCharge=allocationSize(4);
					replacement->specializedAllocationBytes=2*dummyCharge;
					const auto expand=[&](auto& resource,uint64_t size,bool specialized) {
						if(!size) return false;
						try {
							const auto charge=allocationSize(size);
							auto expanded=allocate(size);
							resource=std::move(expanded);
							tracked-=dummyCharge; replacement->allocationBytes-=dummyCharge;
							if(specialized) replacement->specializedAllocationBytes+=charge-dummyCharge;
							return true;
						} catch(const std::exception&) { return false; }
					};
					replacement->bytes=bytes; replacement->identityBytes=identityBytes;
					replacement->requestedShadowBytes=requestedShadowBytes;
					replacement->requestedAuthoredBytes=requestedAuthoredBytes;
					if(expand(replacement->authoredEnvironment,requestedAuthoredBytes,false)) replacement->authoredBytes=requestedAuthoredBytes;
					if(expand(replacement->materialLobes,requestedShadowBytes,false)) replacement->lobeBytes=requestedShadowBytes;
					else if(requestTerrainShadow && expand(replacement->materialLobes,meshShadowBytes,false))
						replacement->lobeBytes=meshShadowBytes;
					if(layout.valid && expand(replacement->specializedDirectory,layout.directoryBytes,true)) {
						replacement->specializedEnabled=true; replacement->directoryBytes=layout.directoryBytes;
						if(expand(replacement->specializedPool,layout.payloadBytes,true)) {
							replacement->specializedCapacity=uint32_t(layout.capacity);
							replacement->payloadBytes=layout.payloadBytes;
						}
					}
					reusableOutput=std::move(replacement);
				}
				const bool shadowPlane=meshShadowBytes && reusableOutput->lobeBytes>=meshShadowBytes;
				const bool terrainShadowPlane=requestTerrainShadow && reusableOutput->lobeBytes==requestedShadowBytes;
				const bool authoredPlane=requestedAuthoredBytes && reusableOutput->authoredBytes==requestedAuthoredBytes;
				auto slot=std::make_shared<Submission>();
				slot->raster=std::move(raster); slot->scene=std::move(scene);
				slot->scope = rawInputs ? rawInputs->stamp.scope : slot->scene->scope;
				slot->geometryRevision = rawInputs ? rawInputs->stamp.geometryRevision : slot->scene->geometryRevision;
				if (rawInputs && projection && projection->stamp == rawInputs->stamp &&
					projection->rowCount==projection->instances.size() && projection->rowCount==projection->rasterDraws.size())
					slot->projection=std::move(projection);
				if (fullResolution) slot->rawInputs=std::move(rawInputs);
				slot->rasterEvaluation=selectedRaster;
				if (preparedJob) {
					slot->rasterUploads=preparedJob->uploads;
					slot->rasterUploadAllocator=preparedJob->uploadAllocator;
					slot->rasterUploadCommands=preparedJob->uploadCommands;
				}
				if (rasterRemap.empty()) rasterRemap.push_back(UINT32_MAX);
				slot->rasterMaterialLookup=Eval::Table(device,rasterRemap);
				// Valid backing for disabled buffer root SRVs; all corresponding
				// shader counts are zero. Acceleration SRVs use a null descriptor.
				slot->emptyTable = Eval::Table(device, std::vector<uint32_t>(128u, 0u));
				std::vector<uint32_t> projectionLookup(std::max(1u,evaluation.instanceCount),UINT32_MAX);
				std::vector<uint32_t> rasterProjectionLookup(slot->rawInputs ? std::max<size_t>(1u,slot->rawInputs->drawRecords.size()) : 1u,UINT32_MAX);
				if (slot->projection)
					for (uint32_t row=0;row<slot->projection->rowCount;++row) {
						const auto instance=slot->projection->instances[row];
						if (mappedScene && instance<evaluation.instanceCount) projectionLookup[instance]=row;
						const auto draw=slot->projection->rasterDraws[row];
						if (slot->rawInputs && draw && draw<=slot->rawInputs->drawRecords.size())
							rasterProjectionLookup[draw-1u]=row;
					}
				if (slot->projection && slot->rawInputs)
					for (const auto& [draw,row] : slot->projection->rasterAliases)
						if (draw && draw<=slot->rawInputs->drawRecords.size() && row<slot->projection->rowCount)
							rasterProjectionLookup[draw-1u]=row;
				slot->projectionLookup=Eval::Table(device,projectionLookup);
				slot->rasterProjectionLookup=Eval::Table(device,rasterProjectionLookup);
				// TLAS instance ordinals are the order of SceneInputs::geometry.
				// Cache the local-to-world rows rather than uploading them every frame.
				if (transformScene.lock() != slot->scene || !transformTable) {
					std::vector<std::array<float, 12>> rows;
					if (slot->scene && slot->scene->inputs && slot->scene->inputs->geometry.size() == evaluation.instanceCount) {
						rows.reserve(evaluation.instanceCount);
						for (const auto& shape : slot->scene->inputs->geometry) {
							if (!shape) { rows.clear(); break; }
							rows.push_back(shape->transform);
						}
					}
					transformCount = uint32_t(rows.size());
					if (rows.empty()) rows.emplace_back();
					transformTable = Eval::Table(device, rows);
					transformScene = slot->scene;
				}
				slot->transforms = transformTable;
				slot->frame=frame; slot->width=gridWidth; slot->height=gridHeight; slot->fullResolution=fullResolution; slot->sampleQuality=SanitizeNativeQuality(quality); slot->collectStats=collectStats; slot->fence=fence; slot->root=root; slot->pipeline=pipeline;
				slot->output=reusableOutput;
				if(mappedScene) PrepareSnowBake(*slot,geometryOwner,frame);
				slot->counters=Eval::Buffer(device,kCounterBytes,D3D12_HEAP_TYPE_DEFAULT,
					D3D12_RESOURCE_STATE_COPY_DEST,
					D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS);
				slot->counterInit=Eval::Table(device,std::vector<uint32_t>(kCounterCount,0));
				if (collectStats) {
					slot->readback=Eval::Buffer(device,kTimestampOffset+16,D3D12_HEAP_TYPE_READBACK,D3D12_RESOURCE_STATE_COPY_DEST);
					slot->timing.Initialize(device,backend.commandQueue.get());
				}
				slot->camera=Eval::Buffer(device,kCameraBytes,D3D12_HEAP_TYPE_UPLOAD,D3D12_RESOURCE_STATE_GENERIC_READ);
				// A clear zenith ray is useful only inside a fully enumerated
				// resident static tile. It is not a certificate of dynamic coverage.
				if(wetness.Enabled() && wetness.evidence[1]>0.5f && slot->scene &&
					slot->scene->inputs && slot->scene->inputs->residency) {
					const auto& grid=*slot->scene->inputs->residency;
					if(!grid.wholeCell && grid.size && slot->scene->bottoms.size()==slot->scene->inputs->geometry.size()) {
						for(size_t i=0;i<grid.resident.size();++i) {
							const auto& tile=grid.resident[i];
							if(!tile || tile->key!=grid.requested[i] || tile->state!=DX12::Tile::State::Ready ||
								!tile->preparationValidated || !tile->enumerationComplete || tile->hasUnattachedCells ||
								tile->failedShapes || tile->unlocalizedRejections) continue;
							const float x=float(double(tile->key.x)*grid.size),y=float(double(tile->key.y)*grid.size);
							wetness.skyTiles[i]={x,y,x+float(grid.size),y+float(grid.size)};
						}
					}
				}
				const Camera constants{slot->raster->camera.CameraProjInverse,slot->raster->camera.CameraViewInverse,
					slot->raster->camera.CameraPosAdjust,width,height,gridWidth,gridHeight,collectStats ? 1u : 0u,materialPolicy,parallaxWarpFixEnabled ? 1u : 0u,(shadowPlane ? 1u : 0u)|(terrainShadowPlane ? 2u : 0u),std::isfinite(mipBias) ? mipBias : 0.0f,slot->projection ? slot->projection->rowCount : 0u,frame,slot->rawInputs ? slot->rawInputs->ConsumerDrawCount({frame,slot->scope,mappedScene ? slot->scene->geometryRevision : 0u,mappedScene ? evaluation.revision : 0u}) : 0u, SanitizeNativeQuality(quality), transformCount,
					slot->rasterEvaluation ? slot->rasterEvaluation->instanceCount : 0u,
					slot->rasterEvaluation ? slot->rasterEvaluation->recordCount : 0u, evaluation.recordCount,
					slot->rawInputs ? uint32_t(slot->rawInputs->materialSources.size()) : 0u,
					slot->scene ? 1u : 0u, mappedScene ? 1u : 0u,
					slot->rasterEvaluation ? slot->rasterEvaluation->rasterSourceCount : 0u,
					fullResolution ? 0u : 0x44585031u, slot->rawInputs && fullResolution ? slot->rawInputs->diagnosticGates : 0u, authoredPlane?1u:0u, fresnel, wetness};
				void* mapped=nullptr; const D3D12_RANGE noRead{};
				Eval::Check(slot->camera->Map(0,&noRead,&mapped));
				std::memcpy(mapped,&constants,sizeof(constants)); slot->camera->Unmap(0,nullptr);
				const D3D12_DESCRIPTOR_HEAP_DESC heap{D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV,
					NativePBR::kGpuTextureDescriptorCapacity+4+NativePBR::InputOnly::kPlaneCount+kProjectedTextureCapacity,D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE,0};
				Eval::Check(device->CreateDescriptorHeap(&heap,IID_PPV_ARGS(slot->descriptors.put())));
				const auto cpu=slot->descriptors->GetCPUDescriptorHandleForHeapStart();
				const auto step=device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
				(slot->rasterEvaluation ? *slot->rasterEvaluation : evaluation).WriteTextureViews(device,cpu);
				D3D12_SHADER_RESOURCE_VIEW_DESC depth{};
				depth.Format=DXGI_FORMAT_R32_FLOAT; depth.ViewDimension=D3D12_SRV_DIMENSION_TEXTURE2D;
				depth.Shader4ComponentMapping=D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING; depth.Texture2D.MipLevels=1;
				device->CreateShaderResourceView(slot->raster->depth->resource.get(),&depth,
					{cpu.ptr+SIZE_T(NativePBR::kGpuTextureDescriptorCapacity)*step});
				const auto projectionDescriptor=NativePBR::kGpuTextureDescriptorCapacity+1;
				WriteProjectionViews(device,slot->projection.get(),{cpu.ptr+SIZE_T(projectionDescriptor)*step});
				const auto rawDescriptor=projectionDescriptor+1+kProjectedTextureCapacity;
				D3D12_SHADER_RESOURCE_VIEW_DESC rawView{};
				rawView.Format=DXGI_FORMAT_R32G32B32A32_UINT;
				rawView.ViewDimension=D3D12_SRV_DIMENSION_TEXTURE2D;
				rawView.Shader4ComponentMapping=D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
				rawView.Texture2D.MipLevels=1;
				for (uint32_t i=0;i<NativePBR::InputOnly::kPlaneCount;++i)
					device->CreateShaderResourceView(slot->rawInputs ? slot->rawInputs->planes[i]->resource.get() : nullptr,
						&rawView,{cpu.ptr+SIZE_T(rawDescriptor+i)*step});
				auto tokenView=depth;
				tokenView.Format=DXGI_FORMAT_R16G16B16A16_UNORM;
				device->CreateShaderResourceView(slot->rawInputs ? slot->rawInputs->evidence->texture->resource.get() : nullptr,
					&tokenView,{cpu.ptr+SIZE_T(rawDescriptor+NativePBR::InputOnly::kPlaneCount)*step});
				const auto sceneDescriptor=rawDescriptor+NativePBR::InputOnly::kPlaneCount+1u;
				D3D12_SHADER_RESOURCE_VIEW_DESC sceneView{};
				sceneView.ViewDimension=D3D12_SRV_DIMENSION_RAYTRACING_ACCELERATION_STRUCTURE;
				sceneView.Shader4ComponentMapping=D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
				sceneView.RaytracingAccelerationStructure.Location=slot->scene ? slot->scene->acceleration->GetGPUVirtualAddress() : 0u;
				device->CreateShaderResourceView(nullptr,&sceneView,{cpu.ptr+SIZE_T(sceneDescriptor)*step});
				Eval::Check(device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT,IID_PPV_ARGS(slot->allocator.put())));
				Eval::Check(device->CreateCommandList(0,D3D12_COMMAND_LIST_TYPE_DIRECT,slot->allocator.get(),pipeline.get(),IID_PPV_ARGS(slot->commands.put())));
				auto* command=slot->commands.get();
				ID3D12DescriptorHeap* heaps[]{slot->descriptors.get()};
				command->SetDescriptorHeaps(1,heaps); command->SetComputeRootSignature(root.get());
				const auto emptyAddress=slot->emptyTable->GetGPUVirtualAddress();
				command->SetComputeRootShaderResourceView(0,slot->scene ? slot->scene->shadingGeometry->buffer->GetGPUVirtualAddress() : emptyAddress);
				command->SetComputeRootShaderResourceView(1,seed ? evaluation.records->GetGPUVirtualAddress() : emptyAddress);
				command->SetComputeRootShaderResourceView(2,seed ? evaluation.bindings->GetGPUVirtualAddress() : emptyAddress);
				command->SetComputeRootDescriptorTable(3,slot->descriptors->GetGPUDescriptorHandleForHeapStart());
				command->SetComputeRootUnorderedAccessView(4,slot->output->resource->GetGPUVirtualAddress());
				command->SetComputeRoot32BitConstant(5,evaluation.instanceCount,0);
				auto sceneGpu=slot->descriptors->GetGPUDescriptorHandleForHeapStart();
				sceneGpu.ptr+=UINT64(sceneDescriptor)*step;
				command->SetComputeRootDescriptorTable(6,sceneGpu);
				command->SetComputeRootConstantBufferView(7,slot->camera->GetGPUVirtualAddress());
				command->SetComputeRootUnorderedAccessView(8,slot->counters->GetGPUVirtualAddress());
				command->SetComputeRootUnorderedAccessView(9,slot->output->rayIdentity->GetGPUVirtualAddress());
				command->SetComputeRootUnorderedAccessView(10,slot->output->materialLobes->GetGPUVirtualAddress());
				command->SetComputeRootShaderResourceView(11,slot->projectionLookup->GetGPUVirtualAddress());
				auto projectedGpu=slot->descriptors->GetGPUDescriptorHandleForHeapStart();
				projectedGpu.ptr+=UINT64(projectionDescriptor)*step;
				command->SetComputeRootDescriptorTable(12,projectedGpu);
				auto rawGpu=slot->descriptors->GetGPUDescriptorHandleForHeapStart();
				rawGpu.ptr+=UINT64(rawDescriptor)*step;
				command->SetComputeRootDescriptorTable(13,rawGpu);
				command->SetComputeRootShaderResourceView(14,(slot->rawInputs ? slot->rawInputs->drawTable.get() : slot->projectionLookup.get())->GetGPUVirtualAddress());
				command->SetComputeRootShaderResourceView(15,slot->transforms->GetGPUVirtualAddress());
				command->SetComputeRootShaderResourceView(16,(slot->rasterEvaluation ? slot->rasterEvaluation->records : evaluation.records)->GetGPUVirtualAddress());
				command->SetComputeRootShaderResourceView(17,(slot->rasterEvaluation ? slot->rasterEvaluation->bindings : evaluation.bindings)->GetGPUVirtualAddress());
				command->SetComputeRootShaderResourceView(18,(slot->rasterEvaluation ? slot->rasterEvaluation->rasterLandscapeRows : slot->projectionLookup)->GetGPUVirtualAddress());
				command->SetComputeRootShaderResourceView(19,slot->rasterMaterialLookup->GetGPUVirtualAddress());
				command->SetComputeRootShaderResourceView(20,slot->rasterProjectionLookup->GetGPUVirtualAddress());
				command->SetComputeRootUnorderedAccessView(21,slot->output->specializedDirectory->GetGPUVirtualAddress());
				command->SetComputeRootUnorderedAccessView(22,slot->output->specializedPool->GetGPUVirtualAddress());
				command->SetComputeRootUnorderedAccessView(23,slot->counters->GetGPUVirtualAddress()+kSpecializedCounterOffset);
				slot->specializedTileMode=fullResolution && specializedTileMode && slot->output->specializedCapacity!=0u;
				const uint32_t specializedConstants[]{slot->output->specializedCapacity,slot->output->specializedEnabled?1u:0u,slot->specializedTileMode?1u:0u};
				command->SetComputeRoot32BitConstants(24,3,specializedConstants,0);
				command->SetComputeRootUnorderedAccessView(25,slot->output->authoredEnvironment->GetGPUVirtualAddress());
				{
					command->CopyBufferRegion(slot->counters.get(),0,slot->counterInit.get(),0,kCounterBytes);
					const auto counterBarrier=CD3DX12_RESOURCE_BARRIER::Transition(slot->counters.get(),D3D12_RESOURCE_STATE_COPY_DEST,D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
					command->ResourceBarrier(1,&counterBarrier);
				}
				const auto begin=CD3DX12_RESOURCE_BARRIER::Transition(slot->raster->depth->resource.get(),
					D3D12_RESOURCE_STATE_COMMON,D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
				command->ResourceBarrier(1,&begin);
				TransitionProjectionViews(command, slot->projection.get(),
					D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
				if(slot->snowBake) {
					RecordSnowBake(command,*slot->snowBake);
					command->SetPipelineState(pipeline.get());
					command->SetComputeRootUnorderedAccessView(4,slot->output->resource->GetGPUVirtualAddress());
					command->SetComputeRoot32BitConstants(24,3,specializedConstants,0);
				}
				std::array<D3D12_RESOURCE_BARRIER,NativePBR::InputOnly::kPlaneCount+1> rawBarriers{};
				if (slot->rawInputs) {
					for (uint32_t i=0;i<NativePBR::InputOnly::kPlaneCount;++i)
						rawBarriers[i]=CD3DX12_RESOURCE_BARRIER::Transition(slot->rawInputs->planes[i]->resource.get(),
							D3D12_RESOURCE_STATE_COMMON,D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
					rawBarriers.back()=CD3DX12_RESOURCE_BARRIER::Transition(slot->rawInputs->evidence->texture->resource.get(),
						D3D12_RESOURCE_STATE_COMMON,D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
					command->ResourceBarrier(UINT(rawBarriers.size()),rawBarriers.data());
				}
				if (slot->output->shaderReadable) {
					const std::array outputBarriers{
						CD3DX12_RESOURCE_BARRIER::Transition(slot->output->resource.get(),D3D12_RESOURCE_STATE_COMMON,D3D12_RESOURCE_STATE_UNORDERED_ACCESS),
						CD3DX12_RESOURCE_BARRIER::Transition(slot->output->rayIdentity.get(),D3D12_RESOURCE_STATE_COMMON,D3D12_RESOURCE_STATE_UNORDERED_ACCESS),
						CD3DX12_RESOURCE_BARRIER::Transition(slot->output->materialLobes.get(),D3D12_RESOURCE_STATE_COMMON,D3D12_RESOURCE_STATE_UNORDERED_ACCESS),
						CD3DX12_RESOURCE_BARRIER::Transition(slot->output->specializedDirectory.get(),D3D12_RESOURCE_STATE_COMMON,D3D12_RESOURCE_STATE_UNORDERED_ACCESS),
						CD3DX12_RESOURCE_BARRIER::Transition(slot->output->specializedPool.get(),D3D12_RESOURCE_STATE_COMMON,D3D12_RESOURCE_STATE_UNORDERED_ACCESS),
						CD3DX12_RESOURCE_BARRIER::Transition(slot->output->authoredEnvironment.get(),D3D12_RESOURCE_STATE_COMMON,D3D12_RESOURCE_STATE_UNORDERED_ACCESS)};
					command->ResourceBarrier(UINT(outputBarriers.size()),outputBarriers.data());
				}
				slot->timing.Begin(command);
				{
					ZoneScopedN("DX12::NativePBR::RecordDispatch");
					command->Dispatch((gridWidth+7)/8,(gridHeight+7)/8,1);
				}
				slot->timing.End(command,slot->readback.get(),kTimestampOffset);
				const auto publicationBarrier=CD3DX12_RESOURCE_BARRIER::UAV(nullptr);
				command->ResourceBarrier(1,&publicationBarrier);
				if (slot->rawInputs) {
					for (auto& barrier:rawBarriers) std::swap(barrier.Transition.StateBefore,barrier.Transition.StateAfter);
					command->ResourceBarrier(UINT(rawBarriers.size()),rawBarriers.data());
				}
				TransitionProjectionViews(command, slot->projection.get(),
					D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_COMMON);
				const std::array end{
					CD3DX12_RESOURCE_BARRIER::Transition(slot->output->resource.get(),D3D12_RESOURCE_STATE_UNORDERED_ACCESS,D3D12_RESOURCE_STATE_COMMON),
					CD3DX12_RESOURCE_BARRIER::Transition(slot->output->rayIdentity.get(),D3D12_RESOURCE_STATE_UNORDERED_ACCESS,D3D12_RESOURCE_STATE_COMMON),
					CD3DX12_RESOURCE_BARRIER::Transition(slot->output->materialLobes.get(),D3D12_RESOURCE_STATE_UNORDERED_ACCESS,D3D12_RESOURCE_STATE_COMMON),
					CD3DX12_RESOURCE_BARRIER::Transition(slot->output->specializedDirectory.get(),D3D12_RESOURCE_STATE_UNORDERED_ACCESS,D3D12_RESOURCE_STATE_COMMON),
					CD3DX12_RESOURCE_BARRIER::Transition(slot->output->specializedPool.get(),D3D12_RESOURCE_STATE_UNORDERED_ACCESS,D3D12_RESOURCE_STATE_COMMON),
					CD3DX12_RESOURCE_BARRIER::Transition(slot->output->authoredEnvironment.get(),D3D12_RESOURCE_STATE_UNORDERED_ACCESS,D3D12_RESOURCE_STATE_COMMON),
					CD3DX12_RESOURCE_BARRIER::Transition(slot->raster->depth->resource.get(),D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE,D3D12_RESOURCE_STATE_COMMON)};
				command->ResourceBarrier(UINT(end.size()),end.data());
				if (collectStats) {
					const auto counterBarrier=CD3DX12_RESOURCE_BARRIER::Transition(slot->counters.get(),D3D12_RESOURCE_STATE_UNORDERED_ACCESS,D3D12_RESOURCE_STATE_COPY_SOURCE);
					command->ResourceBarrier(1,&counterBarrier);
					command->CopyBufferRegion(slot->readback.get(),0,slot->counters.get(),0,kCounterBytes);
				}
				Eval::Check(command->Close());
				Eval::Check(WaitForPublishedFence(backend.commandQueue.get(),nullptr,slot->raster->readyFence.get(),slot->raster->readyValue));
				if (slot->scene) Eval::Check(WaitForPublishedFence(backend.commandQueue.get(),nullptr,slot->scene->producerFence.get(),slot->scene->producerValue));
				if (slot->projection) Eval::Check(WaitForPublishedFence(backend.commandQueue.get(),nullptr,slot->projection->readyFence.get(),slot->projection->readyValue));
				if (slot->rawInputs) {
					Eval::Check(WaitForPublishedFence(backend.commandQueue.get(),nullptr,slot->rawInputs->readyFence.get(),slot->rawInputs->readyValue));
					Eval::Check(WaitForPublishedFence(backend.commandQueue.get(),nullptr,slot->rawInputs->evidence->readyFence.get(),slot->rawInputs->evidence->readyValue));
				}
				pending=std::move(slot);
				std::array<ID3D12CommandList*, 2> lists{};
				UINT listCount=0;
				if (pending->rasterUploadCommands) lists[listCount++]=pending->rasterUploadCommands.get();
				lists[listCount++]=command;
				backend.commandQueue->ExecuteCommandLists(listCount,lists.data());
				TracyPlot("NativePBR::SubmittedCommandLists", int64_t(listCount));
				submitted=true;
				lastFrame=frame;
				pending->output->shaderReadable=true;
				++submittedFrames;
				if (reuse) ++reusedAllocations;
				const auto value=nextValue+1;
				Eval::Check(backend.commandQueue->Signal(fence.get(),value));
				nextValue=value; pending->value=value;
				if (preparedJob) {
					if(trace) logger::info("[D14] frame={} material generation replaced old={} new={} rows={} recipes={} age={}",frame,
						rasterCache?rasterCache->revision:0u,pending->rasterEvaluation->revision,preparedJob->sources.size(),
						pending->rasterEvaluation->residentRecipes,frame-preparedJob->queuedFrame);
					const auto residencyAuthority = preparedJob->authority;
					const auto ticket = preparedJob->ticket;
					const auto result = pending->rasterEvaluation;
					const auto completionFence = pending->fence;
					rasterResidencyTicket = ticket;
					const bool texturesComplete = std::ranges::none_of(result->bindingNeedsTextureRetry, [](uint8_t needsRetry) { return needsRetry != 0; });
					if (residencyAuthority->AwaitResource(ticket)) {
						if (!NotifyOnFence(FencePoint(completionFence.get(), value), [residencyAuthority, ticket, result, completionFence, value, texturesComplete] {
							ZoneScopedN("NativePBR::RasterResidencyCompletion");
							if (GpuFenceRetired(completionFence.get(), value))
								(void)residencyAuthority->Publish(ticket, kCpuPrepared | kGpuResident | (texturesComplete ? kCompleteTextures : 0u), 0u, result);
							else (void)residencyAuthority->Cancel(ticket);
						})) {
							(void)residencyAuthority->Cancel(ticket);
							logger::warn("NativePBR GPU residency completion registration failed");
						}
					}
					preparedJob->ticket = {};
					rasterCache=pending->rasterEvaluation;
					rasterCatalog=preparedJob->catalog;
					rasterCacheScope=preparedJob->scope;
					publishedRetirementRevision=preparedJob->retirementRevision;
					rasterSources=std::move(preparedJob->sources);
					rasterJob.reset();
					lastRasterFailure=UINT32_MAX;
				}
				if (pending->fullResolution) {
					auto materialFrame=std::make_shared<MaterialFrame>();
					materialFrame->allocation=pending->output; materialFrame->samples=pending->output->resource; materialFrame->producerFence=pending->fence;
					materialFrame->rayIdentity=pending->output->rayIdentity;
					materialFrame->rayIdentityRowPitch=pitchPixels*MaterialFrameContract::kRayIdentityStride;
					materialFrame->materialLobes=pending->output->materialLobes;
					materialFrame->materialLobeRowPitch=shadowPlane?pitchPixels*MaterialFrameContract::kParallaxShadowStride:0u;
					materialFrame->specializedDirectory=pending->output->specializedDirectory;
					materialFrame->specializedPool=pending->output->specializedPool;
					materialFrame->authoredEnvironment=pending->output->authoredEnvironment;
					materialFrame->specializedEnabled=pending->output->specializedEnabled;
					materialFrame->specializedCapacity=pending->output->specializedCapacity;
					materialFrame->specializedAllocationBytes=pending->output->specializedAllocationBytes;
					materialFrame->materialPolicy=materialPolicy;
					materialFrame->fresnel=fresnel;
					materialFrame->parallaxEnabled=(materialPolicy & 7u)!=0u;
					materialFrame->parallaxShadows=shadowPlane;
					materialFrame->terrainHeightShadows=terrainShadowPlane;
					materialFrame->rawInputDraws=pending->rawInputs ? pending->rawInputs->draws : 0u;
					materialFrame->rawRasterEvidence=pending->rawInputs;
					materialFrame->diagnosticGates=pending->rawInputs ? pending->rawInputs->diagnosticGates : 0u;
					materialFrame->rasterMaterialEvaluation=pending->rasterEvaluation;
					materialFrame->rasterMaterialRevision=pending->rasterEvaluation ? pending->rasterEvaluation->revision : 0;
					materialFrame->rasterMaterialLookup=pending->rasterMaterialLookup;
					materialFrame->rasterMaterialSourceCount=pending->rawInputs ? uint32_t(pending->rawInputs->materialSources.size()) : 0u;
					materialFrame->rasterUnpreparedSources=uint32_t(std::count(rasterRemap.begin(),
						rasterRemap.begin()+materialFrame->rasterMaterialSourceCount,UINT32_MAX));
					materialFrame->projection=pending->projection;
					materialFrame->projectionLookup=pending->projectionLookup;
					materialFrame->raster=pending->raster; materialFrame->scene=pending->scene;
					materialFrame->descriptors=pending->descriptors;
					materialFrame->producerQueue=backend.commandQueue;
					materialFrame->producerValue=value; materialFrame->geometryRevision=pending->geometryRevision;
					materialFrame->materialRevision=seed ? seed->revision : 0;
					materialFrame->frame=frame; materialFrame->scope=pending->scope; materialFrame->quality=pending->sampleQuality;
					materialFrame->width=gridWidth; materialFrame->height=gridHeight; materialFrame->rowPitch=pitchPixels*kSampleStride;
					published=std::move(materialFrame);
					if (trace || frame % 120u == 0u) logger::info("[D01] frame={} NativePBR submitted fence={} coherent={} bypass={}", frame, value, bool(GetMaterialFrame(frame)), pending->rawInputs && pending->rawInputs->diagnosticBypass);
				}
				failure.clear();
			} catch (const std::exception& error) {
				failure=error.what();
				published.reset();
				if (submitted && pending) {
					// Do not record upload commands twice after submission.
					if (preparedJob && rasterJob==preparedJob) CancelRasterPreparation();
					pending->discard=true;
					const auto rescue=nextValue+1;
					if (SUCCEEDED(backend.commandQueue->Signal(fence.get(),rescue))) {
						nextValue=rescue; pending->value=rescue;
					}
				} else pending.reset();
			}
		}
	};
}
