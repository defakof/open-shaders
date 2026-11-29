#pragma once

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <memory>
#include <vector>
#include <cstddef>
#include <cstdint>
#include <mutex>
#include <unordered_map>

namespace DX12Native::Acquisition
{
	// Stable IDs must be issued by the source owner, not derived from a bare
	// engine pointer or a frame-local raster ordinal. Revisions are dependency-local.
	enum class Dependency : uint8_t { Geometry, Material, Placement, Permutation, Constants, SourceViews, TextureResidency, Light, Environment };
	enum class State : uint8_t { Unrequested, Queued, Preparing, AwaitingNaturalDrawObservation,
		AwaitingAuthorizedAcquisitionDraw, AwaitingResourceCompletion, Updated, Ready, Unsupported, Invalidated, Cancelled };
	enum class Route : uint8_t { Prepared, SharedCache, EngineMetadata, NaturalDraw, AdditionalDraw };
	struct Key
	{
		uint64_t scope = 0, identity = 0, revision = 0;
		Dependency dependency{};
		uint32_t property = 0;
		bool operator==(const Key&) const = default;
	};
	struct KeyHash
	{
		size_t operator()(const Key& key) const noexcept
		{
			size_t h = std::hash<uint64_t>{}(key.scope);
			const auto add = [&h](uint64_t v) { h ^= std::hash<uint64_t>{}(v) + 0x9e3779b9u + (h << 6u) + (h >> 2u); };
			add(key.identity); add(key.revision); add(static_cast<uint8_t>(key.dependency)); add(key.property);
			return h;
		}
	};
	struct Ticket
	{
		Key key{};
		uint64_t serial = 0;
		explicit operator bool() const { return serial != 0; }
	};
	struct Status
	{
		Ticket ticket{};
		State state = State::Unrequested;
		uint64_t permission = 0;  // Event version, not a draw permit.
		bool admitted = false;    // Only this caller may schedule the initial work.
		uint64_t subscription = 0, admissionGeneration = 0;
		uint32_t requested = 0, acquired = 0, unsupported = 0;
		uint32_t Pending() const { return requested & ~(acquired | unsupported); }
	};
	struct Request
	{
		Key key{};
		uint64_t consumers = 0;  // Registered consumer bit mask.
		uint32_t priority = 0, requirements = 0;
	};
	struct Publication { Status status; std::shared_ptr<const void> data; };
	struct Event { Status status; uint64_t recipients = 0; };
	struct DrawPolicy
	{
		uint64_t scope = 0;
		uint32_t perFrame = 0, perScope = 0, maxOutstanding = 0;
		bool allowGameplay = false, allowLoading = false;
	};
	struct Counters
	{
		uint64_t admitted = 0, deduplicated = 0, suppressed = 0, capacityRejected = 0;
		uint64_t permissions = 0, failures = 0, armed = 0, disarmed = 0;
		uint64_t drawAuthorizations = 0, drawDenied = 0, retries = 0;
		size_t entries = 0, outstandingDraws = 0, pendingEvents = 0, activeRequests = 0;
		uint64_t retired = 0, stalePublications = 0, maxPendingAgeMs = 0;
	};

	// No engine objects, callbacks, GPU resources or worker execution under
	// this mutex. Consumers keep tickets and receive completion events from
	// their producer; the table is never scanned on a frame boundary.
	class Coordinator
	{
	public:
		static constexpr size_t kCapacity = 8192;
		static constexpr uint32_t kRetries = 2;

