#pragma once
#include <array>
#include <cstddef>
#include <cstdint>

namespace NativePBR
{
	// Representative probe's original FP32 StructuredBuffer element, NOT
	// the packed screen publication or the shader's local evaluation state.
	struct RepresentativeMaterialSample
	{
		std::array<float,4> color, normal, f0, emission;
	};
	static_assert(sizeof(RepresentativeMaterialSample)==64);
	static_assert(offsetof(RepresentativeMaterialSample,color)==0);
	static_assert(offsetof(RepresentativeMaterialSample,normal)==16);
	static_assert(offsetof(RepresentativeMaterialSample,f0)==32);
	static_assert(offsetof(RepresentativeMaterialSample,emission)==48);
	inline constexpr uint32_t kRepresentativeSampleStride=64;
	inline constexpr uint32_t kPackedScreenSampleStride=32;
}
