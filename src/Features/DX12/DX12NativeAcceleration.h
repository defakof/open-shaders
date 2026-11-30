#pragma once

#include "DX12NativeSceneInputs.h"
#include "Features/NativePBR/MaterialResidency.h"
#include "GraphicsBackend.h"
#include "VideoMemoryBudget.h"
#include "Features/NativePBR/NativeMaterialMetadata.h"
#include "RE/B/BSGeometry.h"

#include <array>
#include <atomic>
#include <memory>
#include <mutex>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

namespace NativePBR { struct MaterialCatalogSnapshot; }

namespace DX12Native
{
	struct SnowProjectionBinding;
	struct BottomLevel
	{
		std::shared_ptr<const DX12::Shape> shape;
		winrt::com_ptr<ID3D12Resource> acceleration;
	};

	struct ShadingGeometryBinding
	{
		uint32_t positionOffset = UINT32_MAX, indexOffset = UINT32_MAX, attributeOffset = UINT32_MAX, stride = 0;
		uint32_t vertexCount = 0, indexCount = 0, positionStride = 0, snowCoverageOffset = 0;
	};
	static_assert(sizeof(ShadingGeometryBinding) == 32);

	struct ShadingGeometry
	{
		winrt::com_ptr<ID3D12Resource> buffer;
		uint64_t bytes = 0, revision = 0;
		uint32_t instanceCount = 0, readyInstances = 0;
		std::vector<uint8_t> snowReady;
		bool HasBakedSnow(uint32_t instance) const { return instance<snowReady.size() && snowReady[instance]!=0u; }
	};

	struct TopLevel
	{
		std::shared_ptr<const SceneInputs> inputs;
		std::shared_ptr<const NativeMaterialEvaluation> materialEvaluation;
		std::shared_ptr<const ShadingGeometry> shadingGeometry;
		std::string shadingFailure;
		std::string materialFailure;
		std::vector<std::shared_ptr<const BottomLevel>> bottoms;
		winrt::com_ptr<ID3D12Resource> acceleration;
		winrt::com_ptr<ID3D12Fence> producerFence;
		uint64_t producerValue = 0;
		uint64_t blasBytes = 0, tlasBytes = 0;
		uint64_t geometryRevision = 0;
		uint32_t scope = 0;
	};

	/** @brief Asynchronously advances rigid BLAS/TLAS builds on the native DX12 queue. */
	class AccelerationScene
	{
		friend class AccelerationWorker;

	public:
		~AccelerationScene();
		/** @brief Retains the shared device and the native scene's direct queue. */
		bool Initialize(const GraphicsBackend& a_backend);
		/** @brief Invalidates the visible scene while letting submitted GPU work retire. */
		void Reset();
		/** @brief Returns only a GPU-completed TLAS, with all rigid casters retained. */
		std::shared_ptr<const TopLevel> GetScene() const { return published; }
		/** @brief Submitted builds still need GPU retirement even after scene reset. */
		bool HasPendingBuilds() const
		{
			for (const auto& build : builds)
				if (build.allocator)
					return true;
			return false;
		}
		/** @brief Reports an actual DX12 creation or submission error. */
		const std::string& Failure() const { return failure; }
		bool BudgetDeferred() const { return budgetDeferred; }

	private:
		/** @brief Only the serialized acceleration task may allocate or submit native AS work. */
		void Advance(std::shared_ptr<const SceneInputs> a_inputs);
		struct Build
		{
			winrt::com_ptr<ID3D12CommandAllocator> allocator;
			winrt::com_ptr<ID3D12GraphicsCommandList4> commands;
			winrt::com_ptr<ID3D12Resource> sourceUpload;
			winrt::com_ptr<ID3D12Resource> scratch;
			std::vector<NativeMaterialEvaluation::Upload> materialUploads;
			winrt::com_ptr<ID3D12Resource> shadingUpload;
			std::shared_ptr<BottomLevel> bottom;
			std::shared_ptr<TopLevel> top;
			uint64_t fence = 0, generation = 0;
		};

		winrt::com_ptr<ID3D12Resource> Buffer(uint64_t a_size, D3D12_HEAP_TYPE a_heap, D3D12_RESOURCE_STATES a_state, const wchar_t* a_name) const;
		void Begin(Build& a_build);
		void Submit(Build& a_build);
		void Retire();
		bool BuildBottom(Build& a_build, const std::shared_ptr<const DX12::Shape>& a_shape);
		bool BuildTop(Build& a_build);
		bool BuildMaterialUpdate(Build& a_build);
		void PrepareShadingGeometry(Build& a_build, TopLevel& top);
		bool HasPendingBottom(uint64_t a_identity, const DX12::Shape* a_shape) const;

