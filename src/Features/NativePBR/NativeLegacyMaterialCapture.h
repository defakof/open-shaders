#pragma once
#include "NativeLegacyMaterialParameters.h"
#include "NativeTextureSubstitution.h"
#include "RE/B/BSLightingShaderMaterialBase.h"
#include "RE/B/BSLightingShaderMaterialEnvmap.h"
#include "RE/B/BSLightingShaderMaterialEye.h"
#include "RE/B/BSLightingShaderMaterialMultiLayerParallax.h"
#include "RE/B/BSShaderProperty.h"
#include "RE/N/NiSourceTexture.h"
#include <algorithm>
#include <string_view>

namespace NativePBR
{
    // Run only while the engine material is valid. No engine resource pointer
    // crosses the immutable source publication boundary.
    inline LegacyMaterialParameters CaptureLegacyMaterial(const RE::BSLightingShaderMaterialBase& material,uint64_t flags)
    {
        using Feature=RE::BSShaderMaterial::Feature;
        using Flag=RE::BSShaderProperty::EShaderPropertyFlag;
        LegacyMaterialParameters result;
        if(flags&static_cast<uint64_t>(Flag::kMenuScreen)) return result;
        if(flags&static_cast<uint64_t>(Flag::kSpecular)) {
            const auto& color=material.specularColor;
            const std::array<float,5> values{color.red,color.green,color.blue,material.specularPower,material.specularColorScale};
            if(std::all_of(values.begin(),values.end(),[](float v){return std::isfinite(v);})) result.specular=values;
        }
        constexpr uint64_t kEnvironmentMapping=1ull<<7u; // SLSF1_Environment_Mapping
        result.environmentDeclared=(flags&kEnvironmentMapping)!=0;
        const auto env=[&](float scale,bool mask) {
            result.environmentDeclared=true;
            if(std::isfinite(scale)) { result.environmentScale=scale; result.environmentUsesMask=mask; }
        };
        // Capture the actual bound image name when the CommonLib material
        // exposes it. Do not retain engine pointers or inspect DX11 views.
        const auto cube=[&]<class E>(const E& source) {
            const auto read=[&](const auto& texture) {
                const auto path=OriginalMaterialTexturePath(material,texture,5);
                if(!path.empty() && path.size()<=1024u) result.environmentCubePath=path;
            };
            if constexpr(requires { source.envTexture->name.c_str(); }) read(source.envTexture);
            else if constexpr(requires { source.envMapTexture->name.c_str(); }) read(source.envMapTexture);
            else if constexpr(requires { source.envmapTexture->name.c_str(); }) read(source.envmapTexture);
            else if constexpr(requires { source.environmentMapTexture->name.c_str(); }) read(source.environmentMapTexture);
        };
        switch(material.GetFeature()) {
        case Feature::kEnvironmentMap: {
            const auto& e=static_cast<const RE::BSLightingShaderMaterialEnvmap&>(material);
            env(e.envMapScale,bool(e.envMaskTexture));
            cube(e);
            break;
        }
        case Feature::kEye: {
            const auto& e=static_cast<const RE::BSLightingShaderMaterialEye&>(material);
            result.eyeMaterial=true;
            env(e.envMapScale,bool(e.envMaskTexture));
            cube(e);
            break;
        }
        case Feature::kMultilayerParallax: {
            result.multilayerDeclared=true;
            const auto& layer=static_cast<const RE::BSLightingShaderMaterialMultiLayerParallax&>(material);
            const std::array<float,4> values{layer.parallaxLayerThickness,layer.parallaxRefractionScale,
                layer.parallaxInnerLayerUScale,layer.parallaxInnerLayerVScale};
            if(std::all_of(values.begin(),values.end(),[](float v){return std::isfinite(v);})) result.multilayer=values;
            if(const auto path=OriginalMaterialTexturePath(material,layer.layerTexture,6); !path.empty() && path.size()<=1024u)
                result.layerPath=path;
            // CommonLib versions use different capitalization for this member;
            // only the declared field is read, never an assumed raw offset.
            [&]<class Layer>(const Layer& source) {
                if constexpr(requires { source.envmapScale; source.envMaskTexture; })
                    env(source.envmapScale,bool(source.envMaskTexture));
                else if constexpr(requires { source.envMapScale; source.envMaskTexture; })
                    env(source.envMapScale,bool(source.envMaskTexture));
            }(layer);
            cube(layer);
            break;
        }
        default: break;
        }
        return result;
    }
}
