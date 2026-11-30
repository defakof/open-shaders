#pragma once
#include "NativeMaterialSampleAbi.h"

#include "NativePBRCompiler.h"

#include <array>
#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>

namespace NativePBR
{
	inline constexpr uint32_t kGpuMissingTexture = UINT32_MAX;
	inline constexpr uint32_t kGpuMaterialRecordVersion = 1;
	inline constexpr uint32_t kGpuTexturePoolCapacity = 256;
	inline constexpr uint32_t kGpuTextureDescriptorCapacity = 2 * kGpuTexturePoolCapacity;
	inline constexpr uint32_t kGpuRequiredTextureRoles = 0x07u;
	enum class GpuMaterialAvailability : uint8_t
	{
		Resident,
		PartiallyResident,
		Unavailable
	};
	/** @brief Resource coverage is independent of recipe feature-support diagnostics. */
	inline GpuMaterialAvailability ClassifyGpuMaterialAvailability(uint32_t a_resident, uint32_t a_requested)
	{
		return (a_resident & (a_requested | kGpuRequiredTextureRoles)) == (a_requested | kGpuRequiredTextureRoles) ?
			GpuMaterialAvailability::Resident : a_resident ?
			GpuMaterialAvailability::PartiallyResident : GpuMaterialAvailability::Unavailable;
	}
	inline constexpr uint32_t kGpuDrawUsesVertexColor = 1u;
	inline constexpr uint32_t kGpuDrawProjected = 2u;
	/** @brief A companion-prepared opaque instance may only use an authoritative NativePBR material. */
	inline constexpr uint32_t kGpuDrawPreparedOpaque = 4u;
	inline constexpr uint32_t kGpuDrawProjectedSnowCandidate = 1u << 3;
	inline constexpr uint32_t kGpuSnowCoverageShift = 16u;
	inline constexpr uint32_t kGpuSnowCoverageMask = 0xffu << kGpuSnowCoverageShift;
	/** @brief Adds frame-local native snow coverage without changing the 24-byte draw ABI. */
	inline uint32_t WithNativeSnowCoverage(uint32_t a_flags, float a_coverage)
	{
		const auto coverage = std::isfinite(a_coverage) ? std::clamp(a_coverage, 0.0f, 1.0f) : 0.0f;
		return (a_flags & ~kGpuSnowCoverageMask) | (uint32_t(coverage * 255.0f + 0.5f) << kGpuSnowCoverageShift);
	}
	/** @brief Cover-eligible mode bypasses terrain locality for marked native receivers. */
	inline float NativeSnowCoverage(float a_local, bool a_coverEligible)
	{
		return a_coverEligible ? 1.0f :
			(std::isfinite(a_local) ? std::clamp(a_local, 0.0f, 1.0f) : 0.0f);
	}
	/** @brief Controls.y bit 8 switches the packed map from PBR RMAOS to legacy environment/complex channels. */
	inline constexpr uint32_t kGpuLegacyComplexMask = 1u << 8;
	inline constexpr uint32_t kGpuLegacyMaterial = 1u << 9;
	inline constexpr uint32_t kGpuLegacyHeightAlpha = 1u << 10;
	inline constexpr uint32_t kGpuLegacySpecularEvidence = 1u << 11;
	inline constexpr uint32_t kGpuLegacyEnvironmentEvidence = 1u << 12;
	inline constexpr uint32_t kGpuLegacyMultilayer = 1u << 13;
	inline constexpr uint32_t kGpuLegacyLayerEvidence = 1u << 14;
	inline constexpr uint32_t kGpuMeshVariationEligible = 1u << 15;
	// Previously reserved controls.y bits; the 304-byte record layout is unchanged.
	inline constexpr uint32_t kGpuAuthoredRoleShift = 16u;
	inline constexpr uint32_t kGpuAuthoredRoleMask = 0x7fu << kGpuAuthoredRoleShift;
	inline constexpr uint32_t kGpuResolvedParameters = 1u << 23u;
	// Existing reserved controls.y bits; no record layout or stride change.
	inline constexpr uint32_t kGpuIceProfileShift = 24u;
	inline constexpr uint32_t kGpuOpaqueIceReplacement = 1u << 27u;
	inline constexpr uint32_t kGpuStationaryIceCoordinates = 1u << 28u;
	inline constexpr uint32_t kGpuSecondaryIceReplacement = 1u << 29u;
	inline constexpr uint32_t kGpuLegacyEnvironmentDeclared = 1u << 30u;
	inline constexpr uint32_t kGpuLegacyEye = 1u << 31u;
	// The existing eighth descriptor pair is reserved for the optional cube.
	inline constexpr uint32_t kGpuLegacyCubeRole = 1u << 7u;
	inline uint32_t GpuLegacyCubeRequested(const Recipe& recipe)
	{
		return !recipe.parameters.nativeOpaqueIceReplacement && !recipe.legacyCubeCanonicalPath.empty() ?
			kGpuLegacyCubeRole : 0u;
	}
	inline constexpr uint32_t kRayMaterialOptionParallax = 1u << 0;
	inline constexpr uint32_t kRayMaterialOptionComplex = 1u << 1;
	inline constexpr uint32_t kRayMaterialOptionSnowParallaxUV = 1u << 2;
	inline constexpr uint32_t RayRequiredTextureRoles(uint32_t a_requested, bool a_parallaxEnabled)
	{
		return a_parallaxEnabled ? a_requested : a_requested & ~(1u << static_cast<uint32_t>(TextureRole::Displacement));
	}
	using GpuTextureLocation = std::array<uint32_t, 2>;
	using GpuTextureLocations = std::array<GpuTextureLocation, static_cast<size_t>(TextureRole::Count)>;
	/** @brief Converts one physical DDS page to the matching linear or sRGB SRV index. */
	inline uint32_t GpuTextureDescriptorIndex(uint32_t a_pool, TextureInterpretation a_interpretation)
	{
		return a_pool < kGpuTexturePoolCapacity ?
			a_pool + (a_interpretation == TextureInterpretation::ColorSrgb ? kGpuTexturePoolCapacity : 0) :
			kGpuMissingTexture;
	}
	inline constexpr uint32_t TextureRoleBit(TextureRole role)
	{
		return 1u << static_cast<uint32_t>(role);
	}

