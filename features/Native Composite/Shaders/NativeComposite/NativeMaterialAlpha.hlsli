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
float4 NativeAuthoredCubeDirection(uint index,float3 d,float mip)
{
    float3 a=abs(d);
    float2 uv; uint face;
    if(a.x>=a.y && a.x>=a.z) {
        face=d.x>=0.0?0u:1u; uv=float2(d.x>=0.0?-d.z:d.z,-d.y)/max(a.x,1e-8);
    } else if(a.y>=a.z) {
        face=d.y>=0.0?2u:3u; uv=float2(d.x,d.y>=0.0?d.z:-d.z)/max(a.y,1e-8);
    } else {
        face=d.z>=0.0?4u:5u; uv=float2(d.z>=0.0?d.x:-d.x,-d.y)/max(a.z,1e-8);
    }
    return NativeAuthoredCubeFace(index,face,uv*0.5+0.5,mip);
}
bool AcceptAlpha(uint instance,uint primitive,float2 bary, uint instanceCount)
{
    if (instance>=instanceCount) return false;
    Binding binding=Bindings[instance];
    if (binding.materialIndex==0xffffffffu || (binding.flags & 1024u)==0u) return false;
    uint4 offsets=Geometry.Load4(instance*32), counts=Geometry.Load4(instance*32+16);
    if (offsets.z==0xffffffffu || (offsets.w!=36u && offsets.w!=60u) || primitive>=counts.y/3u) return false;
    MaterialRecord material=MaterialRecords[binding.materialIndex];
    if (any(material.identity.xy!=binding.identity) || any(material.identity.zw!=binding.revision) || material.textures[0].x==0xffffffffu) return false;
    uint3 ix=Geometry.Load3(offsets.y+primitive*12u);
    if (any(ix>=counts.x)) return false;
    float3 weights=float3(1.0-bary.x-bary.y,bary);
    float2 uv=0;
    [unroll] for (uint i=0;i<3u;++i)
        uv+=weights[i]*asfloat(Geometry.Load2(offsets.z+ix[i]*offsets.w+12u));
    uv=uv*material.uv[0].zw+material.uv[0].xy;
    float alpha=Tex(material.textures[0].x,uv,material.properties.z).a;
    float threshold=float((binding.flags>>16)&255u)/255.0;
    uint comparison=(binding.flags>>24)&7u;
    return comparison==4u ? alpha>threshold : comparison==6u && alpha>=threshold;
}

#endif
