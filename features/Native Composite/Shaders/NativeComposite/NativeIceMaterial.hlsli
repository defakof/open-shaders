#ifndef NATIVE_ICE_MATERIAL_HLSLI
#define NATIVE_ICE_MATERIAL_HLSLI
#include "NativeSnowMaterial.hlsli"
// Explicit TXST recipe values. 0 unknown, 1 explicitly non-ice.
static const uint NativeIceClear=2u, NativeIceGlacial=3u, NativeIceFrosted=4u, NativeIceFractured=5u;
struct NativeIceSurface
{
    float3 diffuseReflectance;
    float3 normal;
    float roughness;
    float3 absorptionTransmission; // virtual internal attenuation, NOT scene transmission
    float opticalDepth;
    float fracture;
    float cloudiness;
};
float3 NativeIceAbsorption(float opticalDepth)
{
    // Artistic inverse-Skyrim-unit coefficients, not measured spectral data.
    return exp(-float3(0.065,0.024,0.009)*max(opticalDepth,0.0));
}
bool NativeEvaluateIceSurface(uint profile,float3 position,float3 geometricNormal,float footprint,out NativeIceSurface ice)
{
    ice=(NativeIceSurface)0;
    float n2=dot(geometricNormal,geometricNormal);
    if(profile<NativeIceClear || profile>NativeIceFractured ||
       !all(isfinite(geometricNormal)) || !isfinite(n2) || n2<=1e-8) return false;
    float3 n=geometricNormal*rsqrt(n2);
    ice.normal=n;
    bool glacier=profile==NativeIceGlacial, frost=profile==NativeIceFrosted;
    float roughness=frost?0.76:(glacier?0.34:(profile==NativeIceFractured?0.23:0.12));
    float cloud=glacier?0.48:(frost?0.78:0.12);
    float depth=glacier?24.0:(frost?2.0:8.0);
    float crack=0.08;
    float3 gradient=0.0;
    if(all(isfinite(position)) && isfinite(footprint) && footprint>0.0) {
        float3 p=position/32.0;
        float w=NativeSnowOctaveWeight(footprint,1.0/32.0)*NativeProceduralPrecision(p);
        if(w>0.0) {
            NativeSnowNoiseSample s=NativeSnowValueGradient(p);
            cloud+=0.20*s.value*w;
            gradient+=0.15*s.gradient*w;
        }
        // Anisotropic field for internal striations. Not a surface bump.
        if(glacier) {
            float3 q=position*float3(1.0/32.0,1.0/32.0,1.0/4.0);
            float sw=NativeSnowOctaveWeight(footprint,0.25)*NativeProceduralPrecision(q);
            if(sw>0.0) cloud+=0.16*NativeSnowValueGradient(q).value*sw;
        }
        // Bounded zero-contour fracture approximation, smoothly converging
        // to an average response when unresolved. No geometric cracks.
        float3 r=position/8.0;
        float fw=(1.0-smoothstep(0.03,0.12,footprint/8.0))*NativeProceduralPrecision(r);
        if(fw>0.0) {
            NativeSnowNoiseSample f=NativeSnowValueGradient(r);
            float width=0.055+0.10*saturate(footprint/8.0);
            float v=abs(f.value);
            float ridge=1.0-smoothstep(0.015,width,v);
            crack=lerp(crack,ridge,fw);
            float t=saturate((v-0.015)/max(width-0.015,1e-5));
            float slope=-6.0*t*(1.0-t)/max(width-0.015,1e-5);
            gradient+=0.015*fw*slope*sign(f.value)*f.gradient;
        }
        if(frost) {
            NativeSnowSurface snow;
            if(NativeEvaluateSnowSurface(1.0,position,n,footprint,1.0.xxx,true,snow))
                n=snow.normal;
        }
    }
    ice.fracture=saturate(crack);
    ice.cloudiness=saturate(cloud);
    ice.opticalDepth=depth;
    ice.absorptionTransmission=NativeIceAbsorption(depth);
    float scattering=saturate(ice.cloudiness+0.30*ice.fracture);
    // Opaque internal-scattering approximation: diffuse reflectance is
    // bounded and absorption colors returned energy. No through-scene radiance.
    ice.diffuseReflectance=saturate(ice.absorptionTransmission*scattering*0.75);
    ice.roughness=clamp(roughness+0.18*ice.fracture,0.045,1.0);
    ice.normal=NativeProceduralNormal(n,gradient,0.18);
    float3 original=geometricNormal*rsqrt(n2);
    if(dot(ice.normal,original)<=0.0) ice.normal=original;
    return true;
}
#endif
