#pragma once

#include <algorithm>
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
	};
	struct Request
	{
		Key key{};
		uint64_t consumers = 0;  // Registered consumer bit mask.
		uint32_t priority = 0, requirements = 0;
	};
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
		size_t entries = 0, outstandingDraws = 0;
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
				e.consumers |= request.consumers;
				e.priority = std::max(e.priority, request.priority);
				e.requirements |= request.requirements;
				++counters.deduplicated;
				++counters.suppressed;
				return View(it->first, e, false);
			}
			if (entries.size() >= kCapacity) {
				++counters.capacityRejected;
				return {};
			}
			auto& e = entries.try_emplace(request.key).first->second;
			e.serial = ++nextSerial;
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

		// Routes are ordered. Only the active producer can escalate after
		// exhausting an earlier route. AdditionalDraw never executes here.
		bool Await(const Ticket& ticket, Route route)
		{
			std::scoped_lock lock(mutex);
			auto* e = Find(ticket);
			if (!e || e->state != State::Preparing || e->drawOutstanding || route < e->route) return false;
			if (route != Route::NaturalDraw && route != Route::AdditionalDraw) return false;
			e->route = route;
			e->state = route == Route::NaturalDraw ? State::AwaitingNaturalDrawObservation : State::AwaitingAuthorizedAcquisitionDraw;
			if (route == Route::NaturalDraw) ++counters.armed;
			return true;
		}

		bool ClaimNaturalDraw(const Ticket& ticket)
		{
			std::scoped_lock lock(mutex);
			auto* e = Find(ticket);
			if (!e || e->state != State::AwaitingNaturalDrawObservation) return false;
			++counters.disarmed;
			e->state = State::Preparing;
			return true;
		}

		bool AwaitResource(const Ticket& ticket)
		{
			std::scoped_lock lock(mutex);
			auto* e = Find(ticket);
			if (!e || e->state != State::Preparing || e->drawOutstanding) return false;
			e->state = State::AwaitingResourceCompletion;
			return true;
		}

		// Source producer calls this after immutable publication, including
		// explicit partial or negative results. No implicit resubmission.
		Status Complete(const Ticket& ticket, State result)
		{
			std::scoped_lock lock(mutex);
			auto* e = Find(ticket);
			if (!e || e->drawOutstanding || (e->state != State::Preparing && e->state != State::AwaitingResourceCompletion) ||
				(result != State::Updated && result != State::Ready && result != State::Unsupported)) return {};
			e->state = result;
			if (result == State::Unsupported) ++counters.failures;
			++counters.permissions;
			++e->permission;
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
			return View(ticket.key, *e, true);
		}

		// Invalidation is explicit and source-owned. Remove only this key;
		// old tickets are rejected even if the same key is subsequently admitted.
		bool Invalidate(const Ticket& ticket)
		{
			std::scoped_lock lock(mutex);
			auto* e = Find(ticket);
			if (!e || e->drawOutstanding) return false;
			Disarm(*e);
			entries.erase(ticket.key);
			++counters.permissions;
			return true;
		}

		bool Cancel(const Ticket& ticket)
		{
			std::scoped_lock lock(mutex);
			auto* e = Find(ticket);
			if (!e || e->drawOutstanding || e->state == State::Cancelled) return false;
			Disarm(*e);
			e->state = State::Cancelled;
			++e->permission;
			++counters.permissions;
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
			std::scoped_lock lock(mutex);
			// Must be called at the lifecycle boundary, with any engine draw
			// executor quiesced. Async native completions can safely be rejected.
			entries.clear();
			drawPolicy = {};
			haveDrawFrame = false;
			frameDraws = scopeDraws = 0;
			outstandingDraws = 0;
		}

		Counters GetCounters() const
		{
			std::scoped_lock lock(mutex);
			auto result = counters;
			result.entries = entries.size();
			result.outstandingDraws = outstandingDraws;
			return result;
		}

	private:
		struct Entry
		{
			uint64_t serial = 0, permission = 0, consumers = 0;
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
		static Status View(const Key& key, const Entry& e, bool admitted)
		{
			return {{key, e.serial}, e.state, e.permission, admitted};
		}
		void Disarm(const Entry& e)
		{
			if (e.state == State::AwaitingNaturalDrawObservation) ++counters.disarmed;
		}
		mutable std::mutex mutex;
		std::unordered_map<Key, Entry, KeyHash> entries;
		uint64_t nextSerial = 0;
		Counters counters{};
		DrawPolicy drawPolicy{};
		uint32_t drawFrame = 0, frameDraws = 0, scopeDraws = 0;
		size_t outstandingDraws = 0;
		bool haveDrawFrame = false;
	};
}