		Status Submit(const Request& request)
		{
			std::scoped_lock lock(mutex);
			if (!request.key.scope || !request.key.identity || !request.key.revision || !request.consumers)
				return {};
			if (auto it = entries.find(request.key); it != entries.end()) {
				auto& e = it->second;
				const auto newConsumers = request.consumers & ~e.consumers;
				e.consumers |= request.consumers;
				e.priority = std::max(e.priority, request.priority);
				const auto added = request.requirements & ~e.requirements;
				e.requirements |= request.requirements;
				if (added && (e.state == State::Ready || e.state == State::Unsupported || e.state == State::Updated)) {
					e.serial = ++nextSerial;
					e.state = State::Queued;
					e.route = Route::Prepared;
					e.exhausted = 0;
					e.started = Clock::now();
					++e.permission; ++counters.permissions; ++counters.admitted;
					Emit(it->first, e);
					return View(it->first, e, true);
				}
				if (newConsumers && (Terminal(e.state) || e.state == State::Updated)) Emit(it->first, e);
				++counters.deduplicated;
				++counters.suppressed;
				return View(it->first, e, false);
			}
			// Reserve room for a notification from every live subscription.
			if (entries.size() + notifications.size() >= kCapacity) {
				++counters.capacityRejected;
				Status denied;
				denied.admissionGeneration = AdmissionGeneration();
				return denied;
			}
			auto& e = entries.try_emplace(request.key).first->second;
			e.serial = ++nextSerial;
			e.subscription = e.serial;
			e.started = Clock::now();
			e.consumers = request.consumers;
			e.priority = request.priority;
			e.requirements = request.requirements;
			++counters.admitted;
			return View(request.key, e, true);
		}

		Status Read(const Ticket& ticket) const
		{
			std::scoped_lock lock(mutex);
			const auto* e = Find(ticket);
			return e ? View(ticket.key, *e, false) : Status{ticket, State::Invalidated};
		}

		// Claim scheduled work once; producers may run independently.
		bool Begin(const Ticket& ticket)
		{
			std::scoped_lock lock(mutex);
			auto* e = Find(ticket);
			if (!e || e->state != State::Queued) return false;
			e->state = State::Preparing;
			return true;
		}

		uint64_t AdmissionGeneration() const { return admissionGeneration.load(std::memory_order_acquire); }
		uint64_t EventGeneration() const { return eventGeneration.load(std::memory_order_acquire); }
		// Drain only on a scheduler notification, not a frame poll. The latest
		// permission per stable subscription supersedes older undelivered events.
		std::vector<Event> Drain(uint64_t consumer, size_t limit)
		{
			std::vector<Event> result;
			if (!consumer || (consumer & (consumer - 1)) || !limit) return result;
			std::scoped_lock lock(mutex);
			result.reserve(std::min(limit, notifications.size()));
			for (auto it = notifications.begin(); it != notifications.end() && result.size() < limit;) {
				if (it->second.recipients & consumer) {
					result.push_back({it->second.status, consumer});
					it->second.recipients &= ~consumer;
				}
				if (!it->second.recipients) {
					it = notifications.erase(it);
					admissionGeneration.fetch_add(1, std::memory_order_release);
				} else ++it;
			}
			return result;
		}
		// Only the source owner can retire after durable positive/negative cache
		// installation and notification delivery. Cancellation needs no cache.
		bool Retire(const Ticket& ticket, bool durableResult)
		{
			std::unique_lock lock(mutex);
			auto* e = Find(ticket);
			if (!e || !Terminal(e->state) || e->drawOutstanding || notifications.contains(e->subscription) ||
				(e->state != State::Cancelled && !durableResult)) return false;
			auto data = std::move(e->data);
			entries.erase(ticket.key);
			++counters.retired;
			admissionGeneration.fetch_add(1, std::memory_order_release);
			lock.unlock();
			return true;
		}
		bool Exhaust(const Ticket& ticket, Route route)
		{
			std::scoped_lock lock(mutex);
			auto* e = Find(ticket);
			const auto index = static_cast<uint8_t>(route);
			if (!e || e->state != State::Preparing || e->drawOutstanding || index >= 4 || e->exhausted != index) return false;
			++e->exhausted;
			return true;
		}