		GraphicsBackend backend;
		mutable VideoMemoryBudget videoBudget;
		winrt::com_ptr<ID3D12Device5> device;
		winrt::com_ptr<ID3D12Fence> completion;
		std::array<Build, 2> builds;
		std::unordered_map<uint64_t, std::shared_ptr<const BottomLevel>> bottoms;
		std::shared_ptr<const SceneInputs> target;
		std::shared_ptr<const TopLevel> published;
		NativePBR::MaterialResidency materialResidency;
		uint64_t generation = 0, nextFence = 0;
		uint64_t targetRevision = 0, targetMaterialRevision = 0;
		uint32_t targetScope = 0;
		std::string failure;
		bool budgetDeferred = false;
	};

	/** @brief Task coordinator using the shared CPU pool. Snapshot delivery and completed-TLAS consumption never build on the caller. */
	class AccelerationWorker
	{
	public:
		AccelerationWorker();
		~AccelerationWorker();
		AccelerationWorker(const AccelerationWorker&) = delete;
		AccelerationWorker& operator=(const AccelerationWorker&) = delete;

		/** @brief Captures device references lazily; initialization runs on the shared pool. */
		bool Start(ID3D11Device* a_device, ID3D11DeviceContext* a_context);
		/** @brief Replaces the pending grid snapshot; only the latest unpublished request is built. */
		void Request(std::shared_ptr<const DX12::Grid> a_grid);
		/** @brief Builds a destination grid without exposing it to gameplay consumers. */
		void RequestStaged(std::shared_ptr<const DX12::Grid> a_grid);
		/** @brief Cancels eligibility without interrupting previously submitted GPU work. */
		void Reset();
		/** @brief Ends the session without waiting for queued CPU or GPU work. */
		void Stop();
		/** @brief Acquires the most recent completed immutable scene, never waiting for a build. */
		std::shared_ptr<const TopLevel> GetScene() const;
		// CPU-side geometry ownership is independent of a published TLAS or
		// a GPU descriptor namespace. Original draws observe source values;
		// only this acceleration-side store retains their immutable bindings.
		// Render-thread only; strong geometry ownership prevents pointer ABA.
		struct GeometryMaterialBinding
		{
			RE::NiPointer<RE::BSGeometry> geometry;
			uintptr_t property = 0, material = 0;
			DX12::CasterSource historyTopology{};
			uint64_t historyIdentity = 0;
			// Exact ranges belong to the live topology, not the frame draw ordinal.
			std::vector<std::pair<std::array<uint32_t,8>,uint32_t>> historyDrawRanges;
			SceneMaterialObservation sceneObservation;
			DX12::PreparedMaterialSource scalars;
			std::shared_ptr<const NativePBR::TextureSetSnapshot> textures;
			std::shared_ptr<const DX12::PreparedMaterialSource> snapshot;
			std::shared_ptr<const NativePBR::MaterialCatalogSnapshot> ordinaryCatalog;
			bool ordinaryEligible = false;
			std::unordered_map<uint32_t, std::shared_ptr<SnowProjectionBinding>> snowProjections;
		};

		const GeometryMaterialBinding* FindGeometryMaterial(const RE::BSGeometry* geometry) const
		{
			const auto it = geometryMaterials.find(geometry);
			return it == geometryMaterials.end() ? nullptr : &it->second;
		}

		const GeometryMaterialBinding* FindGeometryMaterial(const RE::BSGeometry& geometry) const
		{
			return FindGeometryMaterial(&geometry);
		}

		GeometryMaterialBinding* AcquireGeometryMaterial(RE::BSGeometry& geometry)
		{
			if (auto it = geometryMaterials.find(&geometry); it != geometryMaterials.end())
				return &it->second;
			auto& entry = geometryMaterials.try_emplace(&geometry).first->second;
			entry.geometry = RE::NiPointer<RE::BSGeometry>{&geometry};
			return &entry;
		}

		// Render-thread snapshot of authoritative geometry-owned material sources.
		// GPU jobs receive immutable source values, never live engine pointers.
		std::vector<std::shared_ptr<const DX12::PreparedMaterialSource>> GeometryMaterialSources() const
		{
			std::vector<std::shared_ptr<const DX12::PreparedMaterialSource>> sources;
			sources.reserve(geometryMaterials.size());
			for (const auto& [_, binding] : geometryMaterials)
				if (binding.snapshot) sources.push_back(binding.snapshot);
			return sources;
		}

