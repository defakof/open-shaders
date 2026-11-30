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
	inline const std::atomic<uint32_t> projectedSnowAppearance{ static_cast<uint32_t>(ProjectedSnowAppearance::ProceduralRetire) };

	inline constexpr bool IsOrdinarySnowProjector(uint32_t descriptor)
	{
		// CaptureProjectedInputs currently only acquires Lighting technique None.
		// Do not retire resources on other projection techniques.
		return ((descriptor >> 24u) & 63u) == 0u &&
			(descriptor & ((1u << 15u) | (1u << 21u))) == ((1u << 15u) | (1u << 21u)) &&
			(descriptor & (1u << 1u)) == 0u;
	}

	// Additional authored projector equations: TreeAnim and LODObjectHD.
	// These are raster-only; their authored coverage is independent of appearance.
	inline constexpr bool IsSpecialSnowProjector(uint32_t descriptor)
	{
		const uint32_t technique=(descriptor>>24u)&63u;
		return (technique==12u || technique==15u) &&
			(descriptor&((1u<<15u)|(1u<<21u)))==((1u<<15u)|(1u<<21u)) &&
			!(descriptor&((1u<<1u)|(1u<<2u)|(1u<<18u)|(1u<<30u)|(1u<<31u)));
	}
	inline constexpr uint32_t kProjectedSnowStationaryCoordinates=1u<<29u;
	inline constexpr uint32_t kProjectedSnowReducedDetail=1u<<28u;

	// Mirrors the early raster consumer. No alpha, projected/base snow,
	// skin, model-space normal, PBR, world map or fur auxiliary paths.
	inline constexpr uint32_t kOpaqueIceExcludedPixelFlags =
		(1u<<1u)|(1u<<2u)|(1u<<3u)|(1u<<6u)|(1u<<15u)|(1u<<18u)|
		(1u<<19u)|(1u<<20u)|(1u<<21u)|(1u<<23u)|(1u<<30u)|(1u<<31u);
	inline constexpr bool IsOpaqueIceRasterDraw(uint32_t pixel, uint32_t vertex)
	{
		const uint32_t technique = (pixel >> 24u) & 63u;
		return (technique == 0u || technique == 11u) &&
			!(pixel & kOpaqueIceExcludedPixelFlags) && !(vertex & ((1u<<1u)|(1u<<2u)));
	}

	inline constexpr uint32_t PackProjectedSnowPolicy(uint32_t samplerModes, ProjectedSnowAppearance mode)
	{
		return (samplerModes & ~kProjectedSnowPolicyMask) | (static_cast<uint32_t>(mode) << kProjectedSnowPolicyShift);
	}
}
