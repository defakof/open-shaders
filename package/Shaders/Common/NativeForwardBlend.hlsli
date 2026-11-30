#ifndef NATIVE_FORWARD_BLEND_HLSLI
#define NATIVE_FORWARD_BLEND_HLSLI

// Non-VR, forward-only MRT. The opaque v6 MRT layout is unchanged.
// Values are D3D11_BLEND enumerants supplied by the actual bound blend state.
#if defined(PSHADER) && defined(NATIVE_FORWARD_AFFINE) && !defined(DEFERRED) && !defined(RENDER_DEPTH)
cbuffer NativeForwardBlend : register(b13)
{
    uint NativeForwardSourceBlend;
    uint NativeForwardDestinationBlend;
    uint NativeForwardBlendEnabled;
    uint NativeForwardPad;
    float4 NativeForwardBlendFactor;
};
float3 NativeForwardTransmission(float4 source)
{
    if (!NativeForwardBlendEnabled)
        return 0.0;
    float3 transmission = 0.0;
    switch (NativeForwardDestinationBlend) {
    case 2u: transmission = 1.0; break; // ONE
    case 3u: transmission = source.rgb; break;
    case 4u: transmission = 1.0 - source.rgb; break;
    case 5u: transmission = source.a; break;
    case 6u: transmission = 1.0 - source.a; break;
    case 14u: transmission = NativeForwardBlendFactor.rgb; break;
    case 15u: transmission = 1.0 - NativeForwardBlendFactor.rgb; break;
    default: break; // ZERO; non-affine factors are not admitted by the draw owner.
    }
    // The source term of DEST_COLOR/INV_DEST_COLOR also depends on background.
    // Radiance is evaluated by the original blend state against a black origin.
    if (NativeForwardSourceBlend == 9u) transmission += source.rgb;
    if (NativeForwardSourceBlend == 10u) transmission -= source.rgb;
    return transmission;
}
#endif
#endif
