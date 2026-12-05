#ifndef NATIVE_MATERIAL_ALPHA_HLSLI
#define NATIVE_MATERIAL_ALPHA_HLSLI
struct MaterialRecord {
    uint4 textures[4]; float4 uv[2]; float4 base; float4 coat; float4 surface;
    float4 projected; float4 coatColor; float4 subsurfaceColor; float4 fuzzColor;
    float4 thinSurface; float4 glint; float4 projectedGlint;
    uint4 properties; uint4 identity; uint4 controls;
};
struct Binding { uint2 identity; uint2 revision; uint materialIndex; uint flags; };
ByteAddressBuffer Geometry : register(NATIVE_GEOMETRY_REGISTER);
StructuredBuffer<MaterialRecord> MaterialRecords : register(NATIVE_RECORD_REGISTER);
StructuredBuffer<Binding> Bindings : register(NATIVE_BINDING_REGISTER);
Texture2DArray<float4> Textures[512] : register(NATIVE_TEXTURE_REGISTER);
#if defined(NATIVE_CHARACTER_REFLECTION)
ByteAddressBuffer CharacterPositions : register(t0, space1);
ByteAddressBuffer CharacterIndices : register(t1, space1);
StructuredBuffer<MaterialRecord> CharacterMaterialRecords : register(t2, space1);
StructuredBuffer<Binding> CharacterBindings : register(t3, space1);
Texture2DArray<float4> CharacterTextures[512] : register(t4, space1);
ByteAddressBuffer CharacterMoverGeometry : register(t516, space1);
ByteAddressBuffer PlayerPositions : register(t517, space1);
ByteAddressBuffer PlayerIndices : register(t518, space1);
cbuffer PlayerGeometryInputs : register(b1,space1) { uint PlayerVertexCount; uint PlayerTriangleCount; uint PlayerPartCount; };
static const uint NativeTextureIndexLimit = 1024u;
#else
static const uint NativeTextureIndexLimit = 512u;
#endif
SamplerState ClampClamp : register(s0);
SamplerState ClampWrap : register(s1);
SamplerState WrapClamp : register(s2);
SamplerState WrapWrap : register(s3);
float4 TexLevel(uint index, float2 uv, uint mode, float mip)
{
#if defined(NATIVE_CHARACTER_REFLECTION)
    if (index >= 512u) {
        uint characterSlot = NonUniformResourceIndex(index - 512u);
        if (mode == 0u) return CharacterTextures[characterSlot].SampleLevel(ClampClamp, float3(uv,0), mip);
        if (mode == 1u) return CharacterTextures[characterSlot].SampleLevel(ClampWrap, float3(uv,0), mip);
        if (mode == 2u) return CharacterTextures[characterSlot].SampleLevel(WrapClamp, float3(uv,0), mip);
        return CharacterTextures[characterSlot].SampleLevel(WrapWrap, float3(uv,0), mip);
    }
#endif
    uint slot = NonUniformResourceIndex(index);
    if (mode == 0u) return Textures[slot].SampleLevel(ClampClamp, float3(uv,0), mip);
    if (mode == 1u) return Textures[slot].SampleLevel(ClampWrap, float3(uv,0), mip);
    if (mode == 2u) return Textures[slot].SampleLevel(WrapClamp, float3(uv,0), mip);
    return Textures[slot].SampleLevel(WrapWrap, float3(uv,0), mip);
}
float4 Tex(uint index, float2 uv, uint mode)
{
    return TexLevel(index, uv, mode, 0.0);
}
// Authored cubes share the material texture namespace as six-slice array
// views, retaining the exact DDS face order and authored mip chain. The
// scene environment remains a separate NativeCubemaps TextureCube resource.
bool NativeAuthoredCubeDimensions(uint index,out uint width,out uint levels)
{
    width=0u; levels=0u;
    if(index>=NativeTextureIndexLimit) return false;
    uint height,layers;
#if defined(NATIVE_CHARACTER_REFLECTION)
    if(index>=512u)
        CharacterTextures[NonUniformResourceIndex(index-512u)].GetDimensions(0u,width,height,layers,levels);
    else
#endif
        Textures[NonUniformResourceIndex(index)].GetDimensions(0u,width,height,layers,levels);
    return width>0u && width==height && layers==6u && levels>0u;
}
float4 NativeAuthoredCubeFace(uint index,uint face,float2 uv,float mip)
{
#if defined(NATIVE_CHARACTER_REFLECTION)
    if(index>=512u)
        return CharacterTextures[NonUniformResourceIndex(index-512u)].SampleLevel(ClampClamp,float3(uv,face),mip);
#endif
    return Textures[NonUniformResourceIndex(index)].SampleLevel(ClampClamp,float3(uv,face),mip);
}
void NativeCubeProject(float3 d,out uint face,out float2 uv)
{
    float3 a=abs(d);
    if(a.x>=a.y && a.x>=a.z) {
        face=d.x>=0.0?0u:1u; uv=float2(d.x>=0.0?-d.z:d.z,-d.y)/max(a.x,1e-8);
    } else if(a.y>=a.z) {
        face=d.y>=0.0?2u:3u; uv=float2(d.x,d.y>=0.0?d.z:-d.z)/max(a.y,1e-8);
    } else {
        face=d.z>=0.0?4u:5u; uv=float2(d.z>=0.0?d.x:-d.x,-d.y)/max(a.z,1e-8);
    }
    uv=uv*0.5+0.5;
}
float3 NativeCubeUnproject(uint face,float2 uv)
{
    float2 p=uv*2.0-1.0;
    if(face==0u) return float3(1,-p.y,-p.x);
    if(face==1u) return float3(-1,-p.y,p.x);
    if(face==2u) return float3(p.x,1,p.y);
    if(face==3u) return float3(p.x,-1,-p.y);
    if(face==4u) return float3(p.x,-p.y,1);
    return float3(-p.x,-p.y,-1);
}
float4 NativeCubeTexel(uint index,uint face,int2 texel,uint mip)
{
#if defined(NATIVE_CHARACTER_REFLECTION)
    if(index>=512u)
        return CharacterTextures[NonUniformResourceIndex(index-512u)].Load(int4(texel,int(face),int(mip)));
#endif
    return Textures[NonUniformResourceIndex(index)].Load(int4(texel,int(face),int(mip)));
}
float4 NativeCubeSeamTap(uint index,uint face,int2 texel,uint extent,uint mip)
{
    int last=int(extent)-1;
    if(all(texel>=0) && all(texel<=last)) return NativeCubeTexel(index,face,texel,mip);
    // Reproject a tap beyond the selected face to the neighboring DDS face.
    // Corners use the same deterministic major-axis rule as the initial lookup.
    uint adjacent; float2 uv;
    NativeCubeProject(NativeCubeUnproject(face,(float2(texel)+0.5)/float(extent)),adjacent,uv);
    return NativeCubeTexel(index,adjacent,clamp(int2(floor(uv*float(extent))),0,last),mip);
}
float4 NativeCubeBilinear(uint index,uint face,float2 uv,uint width,uint mip)
{
    uint extent=max(1u,width>>mip);
    float2 pos=uv*float(extent)-0.5;
    int2 cell=int2(floor(pos));
    if(all(cell>=0) && all(cell+1<int(extent)))
        return NativeAuthoredCubeFace(index,face,uv,float(mip));
    float2 f=frac(pos);
    float4 top=lerp(NativeCubeSeamTap(index,face,cell,extent,mip),
        NativeCubeSeamTap(index,face,cell+int2(1,0),extent,mip),f.x);
    float4 bottom=lerp(NativeCubeSeamTap(index,face,cell+int2(0,1),extent,mip),
        NativeCubeSeamTap(index,face,cell+int2(1,1),extent,mip),f.x);
    return lerp(top,bottom,f.y);
}
// Project adjacent reflection rays onto the center face, even when they
// cross a seam. This is the local derivative of the cube's face mapping;
// filtering itself still reprojects out-of-face taps through the DDS array.
float2 NativeCubeFaceUV(uint face,float3 d)
{
    float denominator=face<2u?abs(d.x):(face<4u?abs(d.y):abs(d.z));
    float2 uv;
    if(face==0u) uv=float2(-d.z,-d.y);
    else if(face==1u) uv=float2(d.z,-d.y);
    else if(face==2u) uv=float2(d.x,d.z);
    else if(face==3u) uv=float2(d.x,-d.z);
    else if(face==4u) uv=float2(d.x,-d.y);
    else uv=float2(-d.x,-d.y);
    return uv/max(denominator,1e-6)*0.5+0.5;
}
float NativeAuthoredCubeMip(float3 direction,float3 directionX,float3 directionY,uint width,float bias)
{
    uint face; float2 uv;
    NativeCubeProject(direction,face,uv);
    float2 dx=(NativeCubeFaceUV(face,directionX)-uv)*float(width);
    float2 dy=(NativeCubeFaceUV(face,directionY)-uv)*float(width);
    float footprint=max(dot(dx,dx),dot(dy,dy));
    return isfinite(footprint)?0.5*log2(max(footprint,1e-8))+bias:bias;
}
float4 NativeAuthoredCubeDirection(uint index,float3 d,float mip,uint width,uint levels)
{
    uint face; float2 uv;
    NativeCubeProject(d,face,uv);
    mip=clamp(mip,0.0,float(levels-1u));
    uint lo=uint(floor(mip)),hi=min(lo+1u,levels-1u);
    float4 first=NativeCubeBilinear(index,face,uv,width,lo);
    if(lo==hi || frac(mip)==0.0) return first;
    return lerp(first,NativeCubeBilinear(index,face,uv,width,hi),frac(mip));
}
// Distinguish a known cutout from absent material/geometry evidence.
// Existing visibility consumers retain their bool wrapper; exposure can
// explicitly refuse to certify an open sky on an unresolved alpha hit.
static const uint NativeAlphaUnknown=0u, NativeAlphaRejected=1u, NativeAlphaAccepted=2u;
uint NativeClassifyAlpha(uint instance,uint primitive,float2 bary,uint instanceCount)
{
    if(instance>=instanceCount || !all(isfinite(bary))) return NativeAlphaUnknown;
    Binding binding=Bindings[instance];
    if(binding.materialIndex==0xffffffffu || (binding.flags&1024u)==0u) return NativeAlphaUnknown;
    uint4 offsets=Geometry.Load4(instance*32),counts=Geometry.Load4(instance*32+16);
    if(offsets.z==0xffffffffu || (offsets.w!=36u && offsets.w!=60u) || primitive>=counts.y/3u)
        return NativeAlphaUnknown;
    MaterialRecord material=MaterialRecords[binding.materialIndex];
    if(any(material.identity.xy!=binding.identity) || any(material.identity.zw!=binding.revision) ||
       material.textures[0].x>=NativeTextureIndexLimit) return NativeAlphaUnknown;
    uint comparison=(binding.flags>>24)&7u;
    if(comparison!=4u && comparison!=6u) return NativeAlphaUnknown;
    uint3 ix=Geometry.Load3(offsets.y+primitive*12u);
    if(any(ix>=counts.x)) return NativeAlphaUnknown;
    float3 weights=float3(1.0-bary.x-bary.y,bary);
    float2 uv=0;
    [unroll] for(uint i=0u;i<3u;++i)
        uv+=weights[i]*asfloat(Geometry.Load2(offsets.z+ix[i]*offsets.w+12u));
    uv=uv*material.uv[0].zw+material.uv[0].xy;
    if(!all(isfinite(uv))) return NativeAlphaUnknown;
    float alpha=Tex(material.textures[0].x,uv,material.properties.z).a;
    if(!isfinite(alpha)) return NativeAlphaUnknown;
    float threshold=float((binding.flags>>16)&255u)/255.0;
    bool accepted=comparison==4u?alpha>threshold:alpha>=threshold;
    return accepted?NativeAlphaAccepted:NativeAlphaRejected;
}
bool AcceptAlpha(uint instance,uint primitive,float2 bary,uint instanceCount)
{
    return NativeClassifyAlpha(instance,primitive,bary,instanceCount)==NativeAlphaAccepted;
}

#endif
