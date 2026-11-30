#pragma once
#include <array>
namespace NativePBR
{
    // Three shader registers of immutable CPU weather data; no engine GPU views.
    struct alignas(16) WetnessPolicy
    {
        std::array<float,4> rain{}, puddles{}, evidence{};
        bool Enabled() const { return rain[0]>0.5f; }
    };
    static_assert(sizeof(WetnessPolicy)==48);
}
