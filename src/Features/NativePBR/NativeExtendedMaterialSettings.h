#pragma once
#include <cstdint>

namespace NativePBR
{
	// Existing eight-word FXC material coverage slot; independent native owner.
	struct alignas(16) ExtendedMaterialSettings
	{
		uint32_t complex = 1, parallax = 1, terrain = 0, blending = 1, shadows = 1, warp = 1;
		uint32_t pad[2]{};
		static constexpr uint32_t DefaultMask = 0x3bu;
		// Independent Terrain Variation setting, sampled once per material frame.
		static constexpr uint32_t MeshVariationMask = 1u << 6u;
		static constexpr uint32_t DynamicCubeConversionMask = 1u << 7u;
		constexpr uint32_t Mask() const
		{
			return (parallax != 0 ? 1u : 0u) | (complex != 0 ? 2u : 0u) |
				(terrain != 0 ? 4u : 0u) | (blending != 0 ? 8u : 0u) |
				(shadows != 0 ? 16u : 0u) | (warp != 0 ? 32u : 0u);
		}
		static constexpr ExtendedMaterialSettings FromMask(uint32_t m)
		{
			return { (m >> 1u) & 1u, m & 1u, (m >> 2u) & 1u, (m >> 3u) & 1u,
				(m >> 4u) & 1u, (m >> 5u) & 1u, {} };
		}
	};
	static_assert(sizeof(ExtendedMaterialSettings) == 32);
	static_assert(ExtendedMaterialSettings{}.Mask() == ExtendedMaterialSettings::DefaultMask);
}
