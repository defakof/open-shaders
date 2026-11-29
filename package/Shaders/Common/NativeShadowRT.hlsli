#ifndef NATIVE_SHADOW_RT_HLSLI
#define NATIVE_SHADOW_RT_HLSLI
#include "NativeShadowOffload.hlsli"

#ifdef __cplusplus
namespace DX12Native
{
#	define RT_CONST inline constexpr
#	define RT_FUNC inline constexpr
#else
#	define RT_CONST static const
#	define RT_FUNC
#endif

	RT_CONST uint kShadowQualityQuality = 1u;
	RT_CONST uint kShadowQualityPerformance = 3u;
	RT_CONST uint kShadowQualityOffloading = 2u;
	// Full Native IDs are independent of the legacy RT shadow shader variants.
	RT_CONST uint kNativeQualityMedium = kShadowQualityQuality;
	RT_CONST uint kNativeQualityRaw = 4u;
	RT_CONST uint kNativeQualityQuality = 5u;
	RT_CONST uint kNativeQualityPerformance = 6u;
	RT_CONST float kRayTracedReach = 1.25f;
	RT_CONST float kRayTracedFade = 0.36f;
	RT_CONST float kRayTracedBlend = 0.55f;
	RT_CONST uint kShadowVariantCount = 3u;
	RT_CONST uint kMaxLightVisibilitySlots = 64u;
	RT_CONST uint kShadowTracePipelineCount = kShadowVariantCount + 2u;

