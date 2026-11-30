#ifndef NATIVE_MATERIAL_SURFACE_HLSLI
#define NATIVE_MATERIAL_SURFACE_HLSLI
#include "NativeSurface.hlsli"
#include "NativeRawRasterSurface.hlsli"
#include "Common/NativeExtendedMaterialMath.hlsli"
#include "NativeIceMaterial.hlsli"
#ifndef NATIVE_PROCEDURAL_ICE
#define NATIVE_PROCEDURAL_ICE 1
#endif
#ifdef NATIVE_SPECIALIZED_V2_PRODUCER
#include "NativeSpecializedMaterial.hlsli"
#define NATIVE_SPECIALIZED_OUT , out NativeSpecializedEvaluation specialized
#define NATIVE_SPECIALIZED_ARG , specialized
#define NATIVE_SPECIALIZED_INIT specialized=(NativeSpecializedEvaluation)0;
#define NATIVE_SPECIALIZED_LOCAL NativeSpecializedEvaluation specialized;
#else
#define NATIVE_SPECIALIZED_OUT
#define NATIVE_SPECIALIZED_ARG
#define NATIVE_SPECIALIZED_INIT
#define NATIVE_SPECIALIZED_LOCAL
#endif
// Local evaluation metadata only; the published material is still 32 bytes.
static const uint ProceduralIceEvaluated=1u, ProceduralIceDetailed=2u,
    ProceduralIceIncompatible=4u, ProceduralSnowMaskMissing=8u, ProceduralSnowEvaluated=16u,
    ProceduralProjectionRecordMissing=32u, ProceduralProjectionClassMismatch=64u,
    ProceduralProjectionEvaluationFailed=128u, ProceduralTerrainOverlayUnavailable=256u;
struct Sample { float4 color; float4 normal; float4 f0; float4 emission;
    uint proceduralFlags; float snowCoverage;
    // Independent authored environment coefficient, never emission.
    // a=1 valid; a=-1 unavailable; a=0 known absent.
    float4 authoredEnvironment;
    float4 waterFilm; // xyz world normal, w roughness; zero disabled, -1 unavailable.
    float wetnessPorosity;
    float2 wetnessContact; // resolved POM contact and coverage weight, not optical thickness.
    float2 wetnessUVOffset; // local displacement for native rain-position reconstruction.
};
float3 SrgbToLinear(float3 v)
{
    v = max(v,0);
    return lerp(v/12.92, pow((v+0.055)/1.055,2.4), v>0.04045);
}
// Material policy bits 8..23 carry the immutable native conversion saturation
// snapshot. Zero is the backwards-compatible identity conversion; otherwise
// decode the UNORM16-minus-one value. No raster color or DX11 CB is consumed.
float3 NativeAuthoredEnvironmentColor(float3 encoded,uint policy)
{
    float3 linearColor=pow(abs(encoded),1.6);
    uint code=(policy>>8u)&65535u;
    if(code!=0u) {
        float saturation=float(code-1u)/65534.0;
        float luminance=dot(linearColor,float3(0.2125,0.7154,0.0721));
        linearColor=lerp(luminance.xxx,linearColor,saturation);
    }
    return linearColor;
}
#if defined(NATIVE_MATERIAL_PROJECTION)
#include "NativeProjection.hlsli"
#endif
// Extended Materials single-layer displacement convention:
// red-channel height, normalized height bound, centered 0.1*scale UV travel,
// Bounded coarse march and contact refinement. Recover UV gradients from the
// committed triangle and adjacent camera rays without extra scene queries.
bool NativeTriangleDifferential(float3 ray, float3 rayOffset, float rayScale,
    float3 e1, float3 e2, out float2 baryOffset, out float3 offset)
{
    baryOffset=0.0;
    offset=0.0;
    if (!all(isfinite(rayOffset)) || dot(rayOffset,rayOffset)<=0.0) return false;
    float3 face=cross(e1,e2);
    float areaSquared=dot(face,face);
    float3 neighbor=ray+rayOffset;
    float denominator=dot(face,neighbor);
    if (!isfinite(areaSquared) || areaSquared<=0.0 || !isfinite(denominator) ||
        abs(denominator)<=1e-6*sqrt(areaSquared)*length(neighbor)) return false;
    // Intersect the adjacent camera ray with the same triangle plane.
    // The raster-depth ray is rescaled to the actual committed hit distance.
    offset=rayScale*(rayOffset-neighbor*(dot(face,rayOffset)/denominator));
    baryOffset=float2(dot(cross(offset,e2),face),dot(cross(e1,offset),face))/areaSquared;
    return all(isfinite(baryOffset)) && all(isfinite(offset));
}
// Extended Materials' object warp fix: preserve height scale and flatten the
// view-ray slope only at bent, grazing surfaces. Use world-space derivatives
// so instance scale does not change the curvature calculation.
float NativeParallaxFlatten(float3 normal,float3 normalX,float3 normalY,float3 positionX,float3 positionY,float3 viewWorld)
{
    return NativeExtendedMaterialMath::ObjectFlatten(normal,normalX,normalY,positionX,positionY,viewWorld);
}
float NativeParallaxMarchMip(uint textureIndex, float2 dx, float2 dy, float viewDistance, bool validGradients, float mipBias, bool complexHeight, out float shadowMip)
{
    uint width,height,layers,levels;
#if defined(NATIVE_CHARACTER_REFLECTION)
    if (textureIndex >= 512u)
        CharacterTextures[NonUniformResourceIndex(textureIndex-512u)].GetDimensions(0u,width,height,layers,levels);
    else
#endif
        Textures[NonUniformResourceIndex(textureIndex)].GetDimensions(0u,width,height,layers,levels);
    float baseMip=NativeExtendedMaterialMath::BaseMip(validGradients?dx:0.0.xx,validGradients?dy:0.0.xx,
        float2(width,height),mipBias,complexHeight);
    // The protected baseline passes its base height mip directly to the march.
    shadowMip=min(baseMip,float(max(levels,1u)-1u));
    return shadowMip;
}
float NativeHeightChannel(float4 value, bool alphaHeight) { return alphaHeight ? value.a : value.r; }
float NativeMeshHeight(uint index,float2 uv,uint mode,float mip,bool alphaHeight,RawRasterSurface raw)
{
    if(!raw.terrainVariation) return NativeHeightChannel(TexLevel(index,uv,mode,mip),alphaHeight);
    float a=NativeHeightChannel(TexLevel(index,uv+raw.terrainOffset1,mode,mip),alphaHeight);
    float b=NativeHeightChannel(TexLevel(index,uv+raw.terrainOffset2,mode,mip),alphaHeight);
    return NativeExtendedMaterialMath::HeightBlend(a,b,raw.terrainTapWeight);
}
#define NATIVE_MESH_MARCH_NAME NativeMeshMarch
#define NATIVE_MESH_MARCH_CONTACT
#define NATIVE_MESH_MARCH_ARGUMENTS uint textureIndex, uint mode, bool alphaHeight, RawRasterSurface raw
#define NATIVE_MESH_MARCH_SAMPLE(UV,MIP) NativeMeshHeight(textureIndex,UV,mode,MIP,alphaHeight,raw)
#include "Common/NativeMeshParallaxMarch.hlsli"
float4 NativeSurfaceGradTex(uint index, float2 uv, uint mode, RawRasterSurface raw, float mipBias)
{
    if (!raw.valid) {
#if defined(NATIVE_SECONDARY_SURFACE)
        return TexLevel(index,uv,mode,max(mipBias,0.0));
#else
        return Tex(index,uv,mode);
#endif
    }
    float bias=exp2(clamp(mipBias,-8.0,8.0));
    float2 dx=raw.dx*bias,dy=raw.dy*bias;
    uint slot=NonUniformResourceIndex(index);
    if (mode==0u) return Textures[slot].SampleGrad(ClampClamp,float3(uv,0),dx,dy);
    if (mode==1u) return Textures[slot].SampleGrad(ClampWrap,float3(uv,0),dx,dy);
    if (mode==2u) return Textures[slot].SampleGrad(WrapClamp,float3(uv,0),dx,dy);
    return Textures[slot].SampleGrad(WrapWrap,float3(uv,0),dx,dy);
}
// The terrain evaluator selects one lattice for all layer/material roles.
// Keep explicit original gradients; hash discontinuities must not affect mip selection.
float4 NativeTerrainBlend(float4 a,float4 b,float weight,float h0,float h1)
{
    float wa=weight*(1.0+0.3*h0),wb=(1.0-weight)*(1.0+0.3*h1);
    return lerp(b,a,wa/max(wa+wb,1e-8));
}
float4 NativeSurfaceTex(uint index, float2 uv, uint mode, RawRasterSurface raw, float mipBias)
{
    if (!raw.terrainVariation) return NativeSurfaceGradTex(index,uv,mode,raw,mipBias);
    float4 a=NativeSurfaceGradTex(index,uv+raw.terrainOffset1,mode,raw,mipBias);
    float4 b=NativeSurfaceGradTex(index,uv+raw.terrainOffset2,mode,raw,mipBias);
    float ha=lerp(dot(a.rgb,float3(0.2126,0.7152,0.0722)),a.a,step(0.001,a.a));
    float hb=lerp(dot(b.rgb,float3(0.2126,0.7152,0.0722)),b.a,step(0.001,b.a));
    return NativeTerrainBlend(a,b,raw.terrainTapWeight,ha,hb);
}
float NativeTerrainHeight(uint index,float2 uv,uint mode,float mip,uint channel,RawRasterSurface raw)
{
    if (!raw.terrainVariation) return TexLevel(index,uv,mode,mip)[channel];
    float4 a=TexLevel(index,uv+raw.terrainOffset1,mode,mip);
    float4 b=TexLevel(index,uv+raw.terrainOffset2,mode,mip);
    return NativeTerrainBlend(a,b,raw.terrainTapWeight,a[channel],b[channel])[channel];
}
// Local-space for static instances; posed world-space for character geometry.
// Triangular row-major lattice: row j contains N-j+1 points.
uint NativeSnowGridIndex(uint n,uint i,uint j)
{
    return j*(2u*n+3u-j)/2u+i;
}
float NativeSnowGridLoad(uint base,uint n,uint i,uint j)
{
    uint index=NativeSnowGridIndex(n,i,j);
    return float((Geometry.Load(base+(index>>2u)*4u)>>((index&3u)*8u))&255u)*(1.0/255.0);
}
bool NativeGeometrySnowCoverage(uint instance,uint primitive,float3 weights,out float coverage)
{
    coverage=0.0;
    uint base=Geometry.Load(instance*32u+28u);
    if(base==0u || primitive>=Geometry.Load(base+4u) || !all(isfinite(weights))) return false;
    uint2 row=Geometry.Load2(base+8u+primitive*8u);
    uint n=row.y;
    if(n==0u) { coverage=float(row.x&255u)*(1.0/255.0); return true; }
    float2 uv=max(weights.yz,0.0);
    uv/=max(1.0,uv.x+uv.y);
    float2 grid=uv*float(n);
    uint2 cell=min(uint2(floor(grid)),n.xx);
    float2 f=saturate(grid-float2(cell));
    uint samples=base+row.x;
    float a=NativeSnowGridLoad(samples,n,cell.x,cell.y);
    if(cell.x+cell.y>=n) { coverage=a; return true; }
    float b=NativeSnowGridLoad(samples,n,cell.x+1u,cell.y);
    float c=NativeSnowGridLoad(samples,n,cell.x,cell.y+1u);
    if(f.x+f.y<=1.0 || cell.x+cell.y+2u>n)
        coverage=saturate(a+(b-a)*f.x+(c-a)*f.y);
    else {
        float d=NativeSnowGridLoad(samples,n,cell.x+1u,cell.y+1u);
        coverage=saturate(d+(c-d)*(1.0-f.x)+(b-d)*(1.0-f.y));
    }
    return true;
}

