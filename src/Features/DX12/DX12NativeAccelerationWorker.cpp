#include "DX12NativeAcceleration.h"

#include "DX12GpuRetirement.h"
#include "DX12Control.h"
#include "Globals.h"
#include "DX12TaskScheduler.h"
#include "Utils/TracyZones.h"

#include <algorithm>
#include <limits>
#include <utility>

namespace DX12Native
{
	struct AccelerationWorker::State
	{
		std::mutex mutex;
		std::shared_ptr<const DX12::Grid> pending;
		std::shared_ptr<const SceneMaterialObservations> observations;
		std::shared_ptr<const SnowCoverageCatalog> snow;
		uint64_t lastObservationRevision=UINT64_MAX, lastSnowRevision=UINT64_MAX, materialRevision=0;
		std::shared_ptr<DX12::TaskScheduler> scheduler;
		std::atomic<std::shared_ptr<const TopLevel>> published{};
		std::atomic<bool> staged{ false };
		std::atomic<uint64_t> budgetDeferredRevision{ UINT64_MAX };
		winrt::com_ptr<ID3D11Device> device;
		winrt::com_ptr<ID3D11DeviceContext> context;
		uint64_t epoch = 0;
		uint64_t resetSerial = 0;
		uint64_t lastRevision = std::numeric_limits<uint64_t>::max();
		uint32_t lastScope = 0;
		bool includeMaterials = false;  // Session-latched profile; never changes on the worker.
		bool scheduled = false;
		bool closing = false;
		bool needsAdvance = false;
		winrt::com_ptr<ID3D12Fence> waitFence;
		uint64_t waitValue = 0;
		bool waitRegistered = false;
		bool waitReady = false;
		std::string failure;

		// Accessed only by the single admitted task, never the render thread.
		std::unique_ptr<AccelerationScene> acceleration;
		std::shared_ptr<const SceneInputs> inputs;
		uint64_t processedEpoch = 0;
		uint64_t processedResetSerial = 0;
	};

	AccelerationWorker::AccelerationWorker() = default;

	AccelerationWorker::~AccelerationWorker()
	{
		Stop();
	}

	bool AccelerationWorker::Start(ID3D11Device* a_device, ID3D11DeviceContext* a_context, bool geometryOnly)
	{
		if (!a_device || !a_context)
			return false;
		if (!state.load(std::memory_order_acquire)) {
			auto scheduler = DX12::GetTaskScheduler();
			if (!scheduler)
				return false;
			auto next = std::make_shared<State>();
			next->scheduler = std::move(scheduler);
			next->includeMaterials = !geometryOnly && globals::features::dx12Control.WantsMaterialPreparation();
			next->device.copy_from(a_device);
			next->context.copy_from(a_context);
			state.store(std::move(next), std::memory_order_release);
		}
		return true;
	}

	void AccelerationWorker::Request(std::shared_ptr<const DX12::Grid> a_grid)
	{
		RequestImpl(std::move(a_grid), false);
	}

	void AccelerationWorker::RequestStaged(std::shared_ptr<const DX12::Grid> a_grid)
	{
		RequestImpl(std::move(a_grid), true);
	}

	void AccelerationWorker::RequestImpl(std::shared_ptr<const DX12::Grid> a_grid, bool staged)
	{
		auto current = state.load(std::memory_order_acquire);
		if (!current || !a_grid || !a_grid->requested.front().scope)
			return;
		DX12::UpdateTaskWorkload(*current->scheduler, staged);
		const uint32_t scope = a_grid->requested.front().scope;
		{
			std::scoped_lock lock(current->mutex);
			if (current->closing)
				return;
			const bool wasStaged = current->staged.load(std::memory_order_acquire);
			if (staged)
				current->staged.store(true, std::memory_order_release);
			const bool scopeChanged=current->lastScope!=scope;
			const auto snowRevision=snowCoverage->Revision();
			const auto visible = current->published.load(std::memory_order_acquire);
			const bool texturesChanged = current->includeMaterials && visible && visible->inputs &&
				visible->scope == scope && visible->inputs->materialRevision == current->materialRevision &&
				visible->materialEvaluation && visible->materialEvaluation->textureRequestsPending &&
				visible->materialEvaluation->texturePublicationGeneration != NativeMaterialEvaluation::TexturePublicationGeneration();
			if (scopeChanged || current->lastRevision != a_grid->geometryRevision ||
				(current->includeMaterials && (current->lastObservationRevision!=sceneObservationRevision ||
					current->lastSnowRevision!=snowRevision || texturesChanged))) {
				if ((staged || wasStaged || (current->lastScope && current->lastScope != scope)) &&
					(!texturesChanged || scopeChanged || current->lastRevision != a_grid->geometryRevision ||
						current->lastObservationRevision != sceneObservationRevision || current->lastSnowRevision != snowRevision))
					current->published.store(nullptr, std::memory_order_release);
				current->lastScope = scope;
				current->lastRevision = a_grid->geometryRevision;
				if(current->includeMaterials) {
					if(current->lastObservationRevision!=sceneObservationRevision || !current->observations) {
						auto observations=std::make_shared<SceneMaterialObservations>();
						for(const auto& [_,binding]:geometryMaterials)
							if(binding.sceneObservation.source) observations->push_back(binding.sceneObservation);
						current->observations=std::move(observations);
						current->lastObservationRevision=sceneObservationRevision;
					}
					if(scopeChanged || current->lastSnowRevision!=snowRevision) {
						current->snow=snowCoverage->Snapshot(scope);
						current->lastSnowRevision=snowRevision;
					}
					++current->materialRevision;
				}
				current->budgetDeferredRevision.store(UINT64_MAX, std::memory_order_release);
				current->pending = std::move(a_grid);
				++current->epoch;
			}
			if (!staged)
				current->staged.store(false, std::memory_order_release);
		}
		TrySchedule(current);
	}

