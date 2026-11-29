#pragma once

#include <array>
#include <cstdint>
#include <optional>

namespace DX12Native::Acquisition
{
	// Ordinary raster materials still require exact live evidence until the
	// source owner exposes authoritative material-property revisions. This is
	// a value witness, not an alternative stable identity or revision system.
	struct OrdinaryMaterialWitness
	{
		uint64_t observedShaderFlags = 0;
		std::optional<uint64_t> authoredShaderFlags;
		std::optional<std::array<float, 4>> nifThinSurface;
		std::optional<std::array<float, 2>> nifFuzz;
		float alpha = 1.0f;
		int32_t clampMode = -1;
		std::array<float, 4> uvTransform{};
		uint32_t colorOffset = UINT32_MAX;
	};

	template<class Source>
	bool MatchesOrdinaryMaterial(const Source& cached, const OrdinaryMaterialWitness& live)
	{
		return cached.observedShaderFlags == live.observedShaderFlags &&
			cached.authoredShaderFlags == live.authoredShaderFlags &&
			cached.nifThinSurface == live.nifThinSurface && cached.nifFuzz == live.nifFuzz &&
			cached.alpha == live.alpha && cached.clampMode == live.clampMode &&
			cached.uvTransform == live.uvTransform && cached.colorOffset == live.colorOffset;
	}

	// The caller holds immutable texture/catalog publications. A failed
	// witness always uses the existing live observation route.
	template<class Source, class Texture, class Catalog>
	bool CanReuseOrdinaryMaterial(const Source& cached, const OrdinaryMaterialWitness& live,
		const Texture& cachedTexture, const Texture& currentTexture,
		const Catalog& cachedCatalog, const Catalog& currentCatalog)
	{
		return cachedTexture && cachedTexture == currentTexture && cachedCatalog == currentCatalog &&
			MatchesOrdinaryMaterial(cached, live);
	}
}
