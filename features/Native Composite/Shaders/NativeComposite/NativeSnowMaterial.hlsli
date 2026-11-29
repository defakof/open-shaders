#ifndef NATIVE_SNOW_MATERIAL_HLSLI
#define NATIVE_SNOW_MATERIAL_HLSLI

// Pure DX12/HLSL6 material evaluation. Coverage is supplied by the caller,
// never derived from noise, a material permutation, or the surface slope.
// Coordinates and footprint must be in the same stable material space.
// No resource declarations, texture samples, frame seeds or ray queries.

static const float NativeSnowIOR = 1.31;
static const float NativeSnowF0 = ((NativeSnowIOR-1.0)/(NativeSnowIOR+1.0)) *
                                  ((NativeSnowIOR-1.0)/(NativeSnowIOR+1.0));
struct NativeSnowNoiseSample
{
    float value;
    float3 gradient;
};

uint NativeSnowHash(uint3 cell)
{
    uint h = cell.x*0x8da6b343u ^ cell.y*0xd8163841u ^ cell.z*0xcb1ab31fu;
    h ^= h >> 16u;
    h *= 0x7feb352du;
    h ^= h >> 15u;
    h *= 0x846ca68bu;
    return h ^ (h >> 16u);
}

float NativeSnowLattice(int3 cell)
{
    return float(NativeSnowHash(asuint(cell)) >> 8u) * (1.0/16777216.0);
}

// Quintic interpolated value noise and its analytic gradient in lattice space.
// The derivative is continuous across lattice boundaries.
NativeSnowNoiseSample NativeSnowValueGradient(float3 p)
{
    NativeSnowNoiseSample s = (NativeSnowNoiseSample)0;
    float3 floorP = floor(p);
    int3 i = int3(floorP);
    float3 f = p-floorP;
    float3 u = f*f*f*(f*(f*6.0-15.0)+10.0);
    float3 du = 30.0*f*f*(f-1.0)*(f-1.0);
    float a = NativeSnowLattice(i);
    float b = NativeSnowLattice(i+int3(1,0,0));
    float c = NativeSnowLattice(i+int3(0,1,0));
    float d = NativeSnowLattice(i+int3(1,1,0));
    float e = NativeSnowLattice(i+int3(0,0,1));
    float g = NativeSnowLattice(i+int3(1,0,1));
    float h = NativeSnowLattice(i+int3(0,1,1));
    float j = NativeSnowLattice(i+int3(1,1,1));
    float x00 = lerp(a,b,u.x), x10 = lerp(c,d,u.x);
    float x01 = lerp(e,g,u.x), x11 = lerp(h,j,u.x);
    float y0 = lerp(x00,x10,u.y), y1 = lerp(x01,x11,u.y);
    s.value = lerp(y0,y1,u.z)*2.0-1.0;
    s.gradient = 2.0*du*float3(
        lerp(lerp(b-a,d-c,u.y),lerp(g-e,j-h,u.y),u.z),
        lerp(x10-x00,x11-x01,u.z),y1-y0);
    return s;
}

float NativeSnowOctaveWeight(float footprint,float frequency)
{
    // Fade before the Nyquist limit. No temporal history is required.
    return 1.0-smoothstep(0.25,0.5,footprint*frequency);
}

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
    if (!all(isfinite(geometricNormal)) || !all(isfinite(linearTint))) return false;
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
            w *= 1.0-smoothstep(131072.0,262144.0,max(abs(p.x),max(abs(p.y),abs(p.z))));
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
    float3 tangentGradient=gradient-n*dot(n,gradient);
    float3 bumped=n-0.15*tangentGradient;
    float bumped2=dot(bumped,bumped);
    if (all(isfinite(bumped)) && isfinite(bumped2) && bumped2>1e-8)
        snow.normal=bumped*rsqrt(bumped2);
    snow.diffuseReflectance=saturate((0.88+0.035*variation)*max(linearTint,0.0));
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