	RT_FUNC uint SanitizeRTQuality(uint quality)
	{
		return quality == kShadowQualityPerformance ? kShadowQualityPerformance : kShadowQualityQuality;
	}
	RT_FUNC uint SanitizeNativeQuality(uint quality)
	{
		if (quality == kNativeQualityRaw || quality == kNativeQualityQuality) return quality;
		if (quality == kShadowQualityPerformance || quality == kNativeQualityPerformance) return kNativeQualityPerformance;
		return kNativeQualityMedium;
	}
	RT_FUNC bool NativeFullResolution(uint quality)
	{
		return quality == kNativeQualityRaw || quality == kNativeQualityQuality;
	}
	RT_FUNC bool ShadowPerformanceSampling(uint quality)
	{
		return quality == kShadowQualityPerformance || quality == kNativeQualityPerformance;
	}
	RT_FUNC bool NativeSpatialEnabled(uint quality) { return !NativeFullResolution(quality); }
	RT_FUNC bool NativeTemporalEnabled(uint quality) { return quality != kNativeQualityRaw; }
	RT_FUNC bool NativeSinglePreviousFrame(uint quality) { return quality == kNativeQualityQuality; }
	RT_FUNC bool NativeCheckerboard(uint quality) { return quality != kShadowQualityOffloading && !NativeFullResolution(quality); }
	RT_FUNC uint ShadowVariant(uint quality)
	{
		return quality == kShadowQualityOffloading ? 0u : (quality == kShadowQualityPerformance ? 2u : 1u);
	}
	RT_FUNC uint ShadowTraceVariant(uint quality, bool captureSlices)
	{
		return ShadowVariant(quality) + (captureSlices && quality != kShadowQualityOffloading ? kShadowVariantCount - 1u : 0u);
	}
	RT_FUNC uint ShadowVisibilityCount(uint lightCount, bool captureSlices)
	{
		return !captureSlices ? 0u : (lightCount < kMaxLightVisibilitySlots ? lightCount : kMaxLightVisibilitySlots);
	}
	RT_FUNC uint ShadowVisibilityCapacity(uint count)
	{
		// WrappedResource selects an array view only for more than one slice.
		return count == 1u ? 2u : count;
	}
	RT_FUNC uint ShadowScale(uint quality)
	{
		return quality == kShadowQualityQuality || NativeFullResolution(quality) ? 1u : 2u;
	}
	RT_FUNC uint ShadowLogicalExtent(uint extent, uint quality)
	{
		return extent / ShadowScale(quality) + (extent % ShadowScale(quality) != 0u ? 1u : 0u);
	}
	RT_FUNC uint ShadowPhysicalWidth(uint logicalWidth, uint quality)
	{
		return NativeCheckerboard(quality) ? NativeShadowOffloadExtent(logicalWidth) : logicalWidth;
	}
	RT_FUNC uint ShadowLogicalX(uint packedX, uint y, uint phase)
	{
		return 2u * packedX + ((y ^ phase) & 1u);
	}
	RT_FUNC uint ShadowRenderCoordinate(uint logical, uint extent, uint quality)
	{
		const uint scale = ShadowScale(quality);
		const uint pixel = logical * scale + scale / 2u;
		return pixel < extent ? pixel : extent - 1u;
	}
	RT_FUNC bool ShadowIsSampled(uint x, uint y, uint width, uint height, uint quality, uint frame)
	{
		if (x >= width || y >= height || quality == kShadowQualityOffloading) return false;
		if (NativeFullResolution(quality)) return true;
		const uint scale = ShadowScale(quality);
		const uint lx = x / scale, ly = y / scale;
		return ((lx ^ ly ^ frame) & 1u) == 0u &&
			ShadowRenderCoordinate(lx, width, quality) == x &&
			ShadowRenderCoordinate(ly, height, quality) == y;
	}
	RT_FUNC uint ShadowTemporalFrames(uint quality)
	{
		return quality == kShadowQualityPerformance ? 4u : (quality == kShadowQualityOffloading || quality == kNativeQualityRaw ? 1u : 2u);
	}
	RT_FUNC uint ShadowReconstructionRadius(uint quality)
	{
		return NativeFullResolution(quality) ? 0u : (quality == kShadowQualityPerformance ? 2u : 1u);
	}
	RT_FUNC bool ShadowFilterDirectSamples(uint quality)
	{
		return quality == kShadowQualityPerformance;
	}
	RT_FUNC bool ShadowClampHistory(uint quality)
	{
		return quality == kShadowQualityPerformance;
	}
	RT_FUNC float ShadowEmitterMultiplier(uint quality)
	{
		return quality == kShadowQualityOffloading ? kOffloadingEmitterMultiplier :
		                                             (ShadowPerformanceSampling(quality) ? 0.15f : 0.65f);
	}
#ifdef __cplusplus
	// Compile-time contract checks shared with production shader policy.
	static_assert(SanitizeNativeQuality(1u) == kNativeQualityMedium);
	static_assert(SanitizeNativeQuality(3u) == kNativeQualityPerformance);
	static_assert(SanitizeNativeQuality(4u) == kNativeQualityRaw);
	static_assert(SanitizeNativeQuality(5u) == kNativeQualityQuality);
	static_assert(SanitizeNativeQuality(6u) == kNativeQualityPerformance);
	static_assert(!NativeSpatialEnabled(kNativeQualityRaw) && !NativeTemporalEnabled(kNativeQualityRaw));
	static_assert(!NativeSpatialEnabled(kNativeQualityQuality) && NativeSinglePreviousFrame(kNativeQualityQuality));
	static_assert(ShadowPhysicalWidth(ShadowLogicalExtent(1919u, kNativeQualityRaw), kNativeQualityRaw) == 1919u);
	static_assert(ShadowPhysicalWidth(ShadowLogicalExtent(1919u, kNativeQualityQuality), kNativeQualityQuality) == 1919u);
	static_assert(ShadowPhysicalWidth(ShadowLogicalExtent(1919u, kNativeQualityMedium), kNativeQualityMedium) == 960u);
	static_assert(ShadowPhysicalWidth(ShadowLogicalExtent(1919u, kNativeQualityPerformance), kNativeQualityPerformance) == 480u);
	static_assert(ShadowLogicalExtent(1079u, kNativeQualityPerformance) == 540u);
	static_assert(ShadowIsSampled(1918u, 1078u, 1919u, 1079u, kNativeQualityRaw, 0u));
	static_assert(ShadowIsSampled(1918u, 1078u, 1919u, 1079u, kNativeQualityQuality, 1u));
	static_assert(ShadowReconstructionRadius(kNativeQualityPerformance) == ShadowReconstructionRadius(kNativeQualityMedium));
	static_assert(ShadowTemporalFrames(kNativeQualityPerformance) == ShadowTemporalFrames(kNativeQualityMedium));
	static_assert(ShadowFilterDirectSamples(kNativeQualityPerformance) == ShadowFilterDirectSamples(kNativeQualityMedium));
	static_assert(ShadowClampHistory(kNativeQualityPerformance) == ShadowClampHistory(kNativeQualityMedium));
	static_assert(ShadowEmitterMultiplier(kNativeQualityPerformance) == ShadowEmitterMultiplier(kShadowQualityPerformance));
	static_assert(ShadowTemporalFrames(kShadowQualityPerformance) == 4u && ShadowReconstructionRadius(kShadowQualityPerformance) == 2u);
}
#endif
#undef RT_CONST
#undef RT_FUNC
#endif
