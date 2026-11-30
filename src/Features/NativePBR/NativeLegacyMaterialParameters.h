#pragma once
#include <array>
#include <cmath>
#include <optional>
#include <string>

namespace NativePBR
{
    // Original authored scalar evidence. An absent value is not a zero value.
    struct LegacyMaterialParameters
    {
        // Specular RGB, shininess, intensity.
        std::optional<std::array<float,5>> specular;
        std::optional<float> environmentScale;
        bool environmentUsesMask=false;
        bool environmentDeclared=false, eyeMaterial=false;
        std::string environmentCubePath;
        bool multilayerDeclared=false;
        // Layer thickness, refraction scale, independent U/V scale.
        std::optional<std::array<float,4>> multilayer;
        std::string layerPath;
        bool operator==(const LegacyMaterialParameters&) const = default;
        bool IsFinite() const
        {
            if(specular) for(float v:*specular) if(!std::isfinite(v)) return false;
            if(multilayer) for(float v:*multilayer) if(!std::isfinite(v)) return false;
            return !environmentScale || std::isfinite(*environmentScale);
        }
    };
}
