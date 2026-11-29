#pragma once

#include <array>
#include <atomic>
#include <memory>
#include <cstdint>
#include <cstddef>
#include <functional>
#include <mutex>
#include <utility>
#include <unordered_map>

namespace Util
{
	enum class RuntimePreparationLane : uint8_t { General, Geometry, Character, Rigid, Material, Light, Count };
	inline constexpr std::size_t kRuntimePreparationLaneCount = static_cast<std::size_t>(RuntimePreparationLane::Count);
	// Separate admission quotas prevent a burst of new rigid meshes from
	// using the slots needed by the other preparation producers.
	inline constexpr std::array<uint32_t, kRuntimePreparationLaneCount> kRuntimePreparationLaneLimits{ 3, 2, 2, 4, 3, 2 };
	inline constexpr std::array<uint32_t, kRuntimePreparationLaneCount> kRuntimePreparationRunningLimits{ 1, 1, 1, 1, 2, 1 };
	constexpr bool ValidRuntimePreparationLane(RuntimePreparationLane lane)
	{
		return static_cast<std::size_t>(lane) < kRuntimePreparationLaneCount;
	}
	constexpr bool RuntimePreparationLaneHasCapacity(RuntimePreparationLane lane, uint32_t queued)
	{
		return ValidRuntimePreparationLane(lane) && queued < kRuntimePreparationLaneLimits[static_cast<std::size_t>(lane)];
	}

	enum class RuntimeReservationStatus : uint8_t { Admitted, AwaitingCapacity, Closed, Unavailable, Failed };
	struct RuntimeReservationResult
	{
		uint64_t id = 0;
		RuntimeReservationStatus status = RuntimeReservationStatus::Unavailable;
		uint64_t capacityGeneration = 0;
		std::shared_ptr<void> snapshotOwnership;
	};

	/** @brief Lifetime-safe access to the existing runtime task dispatcher.
	 * Fence callbacks may outlive the feature, but cannot call a closed dispatcher. */
	class RuntimeTaskGate
	{
	public:
		using Task = std::function<void()>;
		using Submitter = std::function<bool(Task)>;
		using TaggedSubmitter = std::function<bool(RuntimePreparationLane, Task)>;
		using Reserver = std::function<uint64_t(RuntimePreparationLane)>;
		using Completer = std::function<bool(uint64_t, Task)>;
		using DetailedReserver = std::function<RuntimeReservationResult(RuntimePreparationLane)>;

		explicit RuntimeTaskGate(Submitter submit) :
			submitter([submit = std::move(submit)](RuntimePreparationLane, Task task) { return submit && submit(std::move(task)); }) {}
		explicit RuntimeTaskGate(TaggedSubmitter submit, Reserver reserve = {}, Completer complete = {}) :
			submitter(std::move(submit)), reserver(std::move(reserve)), completer(std::move(complete)) {}

		explicit RuntimeTaskGate(TaggedSubmitter submit, DetailedReserver reserve, Completer complete,
			std::shared_ptr<const std::atomic<uint64_t>> generation) :
			submitter(std::move(submit)), completer(std::move(complete)), detailedReserver(std::move(reserve)),
			capacityGeneration(std::move(generation)) {}

		// A coalesced scheduler permission signal, independent of preparation work.
		// The retained atomic may be read safely after dispatcher shutdown.
		uint64_t CapacityGeneration() const
		{
			return (capacityGeneration ? capacityGeneration->load(std::memory_order_acquire) : 0) +
				memoryGeneration->load(std::memory_order_acquire);
		}

		// A placeholder counts against admission quotas but is not dispatchable.
		// Acquisition occurs outside all scheduler locks. Complete with an empty
		// task to cancel, including on exception or a rejected engine snapshot.
		RuntimeReservationResult TryReserveDetailed(RuntimePreparationLane lane, uint64_t bytes = 0)
		{
			std::scoped_lock lock(mutex);
			if (!submitter) return {0, RuntimeReservationStatus::Closed, CapacityGeneration()};
			if (!ValidRuntimePreparationLane(lane)) return {0, RuntimeReservationStatus::Unavailable, CapacityGeneration()};
			if (bytes > kSnapshotByteLimit) return {0, RuntimeReservationStatus::Unavailable, CapacityGeneration()};
			const auto used = liveSnapshotBytes->load(std::memory_order_acquire);
			if (bytes > kSnapshotByteLimit - used) return {0, RuntimeReservationStatus::AwaitingCapacity, CapacityGeneration()};
			RuntimeReservationResult result;
			if (detailedReserver) result = detailedReserver(lane);
			else if (reserver) {
				result.id = reserver(lane);
				result.status = result.id ? RuntimeReservationStatus::Admitted : RuntimeReservationStatus::Failed;
			}
			result.capacityGeneration = CapacityGeneration();
			if (result.id && bytes) {
				try {
					auto lease = std::make_shared<SnapshotLease>(liveSnapshotBytes, memoryGeneration, bytes);
					snapshotReservations.emplace(result.id, lease);
					result.snapshotOwnership = std::move(lease);
				}
				catch (...) { if (completer) (void)completer(result.id, {}); throw; }
			}
			return result;
		}
		uint64_t TryReserve(RuntimePreparationLane lane) { return TryReserveDetailed(lane).id; }
		bool CompleteReservation(uint64_t id, Task task = {})
		{
			std::scoped_lock lock(mutex);
			if (!id || !completer) return false;
			auto found = snapshotReservations.find(id);
			if (found == snapshotReservations.end()) return completer(id, std::move(task));
			const bool cancelled = !task;
			auto lease = found->second;
			if (task) task = [lease, work = std::move(task)] { work(); };
			const bool accepted = completer(id, std::move(task));
			if (accepted || cancelled) snapshotReservations.erase(found);
			return accepted;
		}