	/** @brief Texture roles required by the current base surface evaluation. */
	inline uint32_t GpuBaseRequestedTextureRoles(const Recipe& recipe)
	{
		if (recipe.parameters.nativeOpaqueIceReplacement) return 0u;
		return (recipe.parameters.legacyMaterial ? 0x03u : kGpuRequiredTextureRoles) |
			(recipe.textures[static_cast<size_t>(TextureRole::Emission)].canonicalPath.empty() ? 0u : TextureRoleBit(TextureRole::Emission));
	}

	/** @brief A red-only height map cannot supply the packed green fuzz roughness channel. */
	inline bool GpuAcceptsRedOnlyTexture(const Recipe& recipe, TextureRole role)
	{
		return role == TextureRole::Displacement && !recipe.parameters.legacyHeightAlpha &&
			!((ActiveOpaquePbrFlags(recipe) & uint32_t(PBRFlags::Fuzz)) != 0 &&
				recipe.parameters.fuzzRoughnessTexture);
	}

	/** @brief Authored feature resources admitted after base surfaces for native integration. */
	inline uint32_t GpuSpecializedTextureRoles(const Recipe& recipe)
	{
		if (recipe.parameters.nativeOpaqueIceReplacement) return 0u;
		const auto active = ActiveOpaquePbrFlags(recipe);
		uint32_t result = 0;
		const auto request = [&](TextureRole role, bool used) {
			if (used && !recipe.textures[static_cast<size_t>(role)].canonicalPath.empty())
				result |= TextureRoleBit(role);
		};
		// Legacy environment masks are independent optical evidence, not base color validity.
		request(TextureRole::Rmaos, recipe.parameters.legacyComplexMask);
		request(TextureRole::Displacement, SupportsOpaqueParallax(recipe) ||
			(active & uint32_t(PBRFlags::InterlayerParallax)) != 0 ||
			((active & uint32_t(PBRFlags::Fuzz)) != 0 && recipe.parameters.fuzzRoughnessTexture));
		request(TextureRole::Features0, recipe.parameters.legacy.multilayerDeclared || (active & (uint32_t(PBRFlags::Subsurface) | uint32_t(PBRFlags::TwoLayer))) != 0);
		request(TextureRole::Features1, (active & (uint32_t(PBRFlags::Fuzz) | uint32_t(PBRFlags::TwoLayer))) != 0);
		return result;
	}

