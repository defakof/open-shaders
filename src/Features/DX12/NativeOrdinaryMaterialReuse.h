#pragma once

#include "Features/NativePBR/NativeLegacyMaterialParameters.h"
#include <array>
#include <cstdint>
#include <optional>
#include <memory>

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
		NativePBR::LegacyMaterialParameters legacy;
		bool nativeMeshVariationEligible = false;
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
			cached.legacy == live.legacy && cached.nativeMeshVariationEligible == live.nativeMeshVariationEligible && cached.alpha == live.alpha && cached.clampMode == live.clampMode &&
			cached.uvTransform == live.uvTransform && cached.colorOffset == live.colorOffset;
	}

	// Copy the exact already observed values into the ordinary slow path.
	// This deliberately excludes classification, placement and visibility.
	template<class Source>
	void ApplyOrdinaryMaterialWitness(Source& source, const OrdinaryMaterialWitness& live)
	{
		source.observedShaderFlags = live.observedShaderFlags;
		source.authoredShaderFlags = live.authoredShaderFlags;
		source.nifThinSurface = live.nifThinSurface;
		source.nifFuzz = live.nifFuzz;
		source.legacy = live.legacy;
		source.nativeMeshVariationEligible = live.nativeMeshVariationEligible;
		source.alpha = live.alpha;
		source.clampMode = live.clampMode;
		source.uvTransform = live.uvTransform;
		source.colorOffset = live.colorOffset;
	}

	// Stack-only, one original draw callback. A rejected candidate can pass
	// these already acquired values to the slow route; never retain this
	// object in the persistent cache or across an engine callback.
	template<class Texture>
	struct OrdinaryDrawWitness
	{
		std::optional<OrdinaryMaterialWitness> material;
		std::shared_ptr<const Texture> textures;
	};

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
