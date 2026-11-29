#pragma once
#include <atomic>
#include <cstdint>

namespace DX12Native::DiagnosticGates
{
	enum Gate : uint32_t
	{
		Winner = 1u << 0,
		RT0Mask = 1u << 1,
		DiagnosticHistory = 1u << 9,
		ValidityView = 1u << 16,
		TemporalView = 1u << 17,
		TraceVisibility = 1u << 18,
		BaseColorView = 1u << 20,
		NormalView = 1u << 21,
		RoughnessView = 1u << 22,
		AOView = 1u << 23,
		DirectDiffuseView = 1u << 24,
		IndirectDiffuseView = 1u << 25
	};
	inline constexpr uint32_t DefaultMask = Winner | RT0Mask;
	inline constexpr uint32_t ViewMask = ValidityView | TemporalView | BaseColorView | NormalView | RoughnessView | AOView | DirectDiffuseView | IndirectDiffuseView;
	inline constexpr uint32_t TraceMask = ViewMask | TraceVisibility;
	inline std::atomic<uint32_t> requested{DefaultMask};
	inline std::atomic<uint64_t> latched{UINT64_MAX};
	inline uint32_t FrameMask(uint32_t frame, bool developer)
	{
		if (!developer) return 0u;
		const auto current = latched.load(std::memory_order_acquire);
		if (uint32_t(current >> 32) == frame && current != UINT64_MAX) return uint32_t(current);
		const auto mask = requested.load(std::memory_order_relaxed) & ~uint32_t(DiagnosticHistory);
		latched.store((uint64_t(frame) << 32) | mask, std::memory_order_release);
		return mask;
	}
	inline bool Enabled(uint32_t mask, Gate gate) { return (mask & uint32_t(gate)) != 0u; }
}