	/** @brief Independent authored role evidence, distinct from descriptor residency. */
	inline uint32_t GpuAuthoredTextureRoles(const Recipe& recipe)
	{
		uint32_t roles = 0;
		for (size_t i = 0; i < recipe.textures.size(); ++i)
			if (!recipe.textures[i].canonicalPath.empty()) roles |= 1u << i;
		return roles;
	}

	/** @brief V2 feature-map demand does not select a single legacy lobe permutation.
	 * Keep the existing base-first admission and descriptor budget.
	 */
	inline uint32_t GpuIndependentSpecializedTextureRoles(const Recipe& recipe)
	{
		if (recipe.parameters.nativeOpaqueIceReplacement) return 0u;
		const auto authored = recipe.parameters.pbrFlags;
		uint32_t result = GpuSpecializedTextureRoles(recipe);
		const auto roles = GpuAuthoredTextureRoles(recipe);
		if (authored & (uint32_t(PBRFlags::Subsurface) | uint32_t(PBRFlags::TwoLayer) |
			uint32_t(PBRFlags::ThinSurface) | uint32_t(PBRFlags::Foliage)))
			result |= roles & TextureRoleBit(TextureRole::Features0);
		if (authored & (uint32_t(PBRFlags::TwoLayer) | uint32_t(PBRFlags::Fuzz) | uint32_t(PBRFlags::CoatNormal)))
			result |= roles & TextureRoleBit(TextureRole::Features1);
		if ((authored & uint32_t(PBRFlags::InterlayerParallax)) ||
			((authored & uint32_t(PBRFlags::Fuzz)) && recipe.parameters.fuzzRoughnessTexture))
			result |= roles & TextureRoleBit(TextureRole::Displacement);
		return result;
	}
	inline bool GpuIndependentAcceptsRedOnlyTexture(const Recipe& recipe, TextureRole role)
	{
		return GpuAcceptsRedOnlyTexture(recipe, role) &&
			!((recipe.parameters.pbrFlags & uint32_t(PBRFlags::Fuzz)) && recipe.parameters.fuzzRoughnessTexture);
	}

	/** @brief Requires only the texture roles sampled by the current opaque SM6.5 evaluator. */
	inline uint32_t GpuRequestedTextureRoles(const Recipe& a_recipe)
	{
		uint32_t result = kGpuRequiredTextureRoles;
		for (size_t role = 0; role <= static_cast<size_t>(TextureRole::Emission); ++role)
			if (!a_recipe.textures[role].canonicalPath.empty())
				result |= 1u << role;
		if (SupportsOpaqueClearcoat(a_recipe) &&
			!a_recipe.textures[static_cast<size_t>(TextureRole::Features0)].canonicalPath.empty())
			result |= 1u << static_cast<size_t>(TextureRole::Features0);
		if (SupportsOpaqueParallax(a_recipe) &&
			!a_recipe.textures[static_cast<size_t>(TextureRole::Displacement)].canonicalPath.empty())
			result |= 1u << static_cast<size_t>(TextureRole::Displacement);
		return result;
	}