// The caller must supply the triangle and material from the same publication.
struct NativeMaterialTriangle
{
    float3 positions[3];
    float3 normals[3];
    float2 uv[3];
    float4 colors[3];
    float3 tangents[3];
    float3 bitangents[3];
    bool hasPositions;
    bool hasTangents;
    bool rasterLocal;
    bool hasBakedSnow;
    float bakedSnowCoverage;
};

void ApplyNativeSnowLayer(inout Sample result, NativeSnowSurface snow)
{
    const float snowCoverage = snow.coverage;
    result.proceduralFlags |= ProceduralSnowEvaluated;
    result.snowCoverage = snowCoverage;
    if (snowCoverage >= 1.0)
        result.proceduralFlags &= ~(ProceduralIceEvaluated | ProceduralIceDetailed);
    if (snowCoverage <= 0.0) return;

    if (result.authoredEnvironment.a == 1.0)
        result.authoredEnvironment.rgb *= 1.0 - snowCoverage;
    result.color.rgb = lerp(result.color.rgb, snow.diffuseReflectance, snowCoverage);
    const float3 mixture = lerp(result.normal.xyz, snow.normal, snowCoverage);
    result.normal.xyz = dot(mixture, mixture) > 1e-8 ? normalize(mixture) : snow.normal;
    result.normal.w = lerp(result.normal.w, snow.roughness, snowCoverage);
    result.f0 = lerp(result.f0, float4(snow.dielectricF0.xxx, 0.0), snowCoverage);
    result.emission = lerp(result.emission, float4(0, 0, 0, 1), snowCoverage);
}