		// Routes are ordered. Only the active producer can escalate after
		// exhausting an earlier route. AdditionalDraw never executes here.
		bool Await(const Ticket& ticket, Route route)
		{
			std::scoped_lock lock(mutex);
			auto* e = Find(ticket);
			if (!e || e->state != State::Preparing || e->drawOutstanding || route < e->route) return false;
			if (route != Route::NaturalDraw && route != Route::AdditionalDraw) return false;
			if (e->exhausted < static_cast<uint8_t>(route)) return false;
			e->route = route;
			e->state = route == Route::NaturalDraw ? State::AwaitingNaturalDrawObservation : State::AwaitingAuthorizedAcquisitionDraw;
			if (route == Route::NaturalDraw) {
				++counters.armed;
				armedIndex[Bucket(ticket.key)].fetch_add(1, std::memory_order_release);
			}
			return true;
		}

		bool ClaimNaturalDraw(const Ticket& ticket)
		{
			std::scoped_lock lock(mutex);
			auto* e = Find(ticket);
			if (!e || e->state != State::AwaitingNaturalDrawObservation) return false;
			Disarm(ticket.key, *e);
			e->state = State::Preparing;
			return true;
		}

		// Fast negative lookup on original draws; exact key check on bucket hit.
		Ticket ClaimNaturalDraw(const Key& key)
		{
			if (!armedIndex[Bucket(key)].load(std::memory_order_acquire)) return {};
			std::scoped_lock lock(mutex);
			auto it = entries.find(key);
			if (it == entries.end() || it->second.state != State::AwaitingNaturalDrawObservation) return {};
			auto& e = it->second;
			Disarm(key, e);
			e.state = State::Preparing;
			return {key, e.serial};
		}

		bool AwaitResource(const Ticket& ticket)
		{
			std::scoped_lock lock(mutex);
			auto* e = Find(ticket);
			if (!e || e->state != State::Preparing || e->drawOutstanding) return false;
			e->state = State::AwaitingResourceCompletion;
			return true;
		}

		// The immutable payload is prepared outside the lock. Only this slot
		// becomes authoritative, atomically with validation and completion.
		// The payload must represent the union of acquired properties.
		Status Publish(const Ticket& ticket, uint32_t acquired, uint32_t unsupported, std::shared_ptr<const void> data)
		{
			std::shared_ptr<const void> displaced;
			std::unique_lock lock(mutex);
			auto* e = Find(ticket);
			if (!e || e->drawOutstanding || (e->state != State::Preparing && e->state != State::AwaitingResourceCompletion) ||
				(acquired & unsupported) || ((acquired | unsupported) & ~e->requirements) ||
				(e->acquired & ~acquired) || (e->unsupported & ~unsupported) || (acquired && !data)) {
				++counters.stalePublications;
				return {};
			}
			displaced = std::move(e->data);
			e->data = std::move(data);
			e->acquired = acquired;
			e->unsupported = unsupported;
			const auto pending = e->requirements & ~(acquired | unsupported);
			e->state = pending ? State::Updated : (unsupported && !acquired) ? State::Unsupported : State::Ready;
			if (unsupported) ++counters.failures;
			++counters.permissions; ++e->permission;
			Emit(ticket.key, *e);
			return View(ticket.key, *e, false);
		}
		Publication ReadPublication(const Ticket& ticket) const
		{
			std::scoped_lock lock(mutex);
			const auto* e = Find(ticket);
			if (!e || e->state == State::Cancelled || e->state == State::Invalidated) return {};
			return {View(ticket.key, *e, false), e->data};
		}
		// Legacy status-only completion is restricted to zero-property requests.
		Status Complete(const Ticket& ticket, State result)
		{
			std::scoped_lock lock(mutex);
			auto* e = Find(ticket);
			if (!e || e->requirements || e->drawOutstanding || (e->state != State::Preparing && e->state != State::AwaitingResourceCompletion) ||
				(result != State::Updated && result != State::Ready && result != State::Unsupported)) return {};
			e->state = result;
			if (result == State::Unsupported) ++counters.failures;
			++counters.permissions; ++e->permission;
			Emit(ticket.key, *e);
			return View(ticket.key, *e, false);
		}

