#pragma once

#include <atomic>
#include <cstdint>

namespace DX12Native::DiagnosticGates
{
	// ON means treat this logical predicate as satisfied, not certify evidence.
	// Physical resource validity, bounds and synchronization remain mandatory.
	enum Gate : uint32_t
	{
		Winner = 1u << 0,
		RT0Mask = 1u << 1,
		AllTargets = 1u << 2,
		PreviousCamera = 1u << 3,
		GeometryObservation = 1u << 4,
		DepthAgreement = 1u << 5,
		Participation = 1u << 6,
		BasisFlags = 1u << 7,
		CubemapGrid = 1u << 8,
		DiagnosticHistory = 1u << 9,
		ScenePointerHistory = 1u << 10,
		GeometryRevisionHistory = 1u << 11,
		SceneMaterialHistory = 1u << 12,
		RasterMaterialHistory = 1u << 13,
		ProviderRetry = 1u << 14
	};
	inline constexpr uint32_t PixelMask = DepthAgreement | Participation | BasisFlags;
	inline constexpr uint32_t DefaultMask = Winner | RT0Mask;
	inline std::atomic<uint32_t> requested{DefaultMask};
	inline std::atomic<uint64_t> latched{UINT64_MAX};

	// Render-thread callers share one engine-frame snapshot, including camera
	// observation which may precede the opaque-pass boundary.
	inline uint32_t FrameMask(uint32_t frame, bool developer)
	{
		if (!developer) return 0u;
		auto current = latched.load(std::memory_order_acquire);
		if (uint32_t(current >> 32) == frame && current != UINT64_MAX)
			return uint32_t(current);
		const auto mask = requested.load(std::memory_order_relaxed);
		latched.store((uint64_t(frame) << 32) | mask, std::memory_order_release);
		return mask;
	}
	inline bool Enabled(uint32_t mask, Gate gate) { return (mask & uint32_t(gate)) != 0u; }
}
