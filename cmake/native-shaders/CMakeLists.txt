cmake_minimum_required(VERSION 3.25)
project(NativeShaderValidation LANGUAGES NONE)

# Reuse production shader build commands without configuring the Skyrim plugin.
get_filename_component(
    NATIVE_SHADER_SOURCE_ROOT
    "${CMAKE_CURRENT_LIST_DIR}/../.."
    ABSOLUTE
)
set(NATIVE_SHADER_VALIDATION_FLAGS -WX)
add_custom_target(${PROJECT_NAME})
include("../DX12NativeShadow.cmake")
include("../DX12NativeComposite.cmake")
if(NOT TARGET DX12NativeShadowDXIL OR NOT TARGET DX12NativeCompositeDXIL)
    message(FATAL_ERROR "DXC is required for native shader validation")
endif()
add_custom_target(
    native_shader_validation
    ALL
    DEPENDS DX12NativeShadowDXIL DX12NativeCompositeDXIL
)

file(WRITE "${CMAKE_CURRENT_BINARY_DIR}/runtime-dxil.txt" "")
foreach(_output IN LISTS _shadow_outputs _native_composite_outputs)
    file(RELATIVE_PATH _relative "${CMAKE_CURRENT_BINARY_DIR}" "${_output}")
    file(APPEND "${CMAKE_CURRENT_BINARY_DIR}/runtime-dxil.txt" "${_relative}\n")
endforeach()

# Compile the v2 producer/consumer storage primitives in isolation. This
# deliberately does not stage a runtime DXIL file or activate a second pool.
set(_specialized_test "${NATIVE_SHADER_SOURCE_ROOT}/tests/shaders/NativeSpecializedMaterialValidation.hlsl")
set(_specialized_include "${NATIVE_SHADER_SOURCE_ROOT}/features/Native Composite/Shaders/NativeComposite")
set(_specialized_outputs)
foreach(_entry IN ITEMS publishMain readMain)
    set(_out "${CMAKE_CURRENT_BINARY_DIR}/SpecializedMaterial-${_entry}.dxil")
    add_custom_command(
        OUTPUT "${_out}"
        COMMAND "${NATIVE_SHADOW_DXC}" -T cs_6_5 -E ${_entry} -HV 2021 -O3 -WX -Ges -Gis
            -I "${_specialized_include}" -Fo "${_out}" "${_specialized_test}"
        DEPENDS "${_specialized_test}" "${_specialized_include}/NativeSpecializedMaterial.hlsli"
        VERBATIM
    )
    list(APPEND _specialized_outputs "${_out}")
endforeach()
add_custom_target(native_specialized_material_validation DEPENDS ${_specialized_outputs})
add_dependencies(native_shader_validation native_specialized_material_validation)

# Build the actual screen evaluator with v2 output in isolation. This is not
# staged or bound by the runtime until the synchronized consumer switch.
set(_specialized_screen "${_specialized_include}/NativePBRProbe.hlsl6")
set(_specialized_screen_out "${CMAKE_CURRENT_BINARY_DIR}/SpecializedMaterial-screen.dxil")
add_custom_command(
    OUTPUT "${_specialized_screen_out}"
    COMMAND "${NATIVE_SHADOW_DXC}" -T cs_6_5 -E screenMain -HV 2021 -O3 -WX -Ges -Gis
        -D NATIVE_SPECIALIZED_V2_PRODUCER=1 -I "${NATIVE_SHADER_SOURCE_ROOT}/package/Shaders"
        -Fo "${_specialized_screen_out}" "${_specialized_screen}"
    DEPENDS "${_specialized_screen}" ${_full_native_local_deps} ${_full_native_common_deps}
    VERBATIM
)
add_custom_target(native_specialized_screen_validation DEPENDS "${_specialized_screen_out}")
add_dependencies(native_shader_validation native_specialized_screen_validation)

# Compile procedural material fixtures; compilation is not GPU execution.
foreach(_material IN ITEMS Snow Ice)
    set(_test "${NATIVE_SHADER_SOURCE_ROOT}/tests/shaders/Native${_material}MaterialValidation.hlsl")
    set(_out "${CMAKE_CURRENT_BINARY_DIR}/Native${_material}MaterialValidation.dxil")
    add_custom_command(
        OUTPUT "${_out}"
        COMMAND "${NATIVE_SHADOW_DXC}" -T cs_6_5 -E main -HV 2021 -O3 -WX -Ges -Gis
            -I "${_specialized_include}" -Fo "${_out}" "${_test}"
        DEPENDS "${_test}" "${_specialized_include}/NativeSnowMaterial.hlsli"
            "${_specialized_include}/NativeIceMaterial.hlsli" "${_specialized_include}/NativeProceduralMaterial.hlsli"
        VERBATIM
    )
    add_custom_target(native_${_material}_material_validation DEPENDS "${_out}")
    add_dependencies(native_shader_validation native_${_material}_material_validation)
endforeach()

set(_snow_brdf_test "${NATIVE_SHADER_SOURCE_ROOT}/tests/shaders/NativeSnowBRDFValidation.hlsl")
set(_snow_brdf_out "${CMAKE_CURRENT_BINARY_DIR}/NativeSnowBRDFValidation.dxil")
add_custom_command(
    OUTPUT "${_snow_brdf_out}"
    COMMAND "${NATIVE_SHADOW_DXC}" -T cs_6_5 -E main -HV 2021 -O3 -WX -Ges -Gis
        -I "${_specialized_include}" -Fo "${_snow_brdf_out}" "${_snow_brdf_test}"
    DEPENDS "${_snow_brdf_test}" "${_specialized_include}/NativeSnowBRDF.hlsli"
    VERBATIM
)
add_custom_target(native_snow_brdf_shader_validation DEPENDS "${_snow_brdf_out}")
add_dependencies(native_shader_validation native_snow_brdf_shader_validation)