		// Only the coordinator owner may issue an explicit bounded retry.
		// Issue a fresh serial so an old asynchronous completion cannot win.
		Status Retry(const Ticket& ticket)
		{
			std::scoped_lock lock(mutex);
			auto* e = Find(ticket);
			if (!e || (e->state != State::Updated && e->state != State::Unsupported) || e->retries >= kRetries) return {};
			++e->retries;
			++counters.retries;
			++counters.permissions;
			++e->permission;
			e->serial = ++nextSerial;
			e->state = State::Queued;
			e->route = Route::Prepared;
			e->exhausted = 0;
			e->unsupported = 0;
			e->started = Clock::now();
			Emit(ticket.key, *e);
			return View(ticket.key, *e, true);
		}

		// Invalidation is explicit and source-owned. Remove only this key;
		// old tickets are rejected even if the same key is subsequently admitted.
		bool Invalidate(const Ticket& ticket)
		{
			std::unique_lock lock(mutex);
			auto* e = Find(ticket);
			if (!e) return false;
			Disarm(ticket.key, *e);
			ReleaseDraw(*e);
			e->state = State::Invalidated;
			++e->permission; ++counters.permissions;
			Emit(ticket.key, *e);
			auto data = std::move(e->data);
			entries.erase(ticket.key);
			admissionGeneration.fetch_add(1, std::memory_order_release);
			lock.unlock();
			return true;
		}

		bool Cancel(const Ticket& ticket)
		{
			std::scoped_lock lock(mutex);
			auto* e = Find(ticket);
			if (!e || e->state == State::Cancelled) return false;
			Disarm(ticket.key, *e);
			ReleaseDraw(*e);
			e->state = State::Cancelled;
			++e->permission; ++counters.permissions;
			Emit(ticket.key, *e);
			return true;
		}

		// Called by NativeScene at a verified engine boundary only. A grant
		// is a one-shot reservation, not evidence that a draw actually ran.
		// Policy changes require a scope/session reset, preventing budget resets.
		bool ConfigureDrawPolicy(DrawPolicy policy)
		{
			std::scoped_lock lock(mutex);
			if (!policy.scope || drawPolicy.scope || outstandingDraws) return false;
			drawPolicy = policy;
			return true;
		}

		bool ClaimAdditionalDraw(const Ticket& ticket, uint32_t frame, bool loading)
		{
			std::scoped_lock lock(mutex);
			auto* e = Find(ticket);
			if (e && e->state == State::AwaitingAuthorizedAcquisitionDraw && ticket.key.scope == drawPolicy.scope &&
				(loading ? drawPolicy.allowLoading : drawPolicy.allowGameplay) &&
				(!haveDrawFrame || frame >= drawFrame)) {
				if (!haveDrawFrame || frame != drawFrame) { drawFrame = frame; frameDraws = 0; haveDrawFrame = true; }
				if (frameDraws < drawPolicy.perFrame && scopeDraws < drawPolicy.perScope && outstandingDraws < drawPolicy.maxOutstanding) {
					++frameDraws; ++scopeDraws; ++outstandingDraws; ++counters.drawAuthorizations;
					e->drawOutstanding = true;
					e->state = State::Preparing;
					return true;
				}
			}
			++counters.drawDenied;
			return false;
		}

		bool FinishAdditionalDraw(const Ticket& ticket)
		{
			std::scoped_lock lock(mutex);
			auto* e = Find(ticket);
			if (!e || !e->drawOutstanding) return false;
			e->drawOutstanding = false;
			--outstandingDraws;
			return true;
		}