Sample EvaluateMaterialTriangle(Binding binding, MaterialRecord material, NativeMaterialTriangle triData, uint instance, float3 weights, float3 rayObject, float3 rayOffsetX, float3 rayOffsetY, float rayScale, float viewDistance, float3x3 worldToObject, float3x3 objectToWorld, uint materialPolicy, bool warpFixEnabled, bool shadowEnabled, float mipBias, uint projectionRow, float3 worldPosition, float projectionNoise, RawRasterSurface raw, out bool rawUsed, out NativeCoatSample coat, out NativeParallaxShadowSample shadow NATIVE_SPECIALIZED_OUT)
{
    NATIVE_SPECIALIZED_INIT
    rawUsed = false;
    coat = (NativeCoatSample)0;
    shadow = (NativeParallaxShadowSample)0;
    Sample result = (Sample)0;
    if (binding.materialIndex == 0xffffffffu ||
        any(material.identity.xy != binding.identity) || any(material.identity.zw != binding.revision)) return result;
    // Immutable opaque replacement recipe. Raster and independently admitted
    // scene opacity evidence are distinct. Neither path needs appearance SRVs.
    if ((material.controls.y&(1u<<27u))!=0u) {
        uint profile=(material.controls.y>>24u)&7u;
        bool stationary=(material.controls.y&(1u<<28u))!=0u;
        bool secondary=(material.controls.y&(1u<<29u))!=0u;
        float3 n=0.0, color=1.0.xxx;
        float footprint=0.0;
        if(triData.rasterLocal) {
            uint lightingTechnique=(raw.pixelDescriptor>>24u)&63u;
            const uint excluded=(1u<<1u)|(1u<<2u)|(1u<<3u)|(1u<<6u)|(1u<<15u)|(1u<<18u)|
                (1u<<19u)|(1u<<20u)|(1u<<21u)|(1u<<23u)|(1u<<30u)|(1u<<31u);
            if(secondary || !raw.valid || !raw.covered || raw.auxiliaryKind!=0u ||
               projectionRow!=0xffffffffu || (raw.pixelDescriptor&excluded)!=0u ||
               (raw.vertexDescriptor&6u)!=0u || (lightingTechnique!=0u && lightingTechnique!=11u)) {
                result.proceduralFlags=ProceduralIceIncompatible;
                return result;
            }
            n=raw.normal;
            color=raw.color.rgb;
            if(stationary) footprint=NativeProceduralFootprint(rayOffsetX,rayOffsetY);
        } else {
            if(!secondary || !stationary || !triData.hasPositions || projectionRow!=0xffffffffu) return result;
            float3 localNormal=0.0;
            color=0.0;
            [unroll] for(uint i=0u;i<3u;++i) {
                localNormal+=weights[i]*triData.normals[i];
                color+=weights[i]*triData.colors[i].rgb;
            }
            n=mul(localNormal,worldToObject);
            float3 e1=triData.positions[1]-triData.positions[0],e2=triData.positions[2]-triData.positions[0];
            float2 bx,by; float3 dx,dy;
            if(NativeTriangleDifferential(rayObject,rayOffsetX,rayScale,e1,e2,bx,dx) &&
               NativeTriangleDifferential(rayObject,rayOffsetY,rayScale,e1,e2,by,dy))
                footprint=NativeProceduralFootprint(mul(objectToWorld,dx),mul(objectToWorld,dy));
        }
        NativeIceSurface ice;
        // Both stationary paths use absolute position in the existing
        // native scene coordinate system. Unsupported motion stays uniform.
        if(!NativeEvaluateIceSurface(profile,stationary?worldPosition:0.0.xxx,n,footprint,ice)) return result;
        float3 tint=(binding.flags&1u)!=0u?SrgbToLinear(color):1.0.xxx;
        float3 local=triData.rasterLocal?ice.normal:mul(ice.normal,objectToWorld);
        if(!all(isfinite(tint)) || !all(isfinite(local)) || dot(local,local)<=1e-8) return result;
        result.color=float4(ice.diffuseReflectance*tint,SurfaceEvaluatedBase);
        result.normal=float4(normalize(local),ice.roughness);
        result.f0=float4(NativeSnowF0.xxx,0.0);
        result.emission=float4(0,0,0,1);
        result.proceduralFlags=ProceduralIceEvaluated |
            ((stationary && footprint>0.0)?ProceduralIceDetailed:0u);
        if (triData.hasBakedSnow) {
            NativeSnowSurface snow;
            if (NativeEvaluateSnowSurface(triData.bakedSnowCoverage, worldPosition, ice.normal, footprint,
                    1.0.xxx, true, snow)) {
                if (!triData.rasterLocal)
                    snow.normal = normalize(mul(snow.normal, objectToWorld));
                ApplyNativeSnowLayer(result, snow);
            }
        }
        rawUsed=triData.rasterLocal;
#ifdef NATIVE_SPECIALIZED_V2_PRODUCER
        NativeSpecializedKnownMissing(specialized,NativeSpecializedKnownBits);
#endif
        return result;
    }
    // Validate all seven role descriptors before any height, coat or base texture
    // sampling. Optional roles may be absent, but never out of range.
    if (material.textures[0].x >= NativeTextureIndexLimit || material.textures[0].z >= NativeTextureIndexLimit)
        return result;
    [unroll] for (uint role=2u; role<7u; ++role) {
        uint descriptor=material.textures[role/2u][(role%2u)*2u];
        if (descriptor!=0xffffffffu && descriptor>=NativeTextureIndexLimit) return result;
    }
    if (!all(isfinite(material.base)) || !all(isfinite(material.uv[0]))) return result;
    float3 n = 0, t = 0, b = 0, color = 0;
    float vertexAlpha=0.0;
    float2 uv = 0;
    float2 triangleUV[3];
    float3 triangleNormal[3];
    [unroll] for (uint i = 0; i < 3u; ++i) {
        triangleNormal[i]=triData.normals[i];
        n += weights[i]*triangleNormal[i];
        triangleUV[i]=triData.uv[i];
        uv += weights[i]*triangleUV[i];
        color += weights[i]*triData.colors[i].rgb;
        vertexAlpha += weights[i]*triData.colors[i].a;
        if (triData.hasTangents) {
            t += weights[i]*triData.tangents[i];
            b += weights[i]*triData.bitangents[i];
        }
    }
    uv = uv*material.uv[0].zw+material.uv[0].xy;
    // Native material UV transforms remain authoritative. Do not admit a raster
    // input with incompatible coordinates or an object-space normal layout.
    // ABI v6 auxiliary data is not yet interpreted by this evaluator. Preserve the
    // base result, but do not certify an unimplemented technique as complete.
    const bool unsupportedRasterTechnique = raw.valid && raw.auxiliaryKind != 0u;
    raw.valid = raw.valid && (triData.rasterLocal || all(abs(raw.uv-uv)<=max(0.001,abs(uv)*0.002)));
    if (raw.valid) {
        float3 rn=mul(raw.normal,objectToWorld),rt=mul(worldToObject,raw.tangent),rb=mul(worldToObject,raw.bitangent);
        raw.valid=all(isfinite(rn)) && all(isfinite(rt)) && all(isfinite(rb)) &&
            dot(rn,rn)>1e-8 && dot(rt,rt)>1e-8 && dot(rb,rb)>1e-8;
        if (raw.valid) { uv=raw.uv; color=raw.color.rgb; vertexAlpha=raw.color.a; n=rn; t=rt; b=rb; rawUsed=true; }
    }
    if (dot(n,n) < 1e-8) return result;
    n = normalize(n);
    // Legacy 36-byte RSGA and rigid meshes without stored tangents can
    // derive a local basis from the actual triangle and its UV gradients.
    if (!raw.valid && (!triData.hasTangents || dot(t,t) < 1e-8 || dot(b,b) < 1e-8)) {
        if (!triData.hasPositions) return result;
        float3 p0=triData.positions[0];
        float3 e1=triData.positions[1]-p0;
        float3 e2=triData.positions[2]-p0;
        float2 duv1=triangleUV[1]-triangleUV[0], duv2=triangleUV[2]-triangleUV[0];
        float determinant=duv1.x*duv2.y-duv1.y*duv2.x;
        if (!isfinite(determinant) || abs(determinant)<1e-10) {
            // Object-space normal maps do not need a UV-derived basis.
            if ((binding.flags & 512u)==0u) return result;
            t=abs(n.z)<0.99 ? cross(float3(0,0,1),n) : cross(float3(0,1,0),n);
            b=cross(n,t);
        } else {
            t=(e1*duv2.y-e2*duv1.y)/determinant;
            b=(e2*duv1.x-e1*duv2.x)/determinant;
        }
    }
    t -= n*dot(n,t);
    if (dot(t,t) < 1e-8) return result;
    t = normalize(t);
    b = cross(n,t)*(dot(cross(n,t),b)<0.0 ? -1.0 : 1.0);
    float2 originalUV=uv;
    // GPU record bit 15 is immutable source eligibility; policy bit 6 is
    // the current material-frame mesh enable setting. No raster witness is
    // required for an independently acquired ray-hit material.
    if((materialPolicy&(1u<<6u))!=0u && (material.controls.y&(1u<<15u))!=0u &&
       (!raw.valid || raw.auxiliaryKind!=1u)) {
        NativeExtendedMaterialMath::Variation(originalUV,1.0,raw.terrainOffset1,raw.terrainOffset2,raw.terrainTapWeight);
        raw.terrainVariation=true;
    }
    const bool legacyMaterial=(material.controls.y & (1u<<9u))!=0u;
    const bool legacyMask=(material.controls.y & (1u<<8u))!=0u;
    const bool alphaHeight=(material.controls.y & (1u<<10u))!=0u;
    bool complexMask=false;
    if ((materialPolicy&2u)!=0u && legacyMask && material.textures[1].x!=0xffffffffu) {
        float4 coarse=TexLevel(material.textures[1].x,uv,material.properties.z,15.0);
        complexMask=NativeExtendedMaterialMath::IsComplexMask(coarse);
    }
    bool complexHeight=complexMask;
    if (alphaHeight && complexMask && material.textures[2].x!=0xffffffffu) {
        float h=NativeSurfaceGradTex(material.textures[2].x,uv+(raw.terrainVariation?raw.terrainOffset1:0.0.xx),material.properties.z,raw,mipBias).a;
        if(raw.terrainVariation)
            h=NativeExtendedMaterialMath::HeightBlend(h,NativeSurfaceGradTex(material.textures[2].x,uv+raw.terrainOffset2,material.properties.z,raw,mipBias).a,raw.terrainTapWeight);
        complexHeight=NativeExtendedMaterialMath::HasLocalHeight(h);
    }
    bool interlayer=(binding.flags & SurfaceCoatReadyBinding)!=0u && (material.properties.x & 8u)!=0u;
    float3 entryNormal=n;
    float eta=1.0;
    bool interlayerActive=false;
    if (((materialPolicy & (alphaHeight ? 2u : 1u))!=0u) && (binding.flags & SurfaceParallaxReadyBinding)!=0u && material.textures[2].x!=0xffffffffu &&
        (binding.flags & 512u)==0u && dot(rayObject,rayObject)>1e-8 && (triData.hasPositions || triData.rasterLocal) &&
        (!alphaHeight || complexHeight)) {
        float3 view=normalize(-rayObject);
        if (interlayer) {
            float strength=saturate(material.coat.x);
            if (material.textures[2].z!=0xffffffffu)
                strength*=saturate(NativeSurfaceTex(material.textures[2].z,originalUV,material.properties.z,raw,mipBias).a);
            float3 mapped;
            if ((material.properties.x & 16u)!=0u && material.textures[3].x!=0xffffffffu)
                mapped=NativeSurfaceTex(material.textures[3].x,originalUV,material.properties.z,raw,mipBias).xyz*2.0-1.0;
            else {
                mapped=NativeSurfaceTex(material.textures[0].z,originalUV,material.properties.z,raw,mipBias).xyz*2.0-1.0;
                if ((binding.flags & 256u)!=0u) mapped.z=sqrt(saturate(1.0-dot(mapped.xy,mapped.xy)));
            }
            float3 candidate=t*mapped.x+b*mapped.y+n*mapped.z;
            if (!all(isfinite(candidate)) || dot(candidate,candidate)<1e-8 ||
                !isfinite(strength) || !isfinite(material.coat.z)) return result;
            entryNormal=normalize(candidate);
            float rootF0=sqrt(saturate(material.coat.z));
            eta=lerp(1.0,(1.0-rootF0)/(1.0+rootF0),strength);
            view=NativeRefractDirection(view,entryNormal,eta);
            interlayerActive=true;
        }
        float3 viewTS=float3(dot(t,view),dot(b,view),dot(n,view));
        float3 p0=triData.positions[0];
        float3 e1=triData.positions[1]-p0;
        float3 e2=triData.positions[2]-p0;
        float2 uv1=(triangleUV[1]-triangleUV[0])*material.uv[0].zw;
        float2 uv2=(triangleUV[2]-triangleUV[0])*material.uv[0].zw;
        float2 baryX,baryY;
        float3 positionX,positionY;
        bool validX=NativeTriangleDifferential(rayObject,rayOffsetX,rayScale,e1,e2,baryX,positionX);
        bool validY=NativeTriangleDifferential(rayObject,rayOffsetY,rayScale,e1,e2,baryY,positionY);
        float2 dx=baryX.x*uv1+baryX.y*uv2;
        float2 dy=baryY.x*uv1+baryY.y*uv2;
        float shadowMip;
        if (raw.valid) { dx=raw.dx; dy=raw.dy; }
        float mip=NativeParallaxMarchMip(material.textures[2].x,dx,dy,viewDistance,raw.valid || (validX && validY),mipBias,alphaHeight,shadowMip);
        float flattenAmount=0.0;
        if (warpFixEnabled && triData.rasterLocal) {
            // Raster-local witnesses are position/normal derivatives, not
            // triangle vertices. Do not feed them through barycentric math.
            flattenAmount=NativeParallaxFlatten(n,triData.normals[1],triData.normals[2],
                triData.positions[1],triData.positions[2],normalize(-rayObject));
        } else if (warpFixEnabled && validX && validY) {
            float3 normal1=triangleNormal[1]-triangleNormal[0];
            float3 normal2=triangleNormal[2]-triangleNormal[0];
            float3 interpolatedNormal=weights.x*triangleNormal[0]+weights.y*triangleNormal[1]+weights.z*triangleNormal[2];
            float3 normalWorld=mul(interpolatedNormal,worldToObject);
            float3 normalX=mul(interpolatedNormal+baryX.x*normal1+baryX.y*normal2,worldToObject);
            float3 normalY=mul(interpolatedNormal+baryY.x*normal1+baryY.y*normal2,worldToObject);
            float3 viewWorld=mul(objectToWorld,-rayObject);
            if (dot(normalWorld,normalWorld)>0.0 && dot(normalX,normalX)>0.0 &&
                dot(normalY,normalY)>0.0 && dot(viewWorld,viewWorld)>0.0)
                flattenAmount=NativeParallaxFlatten(normalize(normalWorld),normalize(normalX),normalize(normalY),
                    mul(objectToWorld,positionX),mul(objectToWorld,positionY),normalize(viewWorld));
        }
        uv=NativeMeshMarch(uv,viewTS,material.base.z,mip,flattenAmount,interlayerActive ? 0.5 : 1.0,material.textures[2].x,material.properties.z,alphaHeight,raw,result.wetnessContact);
        result.wetnessUVOffset=uv-originalUV;
        if (shadowEnabled && material.base.z>0.0 && material.base.z<=65504.0 && isfinite(material.base.z) &&
            viewTS.z>0.0 && all(isfinite(uv))) {
            float3 worldTangent=mul(t,worldToObject);
            float3 worldBitangent=mul(b,worldToObject);
            float height=NativeMeshHeight(material.textures[2].x,uv,material.properties.z,shadowMip,alphaHeight,raw);
            if (all(isfinite(worldTangent)) && all(isfinite(worldBitangent)) && isfinite(height) &&
                dot(worldTangent,worldTangent)>0.0 && dot(worldBitangent,worldBitangent)>0.0) {
                shadow.uv=uv;
                // Zero is the invalid record; use descriptor index + 1.
                shadow.textureAndMode=(material.textures[2].x+1u)|((material.properties.z&3u)<<16u);
                shadow.height=saturate(height)*(interlayerActive ? 0.5 : 1.0);
                if (interlayerActive) shadow.textureAndMode|=1u<<18u;
                if (alphaHeight) shadow.textureAndMode|=1u<<19u;
                if(raw.terrainVariation) {
                    shadow.textureAndMode|=NativeMeshVariationShadowTag;
                    shadow.terrainOffsets=float4(raw.terrainOffset1,raw.terrainOffset2);
                    shadow.terrainTapWeight=raw.terrainTapWeight;
                }
                shadow.tangentScale=float4(normalize(worldTangent),material.base.z);
                shadow.bitangentMip=float4(normalize(worldBitangent),shadowMip);
            }
        }
    }
    float4 baseTexel = NativeSurfaceTex(material.textures[0].x,uv,material.properties.z,raw,mipBias);
    float4 normalTexel = NativeSurfaceTex(material.textures[0].z,uv,material.properties.z,raw,mipBias);
    float4 packed = material.textures[1].x!=0xffffffffu ? NativeSurfaceTex(material.textures[1].x,uv,material.properties.z,raw,mipBias) : float4(1.0,0.0,1.0,0.04);
    if (!all(isfinite(baseTexel)) || !all(isfinite(normalTexel)) || !all(isfinite(packed))) return result;
    float4 legacyPacked=packed;
    if (legacyMaterial) packed=float4(1.0-saturate(normalTexel.a),0.0,1.0,1.0);
    float3 sampled = normalTexel.xyz*2.0-1.0;
    if ((binding.flags & 256u) != 0u) sampled.z = sqrt(saturate(1.0-dot(sampled.xy,sampled.xy)));
    if (dot(sampled,sampled)<1e-8) return result;
    const bool modelSpace=(binding.flags&512u)!=0u;
    float3 normal = modelSpace ? normalize(sampled) : normalize(t*sampled.x+b*sampled.y+n*sampled.z);
    if (triData.rasterLocal && modelSpace) {
        // The original Lighting VS supplies the posed bone RS basis for
        // skinned model-space normals. Unskinned Lighting consumes the
        // decoded world-aligned normal directly. Legacy swizzles XZY.
        const bool modelPermutation=(raw.vertexDescriptor&4u)!=0u;
        const bool skinned=(raw.vertexDescriptor&2u)!=0u;
        if (modelPermutation && (binding.flags&256u)==0u) {
            float3 modelNormal=legacyMaterial ? sampled.xzy : sampled;
            normal=skinned ? normalize(t*modelNormal.x+b*modelNormal.y+n*modelNormal.z) : normalize(modelNormal);
        } else {
            normal=normalize(raw.normal);
        }
        // Legacy model-space normals do not encode gloss in alpha. The
        // separate specular map is not yet acquired by this recipe.
        if (legacyMaterial) packed.r=1.0;
    }
    float3 base = baseTexel.rgb;
    packed.r*=material.base.y;
    packed.a*=material.base.w;
    float projectionWeight=0.0;
    bool projectionApplied=false;
    NativeSnowSurface snow=(NativeSnowSurface)0;
    bool proceduralSnow=false;
#if defined(NATIVE_MATERIAL_PROJECTION)
    if(triData.hasBakedSnow) {
        const float3 worldNormal = triData.rasterLocal ? n : normalize(mul(n, worldToObject));
        const float footprint = triData.rasterLocal ? NativeProceduralFootprint(rayOffsetX, rayOffsetY) :
            NativeProceduralFootprint(mul(objectToWorld, rayOffsetX), mul(objectToWorld, rayOffsetY));
        projectionApplied = NativeEvaluateSnowSurface(triData.bakedSnowCoverage, worldPosition, worldNormal,
            footprint, 1.0.xxx, true, snow);
        if (projectionApplied && !triData.rasterLocal)
            snow.normal = normalize(mul(snow.normal, objectToWorld));
        proceduralSnow=projectionApplied;
        projectionWeight=projectionApplied?snow.coverage:0.0;
    } else if (projectionRow!=0xffffffffu && (binding.flags&512u)==0u && triData.rasterLocal && raw.auxiliaryKind==2u) {
        // The direction is the actual interpolated world-space TexProj from ABI v6.
        // World-space footprints are reconstructed from the visible depth plane.
        float3 face=-cross(rayOffsetX,rayOffsetY);
        float3 direction=asfloat(raw.auxiliary.xyz);
        float2 secondaryUV=f16tof32(uint2(raw.auxiliary.w&65535u,raw.auxiliary.w>>16u));
        if (all(isfinite(direction)) && dot(direction,direction)>1e-8 &&
            all(isfinite(secondaryUV)) && dot(face,face)>1e-8)
            projectionApplied=NativeApplyProjection(projectionRow,instance,worldPosition,rayOffsetX,rayOffsetY,
                objectToWorld,worldToObject,face,n,t,b,saturate(vertexAlpha),
                projectionNoise,material,base,normal,packed,projectionWeight,direction,true,raw.pixelDescriptor,snow,proceduralSnow);
    } else if (projectionRow!=0xffffffffu && triData.hasPositions && (binding.flags&512u)==0u) {
        float3 p0=triData.positions[0];
        float3 e1=triData.positions[1]-p0;
        float3 e2=triData.positions[2]-p0;
        float2 baryX,baryY;
        float3 dx,dy;
        bool validX=NativeTriangleDifferential(rayObject,rayOffsetX,rayScale,e1,e2,baryX,dx);
        bool validY=NativeTriangleDifferential(rayObject,rayOffsetY,rayScale,e1,e2,baryY,dy);
        if (validX && validY)
            projectionApplied=NativeApplyProjection(projectionRow,instance,worldPosition,mul(objectToWorld,dx),mul(objectToWorld,dy),
                objectToWorld,worldToObject,cross(e1,e2),n,t,b,(binding.flags&1u)!=0u ? saturate(vertexAlpha) : 1.0,
                projectionNoise,material,base,normal,packed,projectionWeight,0.0,false,0u,snow,proceduralSnow);
    }
#endif
    if ((binding.flags & 1u) != 0u) base *= SrgbToLinear(color);
    if (!all(isfinite(packed))) return result;
    float metallic = saturate(packed.g);
    float roughness = clamp(packed.r,0.045,1.0);
    float3 f0 = lerp(saturate(packed.a).xxx,base,metallic);
    // Legacy reflectance is converted once into the native material contract.
    // Keep full base color: both native direct and indirect BRDFs apply (1-metal).
    const bool vf=legacyMaterial && raw.fresnelControls.x>0.5 &&
        all(isfinite(raw.fresnelControls)) && all(isfinite(raw.fresnelScalars));
    const float minF0=vf?saturate(raw.fresnelControls.z):0.0;
    const bool specularEvidence=legacyMaterial && (material.controls.y&(1u<<11u))!=0u;
    // Mask classification and local reflectance are independent: a height-only
    // CM mask can displace UVs without providing complex specular parameters.
    const bool complexReflectance=legacyMask && complexMask &&
        legacyPacked.g>NativeExtendedMaterialMath::MaskEpsilon;
    const float gloss=saturate(normalTexel.a);
    // A non-specular legacy material starts at the configured minimum F0,
    // not the packed native default intended for other material types.
    if(vf) f0=minF0.xxx;
    if(vf && specularEvidence) {
        // Baseline modulates the authored shininess before converting it to
        // roughness, including when the local environment weight is zero.
        float shininess=max(material.coatColor.w,0.0);
        if(complexReflectance) shininess*=saturate(legacyPacked.g);
        float roughShininess=pow(2.0/(shininess+2.0),0.25);
        float roughSpecular=(1.0-gloss)*(1.0-gloss);
        roughness=lerp(roughShininess,roughSpecular,saturate(raw.fresnelScalars.y)*(1.0-gloss));
        f0=saturate(gloss*max(material.coatColor.xyz,0.0)/3.14159265);
    }
    if(vf) f0=max(minF0.xxx,saturate(f0*raw.fresnelScalars.x));
    const bool eyeMaterial=legacyMaterial && ((material.controls.y&(1u<<31u))!=0u ||
        (raw.valid && (raw.extraDescriptor&(1u<<31u))!=0u));
    const bool environmentDeclared=legacyMaterial && (material.controls.y&(1u<<30u))!=0u;
    const bool environmentEvidence=(material.controls.y&(1u<<12u))!=0u;
    const bool maskResident=material.textures[1].x<NativeTextureIndexLimit;
    const bool usesMask=environmentEvidence && material.fuzzColor.z>0.5;
    const bool strengthKnown=environmentEvidence && (!usesMask || maskResident);
    const float strength=strengthKnown?max(material.fuzzColor.x,0.0)*(usesMask?saturate(legacyPacked.r):gloss):0.0;
    if(complexReflectance) metallic=saturate(legacyPacked.b);
    if(environmentDeclared && !strengthKnown) result.authoredEnvironment.a=-1.0;
    if(environmentDeclared && strength>0.0) {
        const uint cube=material.textures[3].z;
        uint cubeWidth,cubeLevels;
        bool cubeReady=NativeAuthoredCubeDimensions(cube,cubeWidth,cubeLevels);
        float4 positiveX=0.0,positiveY=0.0;
        if(cubeReady) {
            positiveX=NativeAuthoredCubeFace(cube,0u,0.5.xx,float(cubeLevels-1u));
            positiveY=NativeAuthoredCubeFace(cube,2u,0.5.xx,float(cubeLevels-1u));
            cubeReady=all(isfinite(positiveX)) && all(isfinite(positiveY));
        }
        const bool forceConversion=vf && (materialPolicy&(1u<<7u))!=0u;
        const bool dynamicCube=complexReflectance || forceConversion ||
            (cubeReady && cubeWidth==1u && all(positiveY.rgb==0.0));
        if(dynamicCube) {
            float substrateRoughness=roughness;
            float3 substrateF0=specularEvidence?f0:0.0.xxx;
            float3 convertedF0=f0;
            float convertedRoughness=roughness;
            bool marker=cubeReady && positiveX.a<1.0;
            if(complexReflectance) {
                convertedF0=lerp(1.0.xxx,base,metallic);
                if(vf) convertedF0=saturate(convertedF0*raw.fresnelControls.y);
                convertedRoughness=1.0-saturate(legacyPacked.g);
            } else if(cubeReady) {
                float3 decoded=NativeAuthoredEnvironmentColor(positiveX.rgb,materialPolicy);
                convertedF0=marker?decoded:(vf?saturate(decoded*3.14159265*raw.fresnelScalars.z):1.0.xxx);
                convertedRoughness=marker?saturate(positiveX.a):(vf?roughness:0.125);
            }
            if(complexReflectance || cubeReady) {
                f0=vf?max(minF0.xxx,lerp(substrateF0,convertedF0,saturate(strength))):convertedF0;
                roughness=vf && !complexReflectance?lerp(substrateRoughness,convertedRoughness,saturate(strength)):convertedRoughness;
                if(vf && !complexReflectance && !marker && !eyeMaterial) {
                    f0=saturate(f0+saturate(strength)*base);
                    // Native BRDF applies diffuse removal through metal weight.
                    metallic=saturate(strength);
                }
                // Dynamic conversion now consumes the shared NativeCubemaps
                // radiance through ordinary NativeIBL; never sample it twice.
            } else result.authoredEnvironment.a=-1.0;
        } else if(cubeReady) {
            // Conventional authored cube is a separate lighting coefficient.
            // Eye direction is certified only by the captured eye normal.
            float3 reflectionNormal=mul(normal,worldToObject);
            float3 viewWorld=mul(objectToWorld,-rayObject);
            bool directionReady=all(isfinite(reflectionNormal)) && dot(reflectionNormal,reflectionNormal)>1e-8 &&
                all(isfinite(viewWorld)) && dot(viewWorld,viewWorld)>1e-8;
            if(eyeMaterial) {
                reflectionNormal=asfloat(raw.auxiliary.xyz);
                directionReady=directionReady && raw.valid && raw.auxiliaryKind==4u &&
                    all(isfinite(reflectionNormal)) && dot(reflectionNormal,reflectionNormal)>1e-8;
            }
            if(directionReady) {
                reflectionNormal=normalize(reflectionNormal);
                float3 direction=reflect(-normalize(viewWorld),reflectionNormal);
                // Primary compute has explicit neighboring camera rays instead
                // of pixel-shader implicit cube derivatives. Secondary hits
                // retain their conservative ray-cone LOD in mipBias.
                float cubeMip=mipBias;
                if(triData.rasterLocal && raw.valid && all(isfinite(rayOffsetX)) &&
                   all(isfinite(rayOffsetY)) && dot(rayOffsetX,rayOffsetX)>0.0 &&
                   dot(rayOffsetY,rayOffsetY)>0.0) {
                    float3 vx=mul(objectToWorld,-(rayObject+rayOffsetX));
                    float3 vy=mul(objectToWorld,-(rayObject+rayOffsetY));
                    float3 nx=reflectionNormal,ny=reflectionNormal;
                    // Recover mapped-normal variation from the resident
                    // normal texture and original explicit UV derivatives.
                    // Eye/model-space/projected normals retain central evidence.
                    if(!eyeMaterial && !modelSpace && !projectionApplied) {
                        float3 mx=NativeSurfaceTex(material.textures[0].z,uv+raw.dx,material.properties.z,raw,mipBias).xyz*2.0-1.0;
                        float3 my=NativeSurfaceTex(material.textures[0].z,uv+raw.dy,material.properties.z,raw,mipBias).xyz*2.0-1.0;
                        if((binding.flags&256u)!=0u) {
                            mx.z=sqrt(saturate(1.0-dot(mx.xy,mx.xy)));
                            my.z=sqrt(saturate(1.0-dot(my.xy,my.xy)));
                        }
                        float3 candidateX=mul(t*mx.x+b*mx.y+n*mx.z,worldToObject);
                        float3 candidateY=mul(t*my.x+b*my.y+n*my.z,worldToObject);
                        if(all(isfinite(candidateX)) && dot(candidateX,candidateX)>1e-8) nx=normalize(candidateX);
                        if(all(isfinite(candidateY)) && dot(candidateY,candidateY)>1e-8) ny=normalize(candidateY);
                    }
                    if(all(isfinite(vx)) && all(isfinite(vy)) && dot(vx,vx)>1e-8 && dot(vy,vy)>1e-8)
                        cubeMip=NativeAuthoredCubeMip(direction,reflect(-normalize(vx),nx),
                            reflect(-normalize(vy),ny),cubeWidth,mipBias);
                }
                float4 authored=NativeAuthoredCubeDirection(cube,direction,cubeMip,cubeWidth,cubeLevels);
                float3 coefficient=NativeAuthoredEnvironmentColor(authored.rgb,materialPolicy)*strength;
                if(all(isfinite(coefficient)) && all(coefficient<=65504.0))
                    result.authoredEnvironment=float4(coefficient,1.0);
                else result.authoredEnvironment.a=-1.0;
            } else result.authoredEnvironment.a=-1.0;
        } else result.authoredEnvironment.a=-1.0;
    }
    // Preserve baseline porosity separately from the converted metallic response.
    result.wetnessPorosity=legacyMaterial?(environmentDeclared?(strengthKnown?1.0-sqrt(saturate(strength)):-1.0):1.0):
        ((material.properties.x&2u)!=0u?0.0:1.0-sqrt(saturate(metallic)));
    if(vf) {
        f0=max(minF0.xxx,f0);
        if(eyeMaterial && raw.fresnelScalars.w>0.5) {
            f0=0.027.xxx; roughness=0.1;
        }
        roughness=clamp(roughness*raw.fresnelControls.w,0.045,1.0);
    }
    // The original multilayer technique contributes diffuse appearance at a
    // refracted inner-layer UV. Only execute when both authored parameters and
    // the actual bound layer image have been acquired.
    bool layerLimited=false;
    if(legacyMaterial && (material.controls.y&(1u<<13u))!=0u) {
        uint layerTexture=material.textures[2].z;
        float4 params=material.subsurfaceColor;
        layerLimited=(material.controls.y&(1u<<14u))==0u || layerTexture>=NativeTextureIndexLimit ||
            !all(isfinite(params)) || dot(rayObject,rayObject)<1e-8;
        if(!layerLimited) {
            float3 v=normalize(-rayObject);
            float3 viewTS=float3(dot(t,v),dot(b,v),dot(n,v));
            float3 layerNormal=params.y*(normalTexel.xyz*2.0+float3(-1,-1,-2))+float3(0,0,1);
            float3 projection=-layerNormal*(2.0*dot(-viewTS,layerNormal))-viewTS;
            // The baseline samples the authored inner layer directly for both
            // thickness and appearance. Mesh variation applies to the outer
            // material only; applying it to thickness changes refraction UVs.
            RawRasterSurface layerRaw=raw;
            layerRaw.terrainVariation=false;
            float layerHeight=NativeSurfaceTex(layerTexture,uv,material.properties.z,layerRaw,mipBias).a;
            float layerValue=params.x*layerHeight;
            // A singular or non-finite optical projection is unavailable,
            // not a certified layer with an arbitrary clamped displacement.
            if(!isfinite(layerValue) || !all(isfinite(projection)) || abs(projection.z)<=1e-5)
                layerLimited=true;
            else {
                float2 layerUV=uv*params.zw+0.0009765625*layerValue*projection.xy/abs(projection.z);
                layerRaw.dx*=params.zw; layerRaw.dy*=params.zw;
                if(!all(isfinite(layerUV))) layerLimited=true;
                else {
                    float3 layerColor=NativeSurfaceTex(layerTexture,layerUV,material.properties.z,layerRaw,mipBias).rgb;
                    if(all(isfinite(layerColor))) base=lerp(base,layerColor,saturate(dot(normal,v))*(1.0-saturate(baseTexel.a)));
                    else layerLimited=true;
                }
            }
        }
    }
    float3 emission = 0;
    if (material.textures[1].z != 0xffffffffu) emission = NativeSurfaceTex(material.textures[1].z,uv,material.properties.z,raw,mipBias).rgb;
    // The packed surface contract includes roughness, metallic and AO, not only RGB.
    // Reject non-finite scalar channels before they can become a valid half record.
    if (!all(isfinite(base)) || !all(isfinite(normal)) || !all(isfinite(f0)) || !all(isfinite(emission)) ||
        !isfinite(roughness) || !isfinite(metallic) || !isfinite(packed.b)) return result;
    #if defined(NATIVE_SECONDARY_SURFACE)
    result.color = float4(base,projectionRow!=0xffffffffu && !projectionApplied ? SurfaceFeatureLimited : SurfaceEvaluatedBase);
#else
    // Base receiver status describes evaluated material, not row existence.
    // Unsupported general projection retains its previous limited status.
    result.color = float4(base,projectionRow!=0xffffffffu && !proceduralSnow ? SurfaceFeatureLimited : SurfaceEvaluatedBase);
#endif
    if(layerLimited) result.color.a=SurfaceFeatureLimited;
    // Authored environment availability is independent of base validity.
    result.normal = float4(normal,roughness);
    result.f0 = float4(f0,metallic);
    result.emission = float4(emission,saturate(packed.b));
    // Only ordinary authored projection can clear the generic auxiliary
    // limitation. Tree/HD LOD still have unimplemented special appearance.
    if ((unsupportedRasterTechnique && !(proceduralSnow && raw.auxiliaryKind==2u &&
         ((raw.pixelDescriptor>>24u)&63u)==0u)) ||
        (triData.rasterLocal && (binding.flags & 512u)!=0u)) result.color.a = SurfaceFeatureLimited;
    // Model-space raster results remain feature-limited: legacy separate
    // specular maps and unsupported compressed model normals are not certified.
    // Keep the normal-mapped direct-light normal. The eye-center normal is
    // a separate environment direction, published in the unused lobe payload.
#ifdef NATIVE_SPECIALIZED_V2_PRODUCER
    // Authored presence is independent of the legacy capability mask.
    uint authored=material.properties.x;
    // controls.y[22:16] is authored texture-role evidence, controls.x
    // is actual residency, bit 23 certifies resolved parameter acquisition.
    uint authoredRoles=(material.controls.y>>16u)&127u;
    bool resolved=(material.controls.y&(1u<<23u))!=0u;
    bool feature0Ready=(authoredRoles&(1u<<5u))==0u || (material.controls.x&(1u<<5u))!=0u;
    bool feature1Ready=(authoredRoles&(1u<<6u))==0u || (material.controls.x&(1u<<6u))!=0u;
    bool fuzzHeightReady=(material.controls.y&4u)==0u || (material.controls.x&(1u<<4u))!=0u;
    bool independentSSS=resolved&&(authored&1u)!=0u&&feature0Ready;
    bool independentThin=resolved&&(authored&384u)!=0u;
    bool thinScatterReady=(authored&1u)==0u||feature0Ready;
    bool independentFuzz=resolved&&(authored&32u)!=0u&&feature1Ready&&fuzzHeightReady;
    bool independentCoat=resolved&&(authored&2u)!=0u;
    if((authored&1u)!=0u) NativeSpecializedMarkPresent(specialized,SpecializedSSS);
    if((authored&2u)!=0u) NativeSpecializedMarkPresent(specialized,SpecializedCoat|SpecializedCoatNormal);
    if((authored&4u)!=0u) NativeSpecializedMarkPresent(specialized,SpecializedColoredCoat);
    if((authored&8u)!=0u) NativeSpecializedMarkPresent(specialized,SpecializedInterlayer);
    if((authored&32u)!=0u) NativeSpecializedMarkPresent(specialized,SpecializedFuzz);
    if((authored&384u)!=0u) NativeSpecializedMarkPresent(specialized,SpecializedThin|SpecializedFront|SpecializedBack|SpecializedSpecularControls|SpecializedTransmission);
    // A resolved geometry-owned mesh recipe can establish absence for a ray
    // hit too. Do not extend that assertion to unknown raster techniques.
    if(resolved && (!triData.rasterLocal || raw.auxiliaryKind==0u) && projectionRow==0xffffffffu) {
        if((authored&1u)==0u) NativeSpecializedKnownMissing(specialized,SpecializedSSS);
        if((authored&2u)==0u) NativeSpecializedKnownMissing(specialized,SpecializedCoat|SpecializedCoatNormal);
        if((authored&4u)==0u) NativeSpecializedKnownMissing(specialized,SpecializedColoredCoat);
        if((authored&8u)==0u) NativeSpecializedKnownMissing(specialized,SpecializedInterlayer);
        if((authored&32u)==0u) NativeSpecializedKnownMissing(specialized,SpecializedFuzz);
        if((authored&384u)==0u) NativeSpecializedKnownMissing(specialized,SpecializedThin|SpecializedFront|SpecializedBack|SpecializedSpecularControls|SpecializedTransmission);
        if((material.controls.y&3u)==0u) NativeSpecializedKnownMissing(specialized,SpecializedGlint);
    }
    if((material.controls.y&1u)!=0u) {
        NativeSpecializedMarkPresent(specialized,SpecializedGlint);
        if(projectionRow==0xffffffffu || (projectionApplied && projectionWeight==0.0)) NativeSpecializedSetGlint(specialized,material.glint);
    }
#endif
#ifdef NATIVE_SPECIALIZED_V2_PRODUCER
    if (independentSSS || (binding.flags & SurfaceSubsurfaceReadyBinding) != 0u) {
#else
    if ((binding.flags & SurfaceSubsurfaceReadyBinding) != 0u) {
#endif
        float3 scatterColor = SrgbToLinear(max(material.subsurfaceColor.rgb,0.0));
        float thickness = saturate(material.coat.w);
        if (material.textures[2].z != 0xffffffffu) {
            float4 feature0 = NativeSurfaceTex(material.textures[2].z,uv,material.properties.z,raw,mipBias);
            scatterColor *= SrgbToLinear(max(feature0.rgb,0.0));
            thickness *= saturate(feature0.a);
        }
#ifdef NATIVE_SPECIALIZED_V2_PRODUCER
        NativeSpecializedSetSSS(specialized,scatterColor,thickness);
#endif
        if (all(isfinite(scatterColor)) && isfinite(thickness)) coat.subsurface=float4(scatterColor,thickness);
        else result.color.a=SurfaceFeatureLimited;
    }
#ifdef NATIVE_SPECIALIZED_V2_PRODUCER
    if (independentThin || (binding.flags & SurfaceThinSurfaceReadyBinding) != 0u) {
#else
    if ((binding.flags & SurfaceThinSurfaceReadyBinding) != 0u) {
#endif
        if (!triData.hasPositions && !triData.rasterLocal) {
            result.color.a=SurfaceFeatureLimited;
        } else {
            float3 scatterColor=0.0;
            float thickness=1.0;
            if ((material.properties.x & 1u)!=0u) {
                scatterColor=SrgbToLinear(max(material.subsurfaceColor.rgb,0.0));
                thickness=saturate(material.coat.w);
                if (material.textures[2].z!=0xffffffffu) {
                    float4 feature0=NativeSurfaceTex(material.textures[2].z,uv,material.properties.z,raw,mipBias);
                    scatterColor*=SrgbToLinear(max(feature0.rgb,0.0));
                    thickness*=saturate(feature0.a);
                } else scatterColor*=base*(1.0-metallic);
            }
            float3 p0=triData.positions[0];
            float3 p1=triData.positions[1];
            float3 p2=triData.positions[2];
            float3 face=triData.rasterLocal ? raw.normal : cross(p1-p0,p2-p0);
            if (triData.rasterLocal) result.color.a=SurfaceFeatureLimited;
            if (!all(isfinite(face)) || dot(face,face)<1e-8 || !all(isfinite(scatterColor)) ||
                !isfinite(thickness) || !isfinite(material.surface.y) || !all(isfinite(material.thinSurface.xyz))) {
                result.color.a=SurfaceFeatureLimited;
            } else {
                coat.normalRoughness=float4(normalize(face),saturate(material.surface.y));
                coat.f0Colored=float4(saturate(material.thinSurface.xy),max(material.thinSurface.z,0.0),
                    (binding.flags & SurfaceFoliageReadyBinding)!=0u ? NativeFoliageTag : NativeThinTag);
                coat.subsurface=float4(scatterColor,thickness);
#ifdef NATIVE_SPECIALIZED_V2_PRODUCER
                float3 orientedFace=dot(face,rayObject)>0.0 ? -face : face;
                float3 worldFace=triData.rasterLocal ? orientedFace : mul(orientedFace,worldToObject);
                NativeSpecializedSetThin(specialized,worldFace,saturate(material.surface.y),(authored&128u)!=0u||(binding.flags&SurfaceFoliageReadyBinding)!=0u);
                // These authored XY values are specular controls, not transmission weights.
                NativeSpecializedSetSpecularControls(specialized,saturate(material.thinSurface.xy));
                if(thinScatterReady) {
                    NativeSpecializedSetFront(specialized,(1.0-thickness)*(1.0-saturate(material.surface.y)));
                    NativeSpecializedSetBack(specialized,(1.0-thickness)*saturate(material.surface.y),max(material.thinSurface.z,0.0));
                    if((material.properties.x&1u)!=0u) NativeSpecializedSetSSS(specialized,scatterColor,thickness);
                } else { coat=(NativeCoatSample)0; result.color.a=SurfaceFeatureLimited; }
                // Physical transmission thickness is not supplied by this source.
#endif
            }
        }
    }
#ifdef NATIVE_SPECIALIZED_V2_PRODUCER
    if (independentFuzz || (binding.flags & SurfaceFuzzReadyBinding) != 0u) {
#else
    if ((binding.flags & SurfaceFuzzReadyBinding) != 0u) {
#endif
        float3 fuzzColor=SrgbToLinear(max(material.fuzzColor.rgb,0.0));
        float weight=saturate(material.surface.x);
        float fuzzRoughness=material.surface.z;
        if (material.textures[3].x!=0xffffffffu) {
            float4 feature1=NativeSurfaceTex(material.textures[3].x,uv,material.properties.z,raw,mipBias);
            fuzzColor*=SrgbToLinear(max(feature1.rgb,0.0));
            weight*=saturate(feature1.a);
        }
        bool fuzzValid=true;
        if ((material.controls.y & 4u)!=0u) {
            fuzzValid=material.textures[2].x<NativeTextureIndexLimit;
            if (fuzzValid)
                fuzzRoughness=NativeSurfaceTex(material.textures[2].x,uv,material.properties.z,raw,mipBias).g;
        }
        if (!fuzzValid || !all(isfinite(fuzzColor)) || !isfinite(weight) || !isfinite(fuzzRoughness)) {
            result.color.a=SurfaceFeatureLimited;
        } else {
            if (HasNativeThinSurface(coat)) {
                coat.f0Colored.w=EncodeNativeThinFuzz(fuzzRoughness,HasNativeFoliage(coat));
            } else {
                coat.normalRoughness=float4(0.0,0.0,0.0,clamp(fuzzRoughness,-1.0,1.0));
                coat.f0Colored.w=NativeFuzzTag;
            }
            coat.colorStrength=float4(saturate(fuzzColor),weight);
#ifdef NATIVE_SPECIALIZED_V2_PRODUCER
            NativeSpecializedSetFuzz(specialized,saturate(fuzzColor),weight,clamp(fuzzRoughness,-1.0,1.0));
#endif
        }
    }
#ifdef NATIVE_SPECIALIZED_V2_PRODUCER
    if (independentCoat || (binding.flags & SurfaceCoatReadyBinding) != 0u) {
#else
    if ((binding.flags & SurfaceCoatReadyBinding) != 0u) {
#endif
        // Match the legacy feature0 color/strength and feature1 roughness/normal semantics.
        float3 coatColor = SrgbToLinear(max(material.coatColor.rgb,0.0));
        float strength = saturate(material.coat.x);
        float coatRoughness = material.coat.y;
        float2 coatUV=interlayer ? originalUV : uv;
        float3 coatNormal = interlayerActive ? entryNormal : normal;
        bool coatValid=true;
        if (material.textures[2].z != 0xffffffffu) {
            float4 feature0 = NativeSurfaceTex(material.textures[2].z,coatUV,material.properties.z,raw,mipBias);
            coatColor *= SrgbToLinear(feature0.rgb);
            strength *= saturate(feature0.a);
        }
        if (material.textures[3].x != 0xffffffffu) {
            float4 feature1 = NativeSurfaceTex(material.textures[3].x,coatUV,material.properties.z,raw,mipBias);
            coatRoughness *= feature1.a;
            if ((material.properties.x & 16u) != 0u) {
                float3 mapped = feature1.xyz * 2.0 - 1.0;
                float3 candidate = t*mapped.x + b*mapped.y + n*mapped.z;
                coatValid=all(isfinite(candidate)) && dot(candidate,candidate)>=1e-8;
                if (coatValid) coatNormal = normalize(candidate);
            }
        }
#ifdef NATIVE_SPECIALIZED_V2_PRODUCER
        // A bad normal cannot invalidate otherwise evaluated coat parameters.
        if(feature0Ready&&feature1Ready&&isfinite(strength)&&isfinite(coatRoughness)&&isfinite(material.coat.z))
            NativeSpecializedSetCoat(specialized,strength,clamp(coatRoughness,0.045,1.0),saturate(material.coat.z));
        if((authored&4u)!=0u && feature0Ready) NativeSpecializedSetColoredCoat(specialized,coatColor);
        if(coatValid && ((authored&16u)==0u || material.textures[3].x<NativeTextureIndexLimit)) {
            NativeSpecializedSetCoatNormal(specialized,triData.rasterLocal?coatNormal:mul(coatNormal,worldToObject));
            if(interlayerActive) NativeSpecializedSetInterlayerRefraction(specialized,eta);
        }
#endif
        #ifdef NATIVE_SPECIALIZED_V2_PRODUCER
        if(!feature0Ready || !feature1Ready) coatValid=false;
        #endif
        if (!coatValid || !all(isfinite(coatColor)) || !isfinite(strength) ||
            !isfinite(coatRoughness) || !isfinite(material.coat.z)) {
            result.color.a=SurfaceFeatureLimited;
        } else {
            coat.normalRoughness=float4(coatNormal,clamp(coatRoughness,0.045,1.0));
            coat.colorStrength=float4(coatColor,strength);
            coat.f0Colored=float4(saturate(material.coat.z).xxx,(material.properties.x & 4u) != 0u ? 1.0 : 0.0);
            if (interlayerActive) coat.subsurface.w=2.0+eta;
            // Effective refraction is published separately; optical depth remains unavailable.
        }
    }
#ifdef NATIVE_SPECIALIZED_V2_PRODUCER
    if(triData.rasterLocal && raw.auxiliaryKind==4u)
        NativeSpecializedSetEyeNormal(specialized,asfloat(raw.auxiliary.xyz));
    // Projected specialized blending remains unavailable.
    if(projectionWeight>0.0 && snow.coverage==0.0) specialized.valid&=~specialized.present;
#endif
    if (triData.rasterLocal && raw.auxiliaryKind==4u &&
        !HasNativeCoat(coat) && !HasNativeFuzz(coat) && !HasNativeThinSurface(coat) && !HasNativeSubsurface(coat)) {
        float3 eye=asfloat(raw.auxiliary.xyz);
        if (all(isfinite(eye)) && dot(eye,eye)>1e-8) {
            coat=(NativeCoatSample)0;
            coat.normalRoughness.xyz=normalize(eye);
            coat.f0Colored.w=NativeEyeEnvironmentTag;
        }
    }
    if (projectionWeight>0.0) {
        coat.colorStrength.w*=1.0-projectionWeight;
        if (HasNativeSubsurface(coat) || HasNativeThinSurface(coat)) coat.subsurface.w=lerp(coat.subsurface.w,1.0,projectionWeight);
    }
    // Explicit ice recipes are appearance-only replacements. Keep original
    // alpha/geometry/visibility; the existing opaque and secondary routes own those.
    uint iceProfile=(material.controls.y>>24u)&7u;
    bool proceduralIce=false;
    if (NATIVE_PROCEDURAL_ICE!=0 && iceProfile>=NativeIceClear && iceProfile<=NativeIceFractured &&
        (projectionRow==0xffffffffu || snow.coverage>0.0 || (projectionApplied && projectionWeight==0.0))) {
        bool stableIce=(material.controls.y&(1u<<28u))!=0u;
        float3 icePosition=stableIce?worldPosition:0.0.xxx;
        float3 iceNormal=normalize(mul(n,worldToObject));
        float footprint=0.0;
        if(stableIce && triData.rasterLocal) {
            footprint=NativeProceduralFootprint(rayOffsetX,rayOffsetY);
            // No object-local position for posed raster receivers.
            if((raw.vertexDescriptor&2u)!=0u) footprint=0.0;
        } else if(stableIce && triData.hasPositions) {
            float3 e1=triData.positions[1]-triData.positions[0];
            float3 e2=triData.positions[2]-triData.positions[0];
            float2 bx,by; float3 dx,dy;
            if(NativeTriangleDifferential(rayObject,rayOffsetX,rayScale,e1,e2,bx,dx) &&
               NativeTriangleDifferential(rayObject,rayOffsetY,rayScale,e1,e2,by,dy))
                footprint=NativeProceduralFootprint(mul(objectToWorld,dx),mul(objectToWorld,dy));
        }
        NativeIceSurface ice;
        if(NativeEvaluateIceSurface(iceProfile,icePosition,iceNormal,footprint,ice)) {
            float3 localIce=mul(ice.normal,objectToWorld);
            // Preserve the same authored vertex tint as the texture-retired opaque route.
            // Texture residency policy must not change the procedural optical response.
            float3 iceTint=(binding.flags&1u)!=0u?SrgbToLinear(color):1.0.xxx;
            if(all(isfinite(iceTint)) && all(isfinite(localIce)) && dot(localIce,localIce)>1e-8) {
                result.color.rgb=ice.diffuseReflectance*iceTint;
                result.normal=float4(normalize(localIce),ice.roughness);
                result.f0=float4(NativeSnowF0.xxx,0.0);
                result.emission=float4(0,0,0,1);
                result.proceduralFlags|=ProceduralIceEvaluated;
                // Only certified stationary early-route detail is counted.
                proceduralIce=true;
            }
        }
    }
    // The ABI publishes one set of base parameters. This is explicitly
    // an approximation for fractional area coverage, exact at endpoints.
    float snowCoverage=proceduralSnow && projectionApplied ? snow.coverage : 0.0;
    if (proceduralSnow && projectionApplied) ApplyNativeSnowLayer(result, snow);
    if(proceduralIce || snowCoverage>=1.0) {
        result.authoredEnvironment=0.0;
        // Pure replacements have no exposed underlying specialized lobes.
        coat=(NativeCoatSample)0;
        shadow=(NativeParallaxShadowSample)0;
#ifdef NATIVE_SPECIALIZED_V2_PRODUCER
        specialized=(NativeSpecializedEvaluation)0;
        NativeSpecializedKnownMissing(specialized,NativeSpecializedKnownBits);
#endif
    } else if(snowCoverage>0.0) {
        // The original projection path already attenuates legacy coat/SSS.
        // V2 coat and fuzz have independent representable scalar weights.
        // Other lobes require an explicit area-weight contract; keep unknown
        // rather than claiming an exact layered response.
#ifdef NATIVE_SPECIALIZED_V2_PRODUCER
        // Known scalar weights are restored below only when the authored
        // property was valid before projection.
        const uint unsupported=SpecializedSSS|SpecializedInterlayer|SpecializedThin|SpecializedFront|SpecializedBack|
            SpecializedTransmission|SpecializedSpecularControls|SpecializedAnisotropy|SpecializedTangent|
            SpecializedGlint|SpecializedEyeNormal;
        if((specialized.present&unsupported)!=0u) result.color.a=SurfaceFeatureLimited;
        specialized.valid&=~unsupported;
        float uncovered=1.0-snowCoverage;
        if((specialized.valid&SpecializedCoat)!=0u) {
            float2 v=NativeSpecializedUnpackHalf2(specialized.payload.coatColorStrength.y);
            specialized.payload.coatColorStrength.y=NativeSpecializedPackHalf2(float2(v.x,v.y*uncovered));
        }
        if((specialized.valid&SpecializedFuzz)!=0u) {
            float2 v=NativeSpecializedUnpackHalf2(specialized.payload.fuzz.y);
            specialized.payload.fuzz.y=NativeSpecializedPackHalf2(float2(v.x,v.y*uncovered));
        }
        // SSS opacity/thickness is not an independent area weight.
        // Keep authored presence, but do not claim the mixture is evaluated.
#endif
    }
    return result;
}

Sample EvaluateMaterial(uint instanceCount, uint instance, uint primitive, float3 weights, float3 rayObject, float3 rayOffsetX, float3 rayOffsetY, float rayScale, float viewDistance, float3x3 worldToObject, float3x3 objectToWorld, uint materialPolicy, bool warpFixEnabled, bool shadowEnabled, float mipBias, uint projectionRow, float3 worldPosition, float projectionNoise, RawRasterSurface raw, out bool rawUsed, out NativeCoatSample coat, out NativeParallaxShadowSample shadow NATIVE_SPECIALIZED_OUT)
{
    NATIVE_SPECIALIZED_INIT
    rawUsed = false;
    coat = (NativeCoatSample)0;
    shadow = (NativeParallaxShadowSample)0;
    if (instance >= instanceCount) return (Sample)0;
    Binding binding = Bindings[instance];
    uint4 offsets = Geometry.Load4(instance*32);
    uint4 counts = Geometry.Load4(instance*32+16);
    if (binding.materialIndex == 0xffffffffu || offsets.z == 0xffffffffu ||
        (offsets.w != 60u && offsets.w != 36u) || counts.y < 3u || primitive >= counts.y / 3u) return (Sample)0;
    MaterialRecord material = MaterialRecords[binding.materialIndex];
    if (any(material.identity.xy != binding.identity) || any(material.identity.zw != binding.revision)) return (Sample)0;
    uint3 ix = Geometry.Load3(offsets.y + primitive*12u);
    if (any(ix >= counts.x)) return (Sample)0;
    NativeMaterialTriangle triData = (NativeMaterialTriangle)0;
    triData.hasPositions = counts.z >= 12u;
    triData.hasTangents = offsets.w == 60u;
    triData.hasBakedSnow=NativeGeometrySnowCoverage(instance,primitive,weights,triData.bakedSnowCoverage);
    if(triData.hasBakedSnow) projectionRow=0xffffffffu;
    [unroll] for (uint i = 0; i < 3u; ++i) {
        uint a = offsets.z + ix[i]*offsets.w;
        triData.normals[i] = asfloat(Geometry.Load3(a));
        triData.uv[i] = asfloat(Geometry.Load2(a+12));
        triData.colors[i] = asfloat(Geometry.Load4(a+20));
        if (triData.hasTangents) {
            triData.tangents[i] = asfloat(Geometry.Load3(a+36));
            triData.bitangents[i] = asfloat(Geometry.Load3(a+48));
        }
        if (triData.hasPositions)
            triData.positions[i] = asfloat(Geometry.Load3(offsets.x+ix[i]*counts.z));
    }
    return EvaluateMaterialTriangle(binding,material,triData,instance,weights,rayObject,rayOffsetX,rayOffsetY,
        rayScale,viewDistance,worldToObject,objectToWorld,materialPolicy,warpFixEnabled,shadowEnabled,mipBias,
        projectionRow,worldPosition,projectionNoise,raw,rawUsed,coat,shadow NATIVE_SPECIALIZED_ARG);
}

#endif
