#pragma once
#include <atomic>
#include <cstdint>

namespace NativePBR
{
	// Immutable row policy carried in the existing projection sampler word.
	// Low bits remain address modes and the original sRGB marker.
	enum class ProjectedSnowAppearance : uint32_t { Legacy = 1, ProceduralRetain = 2, ProceduralRetire = 3 };
	inline constexpr uint32_t kProjectedSnowPolicyShift = 30u;
	inline constexpr uint32_t kProjectedSnowPolicyMask = 3u << kProjectedSnowPolicyShift;
	inline std::atomic<uint32_t> projectedSnowAppearance{ static_cast<uint32_t>(ProjectedSnowAppearance::ProceduralRetain) };

	inline constexpr bool IsOrdinarySnowProjector(uint32_t descriptor)
	{
		// CaptureProjectedInputs currently only acquires Lighting technique None.
		// Do not retire resources on other projection techniques.
		return ((descriptor >> 24u) & 63u) == 0u &&
			(descriptor & ((1u << 15u) | (1u << 21u))) == ((1u << 15u) | (1u << 21u)) &&
			(descriptor & (1u << 1u)) == 0u;
	}

	inline constexpr uint32_t PackProjectedSnowPolicy(uint32_t samplerModes, ProjectedSnowAppearance mode)
	{
		return (samplerModes & ~kProjectedSnowPolicyMask) | (static_cast<uint32_t>(mode) << kProjectedSnowPolicyShift);
	}
}