	void AccelerationWorker::Reset()
	{
		auto current = state.load(std::memory_order_acquire);
		if (!current)
			return;
		{
			std::scoped_lock lock(current->mutex);
			current->lastScope = 0;
			current->lastObservationRevision=UINT64_MAX;
			current->observations.reset();
			current->lastSnowRevision=UINT64_MAX;
			current->snow.reset();
			current->budgetDeferredRevision.store(UINT64_MAX, std::memory_order_release);
			current->lastRevision = std::numeric_limits<uint64_t>::max();
			current->pending.reset();
			current->published.store(nullptr, std::memory_order_release);
			current->staged.store(false, std::memory_order_release);
			current->failure.clear();
			++current->resetSerial;
			++current->epoch;
		}
		TrySchedule(current);
	}

	void AccelerationWorker::Stop()
	{
		auto current = state.exchange(nullptr, std::memory_order_acq_rel);
		if (!current)
			return;
		std::scoped_lock lock(current->mutex);
		current->closing = true;
		current->pending.reset();
		current->published.store(nullptr, std::memory_order_release);
		++current->epoch;
	}

	std::shared_ptr<const TopLevel> AccelerationWorker::GetScene() const
	{
		auto current = state.load(std::memory_order_acquire);
		return current && !current->staged.load(std::memory_order_acquire) ? current->published.load(std::memory_order_acquire) : nullptr;
	}

	bool AccelerationWorker::WholeCellBudgetDeferred(uint64_t revision) const
	{
		const auto current = state.load(std::memory_order_acquire);
		return current && current->budgetDeferredRevision.load(std::memory_order_acquire) == revision;
	}

	void AccelerationWorker::TrySchedule(const std::shared_ptr<State>& a_state)
	{
		std::scoped_lock lock(a_state->mutex);
		if (GraphicsBackend::NativeDeviceLost() || a_state->closing || a_state->scheduled || !a_state->failure.empty() || !a_state->scheduler)
			return;

		// A fence callback marks readiness and attempts admission. Active frames
		// retry denied admission and are a nonblocking fallback if registration fails.
		const bool changed = a_state->epoch != a_state->processedEpoch;
		const bool ready = a_state->needsAdvance &&
		                   (!a_state->waitFence || a_state->waitReady ||
							   (!a_state->waitRegistered && GpuFenceRetired(a_state->waitFence.get(), a_state->waitValue)));
		if (!changed && !ready)
			return;

		a_state->scheduled = true;
		try {
			if (a_state->scheduler->TrySubmit(DX12::TaskLane::Acceleration, [retained = a_state] { RunStep(retained); }))
				return;
		} catch (...) {}
		a_state->scheduled = false;
	}

