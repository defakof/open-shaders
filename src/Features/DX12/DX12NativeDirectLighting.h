#pragma once

#include "DX12NativeScreenProbe.h"
#include "../../../package/Shaders/Common/NativeShadowRT.hlsli"
#include "DX12NativeCharacterCasters.h"
#include "DX12Resources.h"
#include "VideoMemoryBudget.h"
#include "DX12NativeWorldLightClusters.h"
#include "DX12NativeLightRecords.h"

#include <array>
#include <atomic>
#include <memory>
#include <span>
#include <string>
#include <vector>

namespace DX12Native
{
	// Per-pixel OR mask over admitted emitters. A resident miss is not a world-coverage certificate.
	enum DirectVisibilityEvidence : uint32_t {
		DirectReceiverValid = 1u, DirectShadowNotRequested = 2u, DirectOccluded = 4u,
		DirectResidentMiss = 8u, DirectVisibilityUnavailable = 16u
	};

	/** @brief Immutable CPU/GPU emitter records from the same NativeLLF publication. */
	struct PublishedDirectLights
	{
		std::vector<DirectLightRecord> records;
		winrt::com_ptr<ID3D12Device> device;
		winrt::com_ptr<ID3D12Resource> buffer;
		bool Matches(ID3D12Device* requested, std::span<const DirectLightRecord> packed) const
		{
			return buffer && device.get() == requested && !packed.empty() &&
				packed.data() == records.data() && packed.size() == records.size();
		}
	};

	/** @brief Fenced packed diffuse/specular radiance with independent visibility evidence. */
	struct DirectLightingFrame
	{
		static constexpr auto coverage = MaterialFrameContract::LightingCoverage::SelectedDirectLights;
		static constexpr auto encoding = MaterialFrameContract::SignalEncoding::MaterialModulated;
		static constexpr auto sampling = MaterialFrameContract::SamplingLayout::FullResolution;
		uint32_t quality = kShadowQualityQuality;
		static constexpr auto reconstruction = MaterialFrameContract::ReconstructionState::Raw;
		static constexpr uint32_t available = MaterialFrameContract::DirectDiffuse | MaterialFrameContract::DirectSpecular | MaterialFrameContract::Transmission;
		std::shared_ptr<const NativeScreenProbe::MaterialFrame> material;
		std::shared_ptr<const CharacterCasterFrame> characters;
		std::shared_ptr<const WorldLightClusterFrame> clusters;
		winrt::com_ptr<ID3D12Resource> emptyClusterTable;
		winrt::com_ptr<ID3D12Resource> samples, visibility, lights, localLights, camera, counters, readback, counterInit;
		winrt::com_ptr<ID3D12DescriptorHeap> descriptors;
		winrt::com_ptr<ID3D12CommandAllocator> allocator;
		winrt::com_ptr<ID3D12GraphicsCommandList> commands;
		winrt::com_ptr<ID3D12RootSignature> root;
		winrt::com_ptr<ID3D12PipelineState> pipeline;
		winrt::com_ptr<ID3D12CommandQueue> producerQueue;
		winrt::com_ptr<ID3D12Fence> readyFence;
		uint64_t readyValue = 0, allocationBytes = 0;
		uint32_t frame = 0, width = 0, height = 0, rowPitch = 0;
		bool statsPending = false, timingSample=false;
		bool fixedBindingsRecorded = false;
		GpuTimestampPair timing;
		bool directionalIncluded = false;
		uint32_t visibilityRowPitch = 0;
		bool staticVisibilityAvailable = false, dynamicVisibilityAvailable = false;
		// Immutable secondary-ray light inputs, owned by this fenced frame.
		uint32_t lightCount = 0, shadowLightCount = 0, rejectedLightCount = 0;
		// Visibility is evaluated against resident geometry only; a miss is not certified scene-wide visibility.
		static constexpr bool shadowVisibilityResidentOnly = true;
		bool lightUploadUpdated = false;
		// Reuse both CPU packing storage and the slot's existing GPU upload on unchanged input.
		std::vector<std::array<float, 4>> packedLights, lightScratch;
		DirectDirectionalLight directional{};
		bool foliageScattering = false;
	};

