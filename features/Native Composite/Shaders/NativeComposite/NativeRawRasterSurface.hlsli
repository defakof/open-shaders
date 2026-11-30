#ifndef NATIVE_RAW_RASTER_SURFACE_HLSLI
#define NATIVE_RAW_RASTER_SURFACE_HLSLI
struct RawRasterSurface
{
    float2 uv, dx, dy;
    float4 color;
    float3 tangent, bitangent, normal;
    uint materialIndex, pixelDescriptor, vertexDescriptor, extraDescriptor, extraFeatureDescriptor;
    float alpha;
    uint2 drawIdentity;
    uint geometryOrdinal, materialOrdinal;
    uint auxiliaryKind;
    bool borrowedLandscape;
    float packedSnow;
    // Local evaluator state only; never part of the four ABI v6 attachments.
    // Material-frame policy; local evaluator state only, not raster MRT data.
    float4 fresnelControls, fresnelScalars;
    bool terrainVariation;
    float2 terrainOffset1,terrainOffset2;
    float terrainTapWeight;
    uint4 auxiliary;
    bool covered, front, valid;
};
#endif
