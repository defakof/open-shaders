#pragma once
#include <array>
namespace NativePBR
{
    // Immutable CPU weather, cell water heights and native static coverage. No engine GPU views.
    struct alignas(16) WetnessPolicy
    {
        // evidence.z identifies the authored interior-cell water domain.
        std::array<float,4> rain{}, puddles{}, evidence{};
        // max shore, shore range, minimum exterior cell X/Y (4096 world units).
        std::array<float,4> shore{};
        // x=absolute water height, y=1 water / 2 dry / 0 unavailable.
        // Interior domain uses row zero for the authored cell water plane.
        std::array<std::array<float,4>,25> waterCells{};
        // Complete prepared static tile XY bounds. Zero extent is unavailable.
        std::array<std::array<float,4>,9> skyTiles{};
        // Immutable animation inputs, sampled from CPU weather only.
        // Time, grid reciprocal, interval reciprocal, precipitation probability.
        std::array<float,4> impact{};
        // Ripple strength, radius, breadth, lifetime reciprocal.
        std::array<float,4> ripple{};
        // Splash lifetime, strength, minimum/maximum radius.
        std::array<float,4> splash{};
        // Rain amount, event density, drop size, speed.
        std::array<float,4> wallA{};
        // Layering, normal strength, water coverage, darkening.
        std::array<float,4> wallB{};
        // Trail length, effect range, enabled, reserved.
        std::array<float,4> wallC{};
        bool Enabled() const { return rain[0]>0.5f; }
    };
    static_assert(sizeof(WetnessPolicy)==704);
}
