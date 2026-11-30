#ifndef NATIVE_SNOW_MATERIAL_HLSLI
#define NATIVE_SNOW_MATERIAL_HLSLI

// Pure DX12/HLSL6 material evaluation. Coverage is supplied by the caller,
// never derived from noise, a material permutation, or the surface slope.
// Coordinates and footprint must be in the same stable material space.
// No resource declarations, texture samples, frame seeds or ray queries.

static const float NativeSnowIOR = 1.31;
static const float NativeSnowF0 = ((NativeSnowIOR-1.0)/(NativeSnowIOR+1.0)) *
                                  ((NativeSnowIOR-1.0)/(NativeSnowIOR+1.0));
#include "NativeProceduralMaterial.hlsli"
struct NativeSnowSurface
{
    float coverage;
    float3 diffuseReflectance; // linear material domain
    float3 normal;             // same space as the supplied geometric normal
    float roughness;           // perceptual roughness
    float dielectricF0;
    float3 octaveWeights;      // diagnostic; not a GPU ABI extension
};

bool NativeEvaluateSnowSurface(float coverage,float3 stablePosition,
    float3 geometricNormal,float footprint,float3 linearTint,bool fineGrain,
    out NativeSnowSurface snow)
{
    snow = (NativeSnowSurface)0;
    if (!isfinite(coverage) || coverage<0.0 || coverage>1.0) return false;
    snow.coverage = coverage;
    if (coverage==0.0) return true;
    if (!all(isfinite(geometricNormal))) return false;
    float n2 = dot(geometricNormal,geometricNormal);
    if (!isfinite(n2) || n2<=1e-8) return false;
    float3 n = geometricNormal*rsqrt(n2);
    snow.normal = n;
    snow.dielectricF0 = NativeSnowF0;
    float variation = 0.0;
    float3 gradient = 0.0;
    // Initial frequencies are in Skyrim units. Missing footprint or
    // insufficient coordinate precision yields uniform snow, not a guessed
    // coverage value or unstable unfiltered microstructure.
    if (all(isfinite(stablePosition)) && isfinite(footprint) && footprint>0.0) {
        const float3 frequency = float3(1.0/64.0,1.0/8.0,1.0/1.25);
        const float3 colorWeight = float3(0.55,0.30,0.15);
        const float3 bumpWeight = float3(0.10,0.35,0.55);
        [unroll] for (uint k=0u;k<3u;++k) {
            float3 p = stablePosition*frequency[k];
            float w = NativeSnowOctaveWeight(footprint,frequency[k]);
            // Float lattice coordinates must retain a meaningful fraction.
            // Fade out smoothly before that precision is lost.
            w *= NativeProceduralPrecision(p);
            if (k==2u && !fineGrain) w=0.0;
            snow.octaveWeights[k]=w;
            if (w>0.0) {
                NativeSnowNoiseSample s=NativeSnowValueGradient(p);
                variation+=s.value*colorWeight[k]*w;
                // Each octave has a bounded slope, independent of frequency:
                // virtual height amplitude is inversely proportional to it.
                gradient+=s.gradient*bumpWeight[k]*w;
            }
        }
    }
    snow.normal=NativeProceduralNormal(n,gradient,0.15);
    // One native snow reflectance for every authored placement. The legacy
    // tint argument is retained at the existing call boundary, not used as appearance.
    snow.diffuseReflectance=saturate(0.88+0.035*variation).xxx;
    // Avoid sharper unresolved grain lobes. This is a conservative roughness
    // approximation, not a fitted granular scattering model.
    snow.roughness=clamp(0.80+0.04*variation+0.04*(1.0-snow.octaveWeights.z),0.045,1.0);
    return true;
}

// Use after evaluating both complete responses in the same radiometric domain.
// Call separately for diffuse, specular, transmission and emission; opaque snow
// contributes zero transmission and emission. This is not parameter blending.
float3 NativeMixSnowResponse(float3 baseResponse,float3 snowResponse,float coverage)
{
    if (coverage<=0.0) return baseResponse;
    if (coverage>=1.0) return snowResponse;
    return lerp(baseResponse,snowResponse,coverage);
}
#endif