		void Reset()
		{
			std::unique_lock lock(mutex);
			// A future draw executor must quiesce before reset; none is installed.
			for (auto& [key, e] : entries) {
				Disarm(key, e);
				e.state = State::Invalidated;
				++e.permission; ++counters.permissions;
				Emit(key, e);
			}
			decltype(entries) displaced;
			displaced.swap(entries);
			admissionGeneration.fetch_add(1, std::memory_order_release);
			drawPolicy = {};
			haveDrawFrame = false;
			frameDraws = scopeDraws = 0;
			outstandingDraws = 0;
			lock.unlock();
		}

		Counters GetCounters() const
		{
			std::scoped_lock lock(mutex);
			auto result = counters;
			result.entries = entries.size();
			result.outstandingDraws = outstandingDraws;
			result.pendingEvents = notifications.size();
			const auto now = Clock::now();
			// Explicit diagnostics only; no frame-boundary scheduling scan.
			for (const auto& [key, e] : entries) {
				if (Terminal(e.state) || e.state == State::Updated) continue;
				++result.activeRequests;
				result.maxPendingAgeMs = std::max(result.maxPendingAgeMs, uint64_t(std::chrono::duration_cast<std::chrono::milliseconds>(now - e.started).count()));
			}
			return result;
		}

	private:
		using Clock = std::chrono::steady_clock;
		static constexpr size_t kArmedBuckets = 1024;
		static size_t Bucket(const Key& key) { return KeyHash{}(key) % kArmedBuckets; }
		static bool Terminal(State state) { return state == State::Ready || state == State::Unsupported || state == State::Cancelled || state == State::Invalidated; }
		struct Entry
		{
			uint64_t serial = 0, permission = 0, consumers = 0, subscription = 0;
			uint32_t acquired = 0, unsupported = 0;
			uint8_t exhausted = 0;
			Clock::time_point started{};
			std::shared_ptr<const void> data;
			uint32_t priority = 0, requirements = 0, retries = 0;
			State state = State::Queued;
			Route route = Route::Prepared;
			bool drawOutstanding = false;
		};
		Entry* Find(const Ticket& ticket)
		{
			auto it = entries.find(ticket.key);
			return it != entries.end() && ticket.serial && it->second.serial == ticket.serial ? &it->second : nullptr;
		}
		const Entry* Find(const Ticket& ticket) const
		{
			auto it = entries.find(ticket.key);
			return it != entries.end() && ticket.serial && it->second.serial == ticket.serial ? &it->second : nullptr;
		}
		Status View(const Key& key, const Entry& e, bool admitted) const
		{
			return {{key, e.serial}, e.state, e.permission, admitted, e.subscription,
				AdmissionGeneration(), e.requirements, e.acquired, e.unsupported};
		}
		void Emit(const Key& key, const Entry& e)
		{
			notifications.insert_or_assign(e.subscription, Event{View(key, e, false), e.consumers});
			eventGeneration.fetch_add(1, std::memory_order_release);
			eventGeneration.notify_all();
		}
		void Disarm(const Key& key, const Entry& e)
		{
			if (e.state == State::AwaitingNaturalDrawObservation) {
				++counters.disarmed;
				armedIndex[Bucket(key)].fetch_sub(1, std::memory_order_release);
			}
		}
		void ReleaseDraw(Entry& e)
		{
			if (e.drawOutstanding) { e.drawOutstanding = false; --outstandingDraws; }
		}
		mutable std::mutex mutex;
		std::unordered_map<Key, Entry, KeyHash> entries;
		std::unordered_map<uint64_t, Event> notifications;
		std::array<std::atomic<uint32_t>, kArmedBuckets> armedIndex{};
		std::atomic<uint64_t> eventGeneration{1}, admissionGeneration{1};
		uint64_t nextSerial = 0;
		Counters counters{};
		DrawPolicy drawPolicy{};
		uint32_t drawFrame = 0, frameDraws = 0, scopeDraws = 0;
		size_t outstandingDraws = 0;
		bool haveDrawFrame = false;
	};
}