		// Release only when our reference is the last remaining geometry owner.
		// A culled, occluded, temporarily untraced or off-screen geometry is not
		// retired. Submitted GPU jobs own their independent immutable snapshots.
		template<class OnRetire>
		void RetireUnownedGeometryMaterials(OnRetire&& onRetire)
		{
			for(auto it=geometryMaterials.begin();it!=geometryMaterials.end();) {
				const auto& geometry=it->second.geometry;
				if(geometry && geometry->parent==nullptr && geometry->GetRefCount()==1u) {
					onRetire(reinterpret_cast<uintptr_t>(it->first));
					it=geometryMaterials.erase(it);
					++materialRetirementRevision;
					++sceneObservationRevision;
				} else ++it;
			}
		}
		// A live geometry owner has a persistent history token independent of
		// draw order, TLAS generation and subcell residency. Invalidate on loss
		// of the immutable topology witness; never certify posed/dynamic data.
		void ObserveHistoryTopology(GeometryMaterialBinding& binding, const DX12::CasterSource& source)
		{
			if (!source.Valid()) {
				binding.historyTopology = {};
				binding.historyIdentity = 0;
				binding.historyDrawRanges.clear();
				return;
			}
			if (!binding.historyIdentity || binding.historyTopology != source) {
				binding.historyTopology = source;
				binding.historyIdentity = ++nextHistoryIdentity;
				binding.historyDrawRanges.clear();
			}
		}
		// Intern exact draw ranges once per geometry/topology lifetime. Tokens are
		// never recycled while earlier immutable frames may reference them.
		uint32_t HistoryDrawIdentity(GeometryMaterialBinding& binding, const std::array<uint32_t,8>& range)
		{
			if (!binding.historyIdentity) return 0u;
			for (const auto& [key, id] : binding.historyDrawRanges)
				if (key == range) return id;
			if (nextHistoryDrawIdentity == UINT32_MAX) return 0u; // Never wrap into an existing identity.
			const auto id = ++nextHistoryDrawIdentity;
			binding.historyDrawRanges.emplace_back(range, id);
			return id;
		}
		// Missing-data requests originate from a published scene binding. The
		// live snapshot already belongs to this geometry; only retain a reference.
		void ObserveMissingSceneMaterial(GeometryMaterialBinding& binding,const DX12::Shape& shape)
		{
			if(!binding.snapshot || !shape.material || shape.material->vertexBytes.empty() ||
				!shape.identity || !shape.casterSource.Valid() || binding.snapshot->rasterLandscapeLayers ||
				binding.snapshot->rasterEffect || binding.snapshot->rasterPbrGrass) return;
			auto& old=binding.sceneObservation;
			if(old.shapeIdentity==shape.identity && old.caster==shape.casterSource && old.transform==shape.transform &&
				old.source && *old.source==*binding.snapshot) return;
			old={shape.identity,shape.casterSource,shape.transform,binding.snapshot};
			++sceneObservationRevision;
		}
		uint64_t MaterialRetirementRevision() const { return materialRetirementRevision; }
		std::shared_ptr<SnowCoverageStore> SnowCoverage() const { return snowCoverage; }
		// Engine scope/session transitions also invalidate all owned sources.
		void ReleaseGeometryMaterials() {
			if(!geometryMaterials.empty()) { ++materialRetirementRevision; ++sceneObservationRevision; }
			geometryMaterials.clear();
		}

		/** @brief True when the matching whole-cell build exceeded available DXGI budget. */
		bool WholeCellBudgetDeferred(uint64_t revision) const;

	private:
		std::unordered_map<const RE::BSGeometry*, GeometryMaterialBinding> geometryMaterials;
		std::shared_ptr<SnowCoverageStore> snowCoverage=std::make_shared<SnowCoverageStore>();
		uint64_t materialRetirementRevision=0, nextHistoryIdentity=0, sceneObservationRevision=0;
		uint32_t nextHistoryDrawIdentity=0;
		struct State;
		void RequestImpl(std::shared_ptr<const DX12::Grid> a_grid, bool staged);
		static void TrySchedule(const std::shared_ptr<State>& a_state);
		static void RunStep(std::shared_ptr<State> a_state);
		std::atomic<std::shared_ptr<State>> state{};
	};
}
