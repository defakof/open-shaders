#pragma once
#include "NativeLegacyMaterialParameters.h"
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
        const auto env=[&](float scale,bool mask) {
            if(std::isfinite(scale)) { result.environmentScale=scale; result.environmentUsesMask=mask; }
        };
        switch(material.GetFeature()) {
        case Feature::kEnvironmentMap: {
            const auto& e=static_cast<const RE::BSLightingShaderMaterialEnvmap&>(material);
            env(e.envMapScale,bool(e.envMaskTexture));
            break;
        }
        case Feature::kEye: {
            const auto& e=static_cast<const RE::BSLightingShaderMaterialEye&>(material);
            env(e.envMapScale,bool(e.envMaskTexture));
            break;
        }
        case Feature::kMultilayerParallax: {
            result.multilayerDeclared=true;
            const auto& layer=static_cast<const RE::BSLightingShaderMaterialMultiLayerParallax&>(material);
            const std::array<float,4> values{layer.parallaxLayerThickness,layer.parallaxRefractionScale,
                layer.parallaxInnerLayerUScale,layer.parallaxInnerLayerVScale};
            if(std::all_of(values.begin(),values.end(),[](float v){return std::isfinite(v);})) result.multilayer=values;
            if(layer.layerTexture) {
                if(const char* path=layer.layerTexture->name.c_str(); path && std::string_view(path).size()<=1024u)
                    result.layerPath=path;
            }
            // CommonLib versions use different capitalization for this member;
            // only the declared field is read, never an assumed raw offset.
            [&]<class Layer>(const Layer& source) {
                if constexpr(requires { source.envmapScale; source.envMaskTexture; })
                    env(source.envmapScale,bool(source.envMaskTexture));
                else if constexpr(requires { source.envMapScale; source.envMaskTexture; })
                    env(source.envMapScale,bool(source.envMaskTexture));
            }(layer);
            break;
        }
        default: break;
        }
        return result;
    }
}