	/** @brief Consumes the published material frame without retracing primary rays. */
	class DirectLightingTrace
	{
	public:
		~DirectLightingTrace();
		void Poll(uint32_t frame);
		/** @brief Prepare a free output slot without consuming material or camera inputs. */
		void Prepare(const GraphicsBackend& backend, uint32_t frame, uint32_t width, uint32_t height);
		void Reset() { pendingPreparation.reset(); pendingReuse.reset(); pendingRecord.reset(); current.reset(); for (auto& slot : slots) if (slot) slot->statsPending = false; Poll(UINT32_MAX); stats = {}; dispatchedLights = 0; failure.clear(); }
		void Dispatch(const GraphicsBackend& backend, std::shared_ptr<const NativeScreenProbe::MaterialFrame> material,
			std::span<const DirectPointLight> lights, bool inputsAvailable, const DirectDirectionalLight& directional,
			uint32_t viewportWidth, uint32_t viewportHeight, bool foliageScatteringEnabled = false,
			std::shared_ptr<const CharacterCasterFrame> characters = nullptr, uint32_t quality = kShadowQualityQuality,
			std::shared_ptr<const WorldLightClusterFrame> clusters = nullptr,
			std::span<const DirectLightRecord> prepacked = {},
			std::shared_ptr<const PublishedDirectLights> published = {}, bool deferRecording = false);
		/** @brief Submit the current material-dependent dispatch before its first consumer. */
		void SubmitPending(uint32_t frame);
		std::shared_ptr<const DirectLightingFrame> Get(uint32_t frame) const
		{
			return current && current->frame == frame && current->readyFence &&
				MaterialFrameContract::ValidProducerSignal(current->readyValue, current->readyFence->GetCompletedValue()) ? current : nullptr;
		}
		const std::string& Failure() const { return failure; }
		uint32_t DispatchedLights() const { return dispatchedLights; }
		struct Stats {
			uint32_t frame = 0;
			std::array<uint32_t, 8> counts{};
			uint32_t timingFrame=0;
			uint64_t asyncRecords=0, inlineRecords=0, duplicateRecords=0;
			double gpuMilliseconds=-1.0;
		};
		const Stats& GetStats() const { return stats; }

	private:
		void Initialize(const GraphicsBackend& backend);
		std::shared_ptr<DirectLightingFrame>* FindSlot(uint32_t width, uint32_t height);
		struct PreparedCommands {
			std::atomic<bool> finished{ false };
			std::shared_ptr<DirectLightingFrame> slot;
		};
		struct ReusableCommands : PreparedCommands {
			std::weak_ptr<DirectLightingFrame> target;
		};
		std::shared_ptr<PreparedCommands> pendingPreparation;
		std::shared_ptr<ReusableCommands> pendingReuse;
		enum class RecordState : uint8_t { Queued, Recording, Ready, Failed };
		struct RecordWork {
			std::atomic<RecordState> state{ RecordState::Queued };
			std::shared_ptr<DirectLightingFrame> slot;
			winrt::com_ptr<ID3D12CommandAllocator> allocator;
			winrt::com_ptr<ID3D12GraphicsCommandList> commands;
			bool fresh = false, collectStats = false;
		};
		std::shared_ptr<RecordWork> pendingRecord;
		static bool TryRecord(const std::shared_ptr<RecordWork>& work) noexcept;
		static void RecordDispatch(const std::shared_ptr<DirectLightingFrame>& slot, ID3D12GraphicsCommandList* command, bool fresh, bool collectStats);
		void QueueReuse(const std::shared_ptr<DirectLightingFrame>& slot);
		void AdoptReuse();
		static void CreateCommands(DirectLightingFrame& slot, ID3D12Device* device);
		std::shared_ptr<DirectLightingFrame> AllocateSlot(ID3D12Device* device, uint32_t width, uint32_t height);
		void QueuePreparation();
		static std::shared_ptr<DirectLightingFrame> AllocateFixedSlot(ID3D12Device* device, ID3D12RootSignature* signature, ID3D12PipelineState* state);
		static void RecordFixedBindings(DirectLightingFrame& slot, ID3D12Device* device);
		GraphicsBackend owner;
		winrt::com_ptr<ID3D12RootSignature> root;
		winrt::com_ptr<ID3D12PipelineState> pipeline;
		winrt::com_ptr<ID3D12Fence> completion;
		std::array<std::shared_ptr<DirectLightingFrame>, 3> slots;
		std::shared_ptr<DirectLightingFrame> current;
		VideoMemoryBudget videoBudget;
		uint64_t nextFence = 0;
		uint32_t dispatchedLights = 0;
		Stats stats;
		std::string failure;
	};
}
