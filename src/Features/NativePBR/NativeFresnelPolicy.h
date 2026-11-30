#pragma once

#include <array>
#include <cstdint>

namespace NativePBR
{
    // Immutable material-frame snapshot. Vanilla Fresnel remains an independent
    // shared user feature, while NativePBR owns its application to native BRDFs.
    // Match two float4 constant-buffer registers in each material consumer.
    // This is also stored in CPU-only MaterialFrame. The enclosing GPU
    // constant-buffer layouts enforce register offsets with static_asserts;
    // imposing 16-byte object alignment here only introduces CPU padding.
    struct FresnelPolicy
    {
        // Enabled, CM F0 multiplier, minimum F0, roughness multiplier.
        std::array<float,4> controls{0.0f,1.0f,0.02f,1.0f};
        // Base F0 multiplier, specular roughness blend, cubemap F0 multiplier,
        // eye special handling. Authored specular/cubemap inputs have independent
        // availability; these settings do not certify that evidence exists.
        std::array<float,4> scalars{0.32f,1.0f,1.0f,1.0f};
    };
    static_assert(sizeof(FresnelPolicy)==32);
    static_assert(alignof(FresnelPolicy)==alignof(float));
}
