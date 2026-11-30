// Shared distortion contract: both native and engine evaluation use the same
// edge compression and user-controlled displacement.
float2 RefractionOffsetUV(float2 uv, float3 normal, float scale)
{
	float2 displaced = uv + float2(-1, 1) * (2 * (0.05 * scale * normal.z) * (normal.xy - 0.5));
	float2 clamped;
	clamped.x = displaced.x > 0.85 ? lerp(0.85, displaced.x, 0.78) : displaced.x;
	clamped.y = displaced.y > 0.85 ? lerp(0.85, displaced.y, 0.78) : displaced.y;
	clamped.x = displaced.x < 0.15 ? lerp(0.15, displaced.x, 0.78) : clamped.x;
	clamped.y = displaced.y < 0.15 ? lerp(0.15, displaced.y, 0.78) : clamped.y;
	return lerp(displaced, clamped, normal.z);
}

#if defined(NATIVE_IS_REFRACTION)
Texture2D<float4> Source : register(t0);
Texture2D<float4> Normals : register(t1);
RWTexture2D<float4> Destination : register(u0);
SamplerState LinearClamp : register(s0);
cbuffer RefractionParameters : register(b0)
{
	uint2 OutputExtent;
	uint2 RenderExtent;
	float2 RasterJitter;
	float RefractionScale;
	uint Pad;
};

// Reconstruct the engine's display-resolution normal field at its pixel centers.
// The mask snapshot contains only the actual render rectangle.
float4 ExpandedNormal(int2 pixel)
{
	pixel = clamp(pixel, int2(0, 0), int2(OutputExtent) - 1);
	float2 uv = (float2(pixel) + 0.5) / float2(OutputExtent);
	return Normals.SampleLevel(LinearClamp, uv - RasterJitter / float2(RenderExtent), 0);
}

float4 SampleExpandedNormal(float2 uv)
{
	float2 p = saturate(uv) * float2(OutputExtent) - 0.5;
	int2 base = int2(floor(p));
	float2 f = frac(p);
	return lerp(lerp(ExpandedNormal(base), ExpandedNormal(base + int2(1, 0)), f.x),
		lerp(ExpandedNormal(base + int2(0, 1)), ExpandedNormal(base + int2(1, 1)), f.x), f.y);
}

[numthreads(8, 8, 1)]
void main(uint2 pixel : SV_DispatchThreadID)
{
	if (any(pixel >= OutputExtent))
		return;
	float2 uv = (float2(pixel) + 0.5) / float2(OutputExtent);
	float4 original = Source.Load(int3(pixel, 0));
	float4 normal = ExpandedNormal(int2(pixel));
	float2 refractedUV = saturate(RefractionOffsetUV(uv, normal.xyz, RefractionScale));
	float mask = SampleExpandedNormal(refractedUV).w;
	Destination[pixel] = lerp(original, Source.SampleLevel(LinearClamp, refractedUV, 0), mask);
}
#else
#include "Common/Color.hlsli"
#include "Common/DummyVSTexCoord.hlsl"
#include "Common/FrameBuffer.hlsli"
#include "Common/SharedData.hlsli"

typedef VS_OUTPUT PS_INPUT;

struct PS_OUTPUT
{
	float4 Color: SV_Target0;
};

#if defined(PSHADER)
SamplerState Src0Sampler : register(s0);
SamplerState Src1Sampler : register(s1);

Texture2D<float4> Src0Tex : register(t0);
Texture2D<float4> Src1Tex : register(t1);

cbuffer PerGeometry : register(b2)
{
	float4 Tint : packoffset(c0);
};

float2 GetRefractedTexCoord(float2 texCoordOriginal, float3 normalOriginal)
{
	return FrameBuffer::GetDynamicResolutionAdjustedScreenPosition(RefractionOffsetUV(texCoordOriginal, normalOriginal, SharedData::RefractionScale));
}

PS_OUTPUT main(PS_INPUT input)
{
	PS_OUTPUT psout;

	float2 texCoordOriginal = FrameBuffer::GetDynamicResolutionAdjustedScreenPosition(input.TexCoord);

	float4 colorOriginal = Src0Tex.Sample(Src0Sampler, texCoordOriginal);
	// Retain the engine image-space destination/routing but do not distort twice.
	if (SharedData::NativeRefractionApplied) {
		psout.Color = colorOriginal;
		return psout;
	}
	float4 normalOriginal = Src1Tex.Sample(Src0Sampler, texCoordOriginal);

	float2 texCoordRefracted = GetRefractedTexCoord(input.TexCoord, normalOriginal.xyz);

	float refractedMask = Src1Tex.Sample(Src0Sampler, texCoordRefracted).w;
	float4 colorRefracted = Src0Tex.Sample(Src0Sampler, texCoordRefracted);
	float4 colorResulting = lerp(colorOriginal, colorRefracted, refractedMask);

	psout.Color.xyz = colorResulting.xyz;
	psout.Color.w = colorResulting.w;

	return psout;
}
#endif
#endif
