#pragma once
#include <array>
namespace NativePBR
{
    // Immutable CPU weather, cell water heights and native static coverage. No engine GPU views.
    struct alignas(16) WetnessPolicy
    {
        std::array<float,4> rain{}, puddles{}, evidence{};
        // max shore, shore range, minimum exterior cell X/Y (4096 world units).
        std::array<float,4> shore{};
        // x=absolute water height, y=1 water / 2 dry / 0 unavailable.
        std::array<std::array<float,4>,25> waterCells{};
        // Complete prepared static tile XY bounds. Zero extent is unavailable.
        std::array<std::array<float,4>,9> skyTiles{};
        bool Enabled() const { return rain[0]>0.5f; }
    };
    static_assert(sizeof(WetnessPolicy)==608);
}
