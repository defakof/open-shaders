#ifndef VOL2_NATIVE_FOG_RADIANCE_HLSLI
#define VOL2_NATIVE_FOG_RADIANCE_HLSLI
#ifdef __cplusplus
#include <cstdint>
namespace DX12Native {
    inline constexpr uint32_t kFogRadianceMagic = 0x564f4c32u;
    inline constexpr uint32_t kFogRadianceHeader = 48u;
    inline constexpr uint32_t kFogRadianceWidth = 1024u;
    inline constexpr uint32_t kFogRadianceRows = 1024u;
    inline constexpr uint32_t kFogRadianceMaxAge = 2u;
    constexpr uint64_t FogRadianceWords(uint32_t x, uint32_t y, uint32_t z) {
        return kFogRadianceHeader + 3ull * x * y * z;
    }
    constexpr bool FogRadianceAgeAccepted(uint32_t frame, uint32_t published) {
        return frame - published <= kFogRadianceMaxAge;
    }
}
#else
static const uint kFogRadianceMagic = 0x564f4c32u;
static const uint kFogRadianceHeader = 48u;
uint3 FogRadianceTexel(uint offset) {
    return uint3(offset & 1023u, (offset >> 10u) & 1023u, offset >> 20u);
}
#endif
#endif
