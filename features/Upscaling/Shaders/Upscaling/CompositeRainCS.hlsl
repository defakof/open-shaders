#define COMPUTESHADER

#if defined(NATIVE_RAIN)
#include "Common/ColorSpaces.hlsli"
#else
#include "Common/Color.hlsli"
#endif

Texture2D<float4> RainLayer : register(t0);
RWTexture2D<float4> Scene : register(u0);

cbuffer CompositeData : register(b0)
{
	uint SceneLinear;
	#if defined(NATIVE_RAIN)
	uint LinearLighting;
	uint ACEScg;
	uint Padding;
	#else
	uint3 Padding;
	#endif
};

[numthreads(8, 8, 1)] void main(uint2 pixel : SV_DispatchThreadID) {
	uint2 outputSize;
	Scene.GetDimensions(outputSize.x, outputSize.y);
	if (any(pixel >= outputSize))
		return;
	float4 rain = RainLayer.Load(int3(pixel, 0));
	if (!any(rain))
		return;
	float4 scene = Scene[pixel];
	#if defined(NATIVE_RAIN)
	// Same color-domain conversion as Color::SceneLinearToGamma/SceneGammaToLinear,
	// with explicit parameters instead of the DX11 global constant buffer.
	float3 background = scene.rgb;
	if (SceneLinear) {
		if (LinearLighting && ACEScg)
			background = AP1TosRGB(background);
		background = (LinearLighting ? sign(background) : float3(1.0, 1.0, 1.0)) * pow(abs(background), 1.0 / 1.6);
	}
	float3 color = background * (1.0 - rain.a) + rain.rgb;
	if (SceneLinear) {
		color = (LinearLighting ? sign(color) : float3(1.0, 1.0, 1.0)) * pow(abs(color), 1.6);
		if (LinearLighting && ACEScg)
			color = sRGBToAP1(color);
	}
	scene.rgb = color;
	#else
	float3 background = SceneLinear ? Color::SceneLinearToGamma(scene.rgb) : scene.rgb;
	float3 color = background * (1.0 - rain.a) + rain.rgb;
	scene.rgb = SceneLinear ? Color::SceneGammaToLinear(color) : color;
	#endif
	scene.a = rain.a + scene.a * (1.0 - rain.a);
	Scene[pixel] = scene;
}
