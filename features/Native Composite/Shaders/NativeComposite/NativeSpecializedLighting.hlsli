#ifndef NATIVE_SPECIALIZED_LIGHTING_HLSLI
#define NATIVE_SPECIALIZED_LIGHTING_HLSLI
#include "NativeSpecializedMaterial.hlsli"
#include "NativeSurface.hlsli"
#include "Common/PBRMath.hlsli"

// Decoded independently addressable properties, not a multiplexed v1 sample.
struct NativeSpecializedLighting {
    uint present, valid, flags;
    float3 coatColor, coatNormal, sssColor, thinNormal, transmissionColor, fuzzColor, tangent, eyeNormal;
    float coatStrength, coatRoughness, coatF0, opacity, balance, frontWeight, backWeight, backRoughness;
    float2 specularControls;
    float transmissionThickness, fuzzStrength, fuzzRoughness, anisotropy;
    float4 interlayer, glint;
};
bool NativeLobeAvailable(NativeSpecializedLighting s,uint bit) { return (s.present&s.valid&bit)==bit; }
bool NativeLobeAbsent(NativeSpecializedLighting s,uint bit) { return (s.valid&~s.present&bit)==bit; }
NativeSpecializedLighting DecodeSpecializedLighting(NativeSpecializedEvaluation e,float3 normal)
{
    NativeSpecializedLighting s=(NativeSpecializedLighting)0;
    // Neutral inputs do not certify absent or available properties.
    s.coatNormal=s.thinNormal=s.eyeNormal=normal;
    s.opacity=1.0; s.specularControls=1.0; s.backRoughness=1.0;
    s.present=e.present; s.valid=e.valid;
    NativeSpecializedPayload p=e.payload;
    if(NativeLobeAvailable(s,SpecializedCoat)) {
        s.coatStrength=saturate(NativeSpecializedUnpackHalf2(p.coatColorStrength.y).y);
        float2 rf=NativeSpecializedUnpackHalf2(p.coatNormalRoughnessF0.y);
        s.coatRoughness=clamp(rf.x,0.045,1.0); s.coatF0=saturate(rf.y);
    }
    if(NativeLobeAvailable(s,SpecializedColoredCoat)) {
        s.coatColor=float3(NativeSpecializedUnpackHalf2(p.coatColorStrength.x),NativeSpecializedUnpackHalf2(p.coatColorStrength.y).x);
    }
    if(NativeLobeAvailable(s,SpecializedCoatNormal)) s.coatNormal=NativeSpecializedUnpackOct(p.coatNormalRoughnessF0.x);
    if(NativeLobeAvailable(s,SpecializedInterlayer)) s.interlayer=float4(NativeSpecializedUnpackHalf2(p.interlayer.x),NativeSpecializedUnpackHalf2(p.interlayer.y));
    else if((s.present&SpecializedInterlayer)!=0u && (p.flags&SpecializedInterlayerRefractionFlag)!=0u && NativeLobeAvailable(s,SpecializedCoatNormal)) {
        s.interlayer.x=NativeSpecializedUnpackHalf2(p.interlayer.x).x;
        if(isfinite(s.interlayer.x)&&s.interlayer.x>=1.0) s.flags|=SpecializedInterlayerRefractionFlag;
    }
    if(NativeLobeAvailable(s,SpecializedSSS)) {
        float2 bo=NativeSpecializedUnpackHalf2(p.subsurface.y);
        s.sssColor=float3(NativeSpecializedUnpackHalf2(p.subsurface.x),bo.x); s.opacity=saturate(bo.y);
    }
    if(NativeLobeAvailable(s,SpecializedThin)) {
        s.thinNormal=NativeSpecializedUnpackOct(p.thinSurface.x);
        s.balance=saturate(NativeSpecializedUnpackHalf2(p.thinSurface.y).x);
        s.flags|=p.flags&SpecializedFoliageFlag;
    }
    if(NativeLobeAvailable(s,SpecializedFront)) s.frontWeight=saturate(NativeSpecializedUnpackHalf2(p.thinSurface.y).y);
    if(NativeLobeAvailable(s,SpecializedBack)) {
        float2 bw=NativeSpecializedUnpackHalf2(p.thinSurface.z); s.backWeight=saturate(bw.x); s.backRoughness=max(bw.y,0.0);
    }
    if(NativeLobeAvailable(s,SpecializedSpecularControls)) s.specularControls=saturate(NativeSpecializedUnpackHalf2(p.thinSurface.w));
    if(NativeLobeAvailable(s,SpecializedTransmission)) {
        float2 bt=NativeSpecializedUnpackHalf2(p.transmission.y);
        s.transmissionColor=float3(NativeSpecializedUnpackHalf2(p.transmission.x),bt.x); s.transmissionThickness=max(bt.y,0.0);
    }
    if(NativeLobeAvailable(s,SpecializedFuzz)) {
        float2 bs=NativeSpecializedUnpackHalf2(p.fuzz.y);
        s.fuzzColor=float3(NativeSpecializedUnpackHalf2(p.fuzz.x),bs.x); s.fuzzStrength=saturate(bs.y);
        s.fuzzRoughness=NativeSpecializedUnpackHalf2(p.fuzzRoughnessAnisotropyTangent.x).x;
    }
    if(NativeLobeAvailable(s,SpecializedAnisotropy)) s.anisotropy=clamp(NativeSpecializedUnpackHalf2(p.fuzzRoughnessAnisotropyTangent.x).y,-1.0,1.0);
    if(NativeLobeAvailable(s,SpecializedTangent)) {
        s.tangent=NativeSpecializedUnpackOct(p.fuzzRoughnessAnisotropyTangent.y);
        s.flags|=p.flags&SpecializedNegativeHandednessFlag;
    }
    if(NativeLobeAvailable(s,SpecializedGlint)) s.glint=p.glint;
    if(NativeLobeAvailable(s,SpecializedEyeNormal)) s.eyeNormal=NativeSpecializedUnpackOct(p.eyeNormal);
    return s;
}
// Screen consumers and ray hits share precisely the same property decoder.
NativeSpecializedLighting ReadSpecializedLighting(ByteAddressBuffer directory, ByteAddressBuffer pool,
    uint pixelOrdinal, uint capacity, uint enabled, float3 normal)
{
    NativeSpecializedEvaluation e=(NativeSpecializedEvaluation)0;
    if(enabled!=0u) {
        NativeSpecializedDirectory d=NativeSpecializedReadDirectory(directory,pixelOrdinal,capacity);
        e.present=d.present; e.valid=d.valid;
        if(d.ordinal!=NativeSpecializedNoRecord) {
            uint o=d.ordinal*NativeSpecializedPayloadStride;
            e.payload.coatColorStrength=pool.Load2(o);
            e.payload.coatNormalRoughnessF0=pool.Load2(o+8u);
            e.payload.interlayer=pool.Load2(o+16u);
            e.payload.subsurface=pool.Load2(o+24u);
            e.payload.thinSurface=pool.Load4(o+32u);
            e.payload.transmission=pool.Load2(o+48u);
            e.payload.fuzz=pool.Load2(o+56u);
            e.payload.fuzzRoughnessAnisotropyTangent=pool.Load2(o+64u);
            e.payload.glint=asfloat(pool.Load4(o+72u));
            e.payload.eyeNormal=pool.Load(o+88u);
            e.payload.flags=pool.Load(o+92u);
        } else e.valid &= ~e.present;
    }
    return DecodeSpecializedLighting(e,normal);
}
bool NativeSpecializedTransmissionValid(NativeSpecializedLighting s)
{
    // A supported partial transmission signal is independently useful.
    uint mask=SpecializedSSS|SpecializedFront|SpecializedBack|SpecializedTransmission;
    return NativeLobeAvailable(s,SpecializedSSS) ||
        (NativeLobeAvailable(s,SpecializedThin) && (s.present&s.valid&(SpecializedFront|SpecializedBack))!=0u) ||
        NativeLobeAbsent(s,mask);
}
float3 NativeSpecializedBaseDirection(float3 direction,NativeSpecializedLighting s)
{
    return NativeLobeAvailable(s,SpecializedCoatNormal) &&
        (NativeLobeAvailable(s,SpecializedInterlayer) || (s.flags&SpecializedInterlayerRefractionFlag)!=0u) && s.interlayer.x>0.0 ?
        NativeRefractDirection(direction,s.coatNormal,min(1.0,rcp(s.interlayer.x))) : direction;
}
PBR::FuzzLayer ResolveSpecializedFuzz(NativeSpecializedLighting s,float roughness,float3 n,float3 view,bool cacheLTC)
{
    PBR::FuzzLayer fuzz=(PBR::FuzzLayer)0;
    fuzz.specularThroughput=1.0;
    if(NativeLobeAvailable(s,SpecializedFuzz)) {
        fuzz.roughness=clamp(s.fuzzRoughness>=0.0?s.fuzzRoughness:roughness,0.01,1.0);
        fuzz.weight=s.fuzzStrength; fuzz.color=saturate(s.fuzzColor);
        float3 face=PBR::GetThinSurfaceNormal(n,view);
        float ndv=clamp(dot(face,view),1e-4,1.0);
        fuzz.weightedAlbedo=saturate(fuzz.weight*PBR::FuzzDirectionalAlbedo(ndv,fuzz.roughness));
        fuzz.specularThroughput=1.0-(s.fuzzRoughness<0.0?fuzz.weight:fuzz.weightedAlbedo);
        if(cacheLTC&&fuzz.weightedAlbedo>0.0) fuzz.ltc=PBR::CreateFuzzLTC(view,face,ndv,fuzz.roughness);
    }
    return fuzz;
}
// Fractions already include the split of the nonopaque share.
float3 NativeSpecializedScatterColor(NativeSpecializedLighting s,float3 albedo)
{
    return NativeLobeAvailable(s,SpecializedTransmission) ? max(s.transmissionColor,0.0) :
        (NativeLobeAvailable(s,SpecializedSSS)?max(s.sssColor,0.0):albedo);
}
float3 NativeSpecializedAnisoNormal(NativeSpecializedLighting s,float3 n,float3 view)
{
    if(!NativeLobeAvailable(s,SpecializedAnisotropy|SpecializedTangent)) return n;
    float3 t=s.tangent-n*dot(s.tangent,n);
    if(dot(t,t)<1e-8) return n;
    t=normalize(t); float3 b=normalize(cross(n,t));
    float3 axis=s.anisotropy>=0.0?b:t;
    float3 candidate=n-axis*dot(axis,view)*abs(s.anisotropy);
    return dot(candidate,candidate)>1e-8?normalize(candidate):n;
}
#endif
