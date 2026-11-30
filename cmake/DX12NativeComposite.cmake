# Native Composite uses the same DXC compiler and shader delivery as Native Scene.
if(NATIVE_SHADOW_DXC)
    set(_native_composite_source
        "${NATIVE_SHADER_SOURCE_ROOT}/features/Native Composite/Shaders/NativeComposite/CompositeOffload.hlsl6"
    )
    set(_native_composite_flags
        "${NATIVE_SHADER_SOURCE_ROOT}/package/Shaders/Common/NativeCompositeFlags.hlsli"
    )
    set(_native_composite_dir "${CMAKE_CURRENT_BINARY_DIR}/NativeComposite")
    set(_native_composite_dxil "${_native_composite_dir}/CompositeOffload.dxil")
    set(_native_composite_outputs "${_native_composite_dxil}")
    set(_rt_composite_source
        "${NATIVE_SHADER_SOURCE_ROOT}/features/Native Composite/Shaders/NativeComposite/CompositeRT.hlsl6"
    )
    foreach(_quality IN ITEMS Quality Performance)
        if(_quality STREQUAL "Quality")
            set(_quality_id 1)
        else()
            set(_quality_id 3)
        endif()
        set(_rt_dxil "${_native_composite_dir}/CompositeRT${_quality}.dxil")
        add_custom_command(
            OUTPUT "${_rt_dxil}"
            COMMAND
                ${CMAKE_COMMAND} -E make_directory "${_native_composite_dir}"
            COMMAND
                "${NATIVE_SHADOW_DXC}" -T cs_6_5 -E main -HV 2021 -O3
                ${NATIVE_SHADER_VALIDATION_FLAGS} -Ges -Gis -D
                NATIVE_RT_QUALITY=${_quality_id} -I
                "${NATIVE_SHADER_SOURCE_ROOT}/package/Shaders" -Fo "${_rt_dxil}"
                "${_rt_composite_source}"
            DEPENDS
                "${_rt_composite_source}"
                ${_shadow_contracts}
                "${_native_composite_flags}"
            VERBATIM
        )
        list(APPEND _native_composite_outputs "${_rt_dxil}")
    endforeach()
    add_custom_command(
        OUTPUT "${_native_composite_dxil}"
        COMMAND ${CMAKE_COMMAND} -E make_directory "${_native_composite_dir}"
        COMMAND
            "${NATIVE_SHADOW_DXC}" -T cs_6_5 -E main -HV 2021 -O3
            ${NATIVE_SHADER_VALIDATION_FLAGS} -Ges -Gis -I
            "${NATIVE_SHADER_SOURCE_ROOT}/package/Shaders" -Fo
            "${_native_composite_dxil}" "${_native_composite_source}"
        DEPENDS
            "${_native_composite_source}"
            "${_shadow_offload_contract}"
            "${_native_composite_flags}"
        VERBATIM
    )
    # Full Native shader producers extend, rather than replace, the shadow paths.
    set(_full_native_source_dir
        "${NATIVE_SHADER_SOURCE_ROOT}/features/Native Composite/Shaders/NativeComposite"
    )
    set(_full_native_common "${NATIVE_SHADER_SOURCE_ROOT}/package/Shaders")
    file(GLOB_RECURSE _full_native_common_deps CONFIGURE_DEPENDS
        "${_full_native_common}/Common/*.hlsli"
    )
    file(GLOB _full_native_local_deps CONFIGURE_DEPENDS
        "${_full_native_source_dir}/Native*.hlsli"
    )
    foreach(_shader IN ITEMS NativePBRProbe NativePBRScreenProbeV2 NativeSnowCoverageBake DirectLightingV2 NativeDiffuseSH NativeIndirectLightingV2 NativeCubemapHistory NativeCubemapDetectLighting NativeCubemapFilter NativeWaterSSR FullNativeReconstructionV2 CompositeFullNative NativeRCAS NativeRainComposite NativeISRefraction CompositeNativeForward)
        set(_full_native_entry main)
        set(_full_native_source "${_full_native_source_dir}/${_shader}.hlsl6")
        set(_full_native_defines)
        if(_shader STREQUAL "NativeRCAS")
            set(_full_native_source "${NATIVE_SHADER_SOURCE_ROOT}/features/Upscaling/Shaders/Upscaling/RCAS/RCAS.hlsl")
            set(_full_native_defines -D NATIVE_RCAS=1)
        elseif(_shader STREQUAL "NativeRainComposite")
            set(_full_native_source "${NATIVE_SHADER_SOURCE_ROOT}/features/Upscaling/Shaders/Upscaling/CompositeRainCS.hlsl")
            set(_full_native_defines -D NATIVE_RAIN=1)
        elseif(_shader STREQUAL "NativeISRefraction")
            set(_full_native_source "${_full_native_common}/ISRefraction.hlsl")
            set(_full_native_defines -D NATIVE_IS_REFRACTION=1)
        elseif(_shader STREQUAL "NativePBRScreenProbeV2")
            set(_full_native_source "${_full_native_source_dir}/NativePBRProbe.hlsl6")
            set(_full_native_entry screenMain)
            set(_full_native_defines -D NATIVE_SPECIALIZED_V2_PRODUCER=1)
        elseif(_shader STREQUAL "NativeSnowCoverageBake")
            set(_full_native_source "${_full_native_source_dir}/NativePBRProbe.hlsl6")
            set(_full_native_entry bakeSnowCoverage)
            set(_full_native_defines -D NATIVE_SNOW_COVERAGE_BAKE=1)
        elseif(_shader MATCHES "^(DirectLighting|NativeIndirectLighting|FullNativeReconstruction)V2$")
            set(_full_native_source "${_full_native_source_dir}/${CMAKE_MATCH_1}.hlsl6")
            set(_full_native_defines -D NATIVE_SPECIALIZED_V2_RUNTIME=1)
        elseif(_shader STREQUAL "NativeCubemapHistory")
            set(_full_native_source "${_full_native_source_dir}/NativeCubemapFilter.hlsl6")
            set(_full_native_entry historyMain)
        elseif(_shader STREQUAL "NativeCubemapDetectLighting")
            set(_full_native_source "${_full_native_source_dir}/NativeCubemapFilter.hlsl6")
            set(_full_native_entry detectMain)
        endif()
        set(_full_native_output "${_native_composite_dir}/${_shader}.dxil")
        add_custom_command(
            OUTPUT "${_full_native_output}"
            COMMAND ${CMAKE_COMMAND} -E make_directory "${_native_composite_dir}"
            COMMAND
                "${NATIVE_SHADOW_DXC}" -T cs_6_5 -E ${_full_native_entry} -HV 2021 -O3
                ${NATIVE_SHADER_VALIDATION_FLAGS} ${_full_native_defines} -Ges -Gis -I "${_full_native_common}"
                -Fo "${_full_native_output}" "${_full_native_source}"
            DEPENDS "${_full_native_source}" ${_full_native_local_deps} ${_full_native_common_deps}
            VERBATIM
        )
        list(APPEND _native_composite_outputs "${_full_native_output}")
    endforeach()
    add_custom_target(
        DX12NativeCompositeDXIL
        DEPENDS ${_native_composite_outputs}
    )
    add_dependencies(${PROJECT_NAME} DX12NativeCompositeDXIL)
    if(DEFINED AIO_DIR)
        set(_native_composite_aio_outputs)
        foreach(_dxil IN LISTS _native_composite_outputs)
            get_filename_component(_name "${_dxil}" NAME)
            set(_aio_dxil "${AIO_DIR}/Shaders/NativeComposite/${_name}")
            add_custom_command(
                OUTPUT "${_aio_dxil}"
                COMMAND
                    ${CMAKE_COMMAND} -E make_directory
                    "${AIO_DIR}/Shaders/NativeComposite"
                COMMAND
                    ${CMAKE_COMMAND} -E copy_if_different "${_dxil}"
                    "${_aio_dxil}"
                DEPENDS "${_dxil}"
                VERBATIM
            )
            list(APPEND _native_composite_aio_outputs "${_aio_dxil}")
        endforeach()
        add_custom_target(
            DX12NativeCompositeAIO
            DEPENDS ${_native_composite_aio_outputs}
        )
        add_dependencies(DX12NativeCompositeAIO DX12NativeCompositeDXIL)
        if(TARGET prepare_shaders)
            add_dependencies(DX12NativeCompositeAIO prepare_shaders)
        endif()
        if(TARGET PREPARE_AIO)
            add_dependencies(DX12NativeCompositeAIO PREPARE_AIO)
        endif()
    endif()
    install(
        FILES ${_native_composite_outputs}
        DESTINATION "Shaders/NativeComposite"
        COMPONENT Shaders
    )
endif()
