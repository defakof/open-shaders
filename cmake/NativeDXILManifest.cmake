# Runtime DXIL names shared by the compiler, staging, deployment and packaging.
set(NATIVE_COMPOSITE_SHADER_NAMES
    NativePBRProbe
    NativePBRScreenProbeV2
    NativeSnowCoverageBake
    DirectLightingV2
    NativeFogRadiance
    NativeDiffuseSH
    NativeIndirectLightingV2
    NativeCubemapHistory
    NativeCubemapDetectLighting
    NativeCubemapFilter
    NativeWaterSSR
    CompositeFullNative
    NativeRCAS
    NativeRainComposite
    NativeISRefraction
    CompositeNativeForward
)
set(NATIVE_DXIL_RELATIVE_PATHS "DX12NativeScene/CharacterSkinning.dxil")
foreach(_native_shader IN LISTS NATIVE_COMPOSITE_SHADER_NAMES)
    list(APPEND NATIVE_DXIL_RELATIVE_PATHS "NativeComposite/${_native_shader}.dxil")
endforeach()