	/** @brief Geometry-independent SM6 material record, indexed by stable material identity. */
	struct GpuMaterialRecord
	{
		std::array<std::array<uint32_t, 4>, 4> textures{};
		std::array<std::array<float, 4>, 2> uv{};
		std::array<float, 4> base{};
		std::array<float, 4> coat{};
		std::array<float, 4> surface{};
		std::array<float, 4> projected{};
		std::array<float, 4> coatColor{};
		std::array<float, 4> subsurfaceColor{};
		std::array<float, 4> fuzzColor{};
		std::array<float, 4> thinSurface{};
		std::array<float, 4> glint{};
		std::array<float, 4> projectedGlint{};
		std::array<uint32_t, 4> properties{};
		std::array<uint32_t, 4> identity{};
		std::array<uint32_t, 4> controls{};
	};
	static_assert(sizeof(GpuMaterialRecord) == 304);
	static_assert(offsetof(GpuMaterialRecord, uv) == 64);
	static_assert(offsetof(GpuMaterialRecord, base) == 96);
	static_assert(offsetof(GpuMaterialRecord, coat) == 112);
	static_assert(offsetof(GpuMaterialRecord, surface) == 128);
	static_assert(offsetof(GpuMaterialRecord, projected) == 144);
	static_assert(offsetof(GpuMaterialRecord, coatColor) == 160);
	static_assert(offsetof(GpuMaterialRecord, subsurfaceColor) == 176);
	static_assert(offsetof(GpuMaterialRecord, fuzzColor) == 192);
	static_assert(offsetof(GpuMaterialRecord, thinSurface) == 208);
	static_assert(offsetof(GpuMaterialRecord, glint) == 224);
	static_assert(offsetof(GpuMaterialRecord, projectedGlint) == 240);
	static_assert(offsetof(GpuMaterialRecord, properties) == 256);
	static_assert(offsetof(GpuMaterialRecord, identity) == 272);
	static_assert(offsetof(GpuMaterialRecord, controls) == 288);

	struct GpuDrawBinding
	{
		std::array<uint32_t, 2> identity{};
		std::array<uint32_t, 2> revision{};
		uint32_t materialIndex = UINT32_MAX;
		uint32_t flags = 0;
	};
	static_assert(sizeof(GpuDrawBinding) == 24);
	static_assert(offsetof(GpuDrawBinding, identity) == 0);
	static_assert(offsetof(GpuDrawBinding, revision) == 8);
	static_assert(offsetof(GpuDrawBinding, materialIndex) == 16);
	static_assert(offsetof(GpuDrawBinding, flags) == 20);

	inline GpuDrawBinding PackGpuDrawBinding(uint64_t a_identity, uint64_t a_revision,
		uint32_t a_materialIndex, uint32_t a_flags)
	{
		return { { uint32_t(a_identity), uint32_t(a_identity >> 32) },
			{ uint32_t(a_revision), uint32_t(a_revision >> 32) }, a_materialIndex, a_flags };
	}