	void AccelerationWorker::RunStep(std::shared_ptr<State> a_state)
	{
		ZoneScopedN("DX12::Acceleration::Task");
		uint64_t epoch = 0;
		uint64_t resetSerial = 0;
		bool changed = false;
		bool reset = false;
		std::shared_ptr<const DX12::Grid> next;
		std::shared_ptr<const SceneMaterialObservations> observations;
		std::shared_ptr<const SnowCoverageCatalog> snow;
		uint64_t materialRevision=0;
		std::shared_ptr<const TopLevel> completed;
		winrt::com_ptr<ID3D12Fence> waitFence;
		uint64_t waitValue = 0;
		bool needsAdvance = false;
		uint64_t deferredRevision = UINT64_MAX;
		std::string failure;

		try {
			{
				std::scoped_lock lock(a_state->mutex);
				if (a_state->closing || GraphicsBackend::NativeDeviceLost()) {
					a_state->scheduler->RecordCancellation(DX12::TaskLane::Acceleration);
					a_state->scheduled = false;
					return;
				}
				epoch = a_state->epoch;
				resetSerial = a_state->resetSerial;
				changed = epoch != a_state->processedEpoch;
				reset = resetSerial != a_state->processedResetSerial;
				if (changed) {
					next = std::exchange(a_state->pending, nullptr);
					observations=a_state->observations;
					snow=a_state->snow;
					materialRevision=a_state->materialRevision;
				}
			}

			if (reset) {
				a_state->inputs.reset();
				if (a_state->acceleration && !a_state->acceleration->Failure().empty())
					a_state->acceleration.reset();
				else if (a_state->acceleration)
					a_state->acceleration->Reset();
			}
			if (changed) {
				ZoneScopedN("DX12::Acceleration::CollectInputs");
				a_state->inputs = next ? CollectSceneInputs(std::move(next), a_state->includeMaterials,std::move(observations),materialRevision,std::move(snow)) : nullptr;
			}

			if (!a_state->acceleration && a_state->inputs) {
				auto backend = GraphicsBackend::Create(a_state->device.get(), a_state->context.get(), failure);
				auto acceleration = std::make_unique<AccelerationScene>();
				if (!backend || !acceleration->Initialize(*backend)) {
					if (failure.empty())
						failure = acceleration->Failure();
					if (failure.empty())
						failure = "Native acceleration initialization unavailable";
				} else {
					a_state->acceleration = std::move(acceleration);
				}
			}
			if (a_state->acceleration && failure.empty()) {
				auto& acceleration = *a_state->acceleration;
				acceleration.Advance(a_state->inputs);
				if (acceleration.BudgetDeferred() && a_state->inputs && a_state->inputs->residency && a_state->inputs->residency->wholeCell)
					deferredRevision = a_state->inputs->geometryRevision;
				completed = acceleration.GetScene();
				failure = acceleration.Failure();
				needsAdvance = (a_state->inputs && (!completed || completed->inputs!=a_state->inputs)) || acceleration.HasPendingBuilds() || acceleration.HasPendingOptimization();
				for (const auto& build : acceleration.builds) {
					if (build.fence && build.fence != UINT64_MAX && (!waitValue || build.fence < waitValue))
						waitValue = build.fence;
				}
				if (waitValue)
					waitFence = acceleration.completion;
			}
		} catch (const std::exception& error) {
			failure = error.what();
		} catch (...) {
			failure = "Unknown native acceleration task failure";
		}

		std::unique_lock lock(a_state->mutex);
		a_state->processedEpoch = epoch;
		a_state->processedResetSerial = resetSerial;
		a_state->needsAdvance = needsAdvance;
		const bool newWait = a_state->waitFence.get() != waitFence.get() || a_state->waitValue != waitValue;
		a_state->waitFence = std::move(waitFence);
		a_state->waitValue = waitValue;
		if (newWait) {
			a_state->waitRegistered = false;
			a_state->waitReady = false;
		}
		if (!a_state->closing && epoch == a_state->epoch) {
			if (deferredRevision != UINT64_MAX)
				a_state->budgetDeferredRevision.store(deferredRevision, std::memory_order_release);
			if (!failure.empty()) {
				a_state->failure = std::move(failure);
				a_state->published.store(nullptr, std::memory_order_release);
				logger::error("DX12 acceleration task failed: {}", a_state->failure);
			} else if (completed && completed != a_state->published.load(std::memory_order_acquire)) {
				a_state->published.store(std::move(completed), std::memory_order_release);
				a_state->scheduler->RecordPublication(DX12::TaskLane::Acceleration);
			}
		} else {
			a_state->scheduler->RecordCancellation(DX12::TaskLane::Acceleration);
		}
		a_state->scheduled = false;
		if (!a_state->closing && a_state->failure.empty() && a_state->waitFence &&
			!a_state->waitRegistered && !a_state->waitReady) {
			const auto dependency = FencePoint(a_state->waitFence.get(), a_state->waitValue);
			if (GpuFenceRetired(dependency.fence.get(), dependency.value)) {
				a_state->waitReady = true;
			} else {
				const std::weak_ptr<State> weak = a_state;
				auto* fence = dependency.fence.get();
				const auto value = dependency.value;
				try {
					a_state->waitRegistered = NotifyOnFence(dependency, [weak, fence, value] {
						if (auto current = weak.lock()) {
							{
								std::scoped_lock lock(current->mutex);
								if (current->closing || current->waitFence.get() != fence || current->waitValue != value)
									return;
								current->waitReady = true;
							}
							TrySchedule(current);
						}
					});
				} catch (...) {
					// A failed registration is retried by the active frame path.
					a_state->waitRegistered = false;
				}
			}
		}
		// Continue on a changed revision or an already retired fence. Do not poll
		// for memory-budget admission or wait for the next render hook.
		const bool reschedule = !a_state->closing && a_state->failure.empty() &&
			(a_state->epoch != a_state->processedEpoch || (a_state->needsAdvance && a_state->waitReady));
		lock.unlock();
		if (reschedule)
			TrySchedule(a_state);
	}
}