		bool TrySubmit(Task task) { return TrySubmit(RuntimePreparationLane::General, std::move(task)); }
		bool TrySubmit(RuntimePreparationLane lane, Task task)
		{
			std::scoped_lock lock(mutex);
			return submitter && task && ValidRuntimePreparationLane(lane) && submitter(lane, std::move(task));
		}

		void Close()
		{
			std::scoped_lock lock(mutex);
			submitter = {};
			reserver = {};
			completer = {};
			detailedReserver = {};
			snapshotReservations.clear();
		}
		/** @brief Bytes held by admitted snapshots, including cancelled running tasks. */
		uint64_t SnapshotBytes() const { return liveSnapshotBytes->load(std::memory_order_acquire); }

	private:
		static constexpr uint64_t kSnapshotByteLimit = 256ull * 1024ull * 1024ull;
		struct SnapshotLease
		{
			std::shared_ptr<std::atomic<uint64_t>> counter, generation;
			uint64_t bytes;
			SnapshotLease(std::shared_ptr<std::atomic<uint64_t>> count, std::shared_ptr<std::atomic<uint64_t>> version, uint64_t size) :
				counter(std::move(count)), generation(std::move(version)), bytes(size) { counter->fetch_add(bytes, std::memory_order_release); }
			~SnapshotLease() { counter->fetch_sub(bytes, std::memory_order_release); generation->fetch_add(1, std::memory_order_release); }
		};
		const std::shared_ptr<std::atomic<uint64_t>> liveSnapshotBytes = std::make_shared<std::atomic<uint64_t>>(0);
		const std::shared_ptr<std::atomic<uint64_t>> memoryGeneration = std::make_shared<std::atomic<uint64_t>>(0);
		std::unordered_map<uint64_t, std::shared_ptr<SnapshotLease>> snapshotReservations;
		std::mutex mutex;
		TaggedSubmitter submitter;
		Reserver reserver;
		Completer completer;
		DetailedReserver detailedReserver;
		const std::shared_ptr<const std::atomic<uint64_t>> capacityGeneration;
	};

	// Legacy immediate admission predicate, retained for policy tests and clients.
	// Native preparation uses the bounded FIFO policy below.
	inline constexpr uint32_t kRuntimePreparationQueueLimit = 16;
	inline constexpr uint32_t kRuntimePreparationConcurrency = 3;

	// Demand shaders normally win. After a bounded dispatch burst, permit
	// one native job (without exceeding the shared concurrency budget).
	inline constexpr uint32_t kShaderDispatchBurst = 16;
	constexpr bool RuntimePreparationFairTurn(uint32_t shaderDispatches)
	{
		return shaderDispatches >= kShaderDispatchBurst;
	}
	// Reserve a shader slot where the pool has more than one slot.
	constexpr bool CanDispatchRuntimePreparation(uint32_t running, uint32_t inFlight,
		int32_t limit, bool demanded, bool backgroundPending, bool fairTurn = false)
	{
		if ((demanded && !fairTurn) || limit <= 0 || running >= kRuntimePreparationConcurrency ||
			inFlight >= static_cast<uint32_t>(limit)) return false;
		if (demanded || backgroundPending)
			return limit == 1 ? fairTurn : running < static_cast<uint32_t>(limit - 1);
		return true;
	}

	constexpr bool CanQueueRuntimePreparation(bool closed, uint32_t queued)
	{
		return !closed && queued < kRuntimePreparationQueueLimit;
	}

	constexpr bool CanAdmitRuntimeTask(bool closed, bool runtimeInFlight, bool demandedShaders,
		uint32_t inFlight, int32_t limit)
	{
		return !closed && !runtimeInFlight && !demandedShaders && limit > 0 &&
		       inFlight < static_cast<uint32_t>(limit);
	}
}