	/** @brief Packs all observed material features without treating unsupported lobes as residency failures. */
	inline GpuMaterialRecord PackGpuMaterialRecord(const Recipe& a_recipe, const GpuTextureLocations& a_locations,
		uint32_t cubeDescriptor = kGpuMissingTexture)
	{
		GpuMaterialRecord result;
		uint32_t residentRoles = 0;
		for (size_t role = 0; role < a_locations.size(); ++role) {
			const auto& location = a_locations[role];
			auto& pair = result.textures[role / 2];
			pair[(role % 2) * 2] = location[0];
			pair[(role % 2) * 2 + 1] = location[1];
			if (location[0] != kGpuMissingTexture)
				residentRoles |= 1u << role;
		}
		result.textures[3][2] = GpuLegacyCubeRequested(a_recipe) ? cubeDescriptor : kGpuMissingTexture;
		if (result.textures[3][2] != kGpuMissingTexture) residentRoles |= kGpuLegacyCubeRole;
		const auto& source = a_recipe.parameters;
		result.uv = source.uvOffsetScale;
		result.base = { source.materialAlpha, source.roughnessScale, source.displacementScale, source.specularLevel };
		result.coat = { source.coatStrength, source.coatRoughness, source.coatSpecularLevel, source.subsurfaceOpacity };
		result.surface = { source.fuzzWeight, source.subsurfaceBalance, source.fuzzRoughness, source.projectedRoughness };
		result.projected = { source.projectedColor[0], source.projectedColor[1], source.projectedColor[2], source.projectedSpecularLevel };
		result.coatColor = { source.coatColor[0], source.coatColor[1], source.coatColor[2], 0 };
		result.subsurfaceColor = { source.subsurfaceColor[0], source.subsurfaceColor[1], source.subsurfaceColor[2], 0 };
		result.fuzzColor = { source.fuzzColor[0], source.fuzzColor[1], source.fuzzColor[2], 0 };
		result.thinSurface = { source.thinSurfaceParameters[0], source.thinSurfaceParameters[1], source.thinSurfaceParameters[2], 0 };
		// These fields have no authored specialized-PBR meaning in legacy records.
		// Their interpretation is explicitly discriminated by controls.y below.
		if(source.legacyMaterial) {
			if(source.legacy.specular) {
				const auto& v=*source.legacy.specular;
				result.coatColor={v[0],v[1],v[2],v[3]};
				result.fuzzColor[1]=v[4];
			}
			if(source.legacy.environmentScale) {
				result.fuzzColor[0]=*source.legacy.environmentScale;
				result.fuzzColor[2]=source.legacy.environmentUsesMask?1.0f:0.0f;
			}
			if(source.legacy.multilayer) result.subsurfaceColor=*source.legacy.multilayer;
		}
		result.glint = { source.glint.screenScale, source.glint.microfacetDensity, source.glint.roughness, source.glint.randomness };
		result.projectedGlint = { source.projectedGlint.screenScale, source.projectedGlint.microfacetDensity, source.projectedGlint.roughness, source.projectedGlint.randomness };
		result.properties = { source.pbrFlags, source.nifThinSurfaceFlags, source.clampMode, a_recipe.issues };
		result.identity = { uint32_t(a_recipe.identity), uint32_t(a_recipe.identity >> 32),
			uint32_t(a_recipe.revision), uint32_t(a_recipe.revision >> 32) };
		result.controls = { residentRoles,
			(source.glint.enabled ? 1u : 0u) | (source.projectedGlint.enabled ? 2u : 0u) |
			(source.fuzzRoughnessTexture ? 4u : 0u) |
			(source.legacyComplexMask && ActiveOpaquePbrFlags(a_recipe) == 0u ? kGpuLegacyComplexMask : 0u) |
			(source.legacyMaterial ? kGpuLegacyMaterial : 0u) |
			(source.legacyHeightAlpha ? kGpuLegacyHeightAlpha : 0u) |
			(source.legacyMaterial && source.legacy.specular ? kGpuLegacySpecularEvidence : 0u) |
			(source.legacyMaterial && source.legacy.environmentScale ? kGpuLegacyEnvironmentEvidence : 0u) |
			(source.legacyMaterial && source.legacy.multilayerDeclared ? kGpuLegacyMultilayer : 0u) |
			(source.legacyMaterial && source.legacy.multilayer ? kGpuLegacyLayerEvidence : 0u) |
			(source.nativeMeshVariationEligible ? kGpuMeshVariationEligible : 0u) |
			((GpuAuthoredTextureRoles(a_recipe) << kGpuAuthoredRoleShift) & kGpuAuthoredRoleMask) |
			(source.textureSetParametersResolved ? kGpuResolvedParameters : 0u) |
			((source.nativeIceProfile <= 5u ? source.nativeIceProfile : 0u) << kGpuIceProfileShift) |
			(source.nativeOpaqueIceReplacement ? kGpuOpaqueIceReplacement : 0u) |
			(source.nativeStationaryIceCoordinates ? kGpuStationaryIceCoordinates : 0u) |
			(source.nativeSecondaryIceReplacement ? kGpuSecondaryIceReplacement : 0u) |
			(source.legacyMaterial && source.legacy.environmentDeclared ? kGpuLegacyEnvironmentDeclared : 0u) |
			(source.legacyMaterial && source.legacy.eyeMaterial ? kGpuLegacyEye : 0u),
			uint32_t(source.kind), ActiveOpaquePbrFlags(a_recipe) };
		return result;
	}
}
