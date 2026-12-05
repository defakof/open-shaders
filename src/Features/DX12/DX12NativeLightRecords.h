#pragma once
#include <algorithm>
#include <array>
#include <cmath>
#include <span>
#include <vector>

namespace DX12Native
{
	/** @brief Absolute-position, linear-radiance input shared by native direct light consumers. */
	struct DirectPointLight
	{
		float3 position{}, radiance{};
		float radius = 0, sourceRadius = 0, fadeZone = 0;
		bool inverseSquare = false;
		bool spot = false;
		std::array<float, 16> worldToSpot{};  // Row-major, row-vector engine projection.
		bool castsShadow = true;  // Authored/runtime shadow type, not a raster slot assignment.
	};
	/** @brief Optional same-frame directional input. No claim of distant caster coverage. */
	struct DirectDirectionalLight
	{
		float4 direction{}, radiance{};  // direction.w: valid input; radiance.w: shadows not requested.
	};


    inline constexpr size_t kDirectLightRecordVectors = 7;
    using DirectLightRecord = std::array<float, 4>;

    inline bool ValidDirectLight(const DirectPointLight& light)
    {
        return std::isfinite(light.radius) && light.radius > 0 &&
            std::isfinite(light.position.x) && std::isfinite(light.position.y) && std::isfinite(light.position.z) &&
            std::isfinite(light.radiance.x) && std::isfinite(light.radiance.y) && std::isfinite(light.radiance.z) &&
            std::isfinite(light.sourceRadius) && std::isfinite(light.fadeZone) &&
            (!light.spot || std::ranges::all_of(light.worldToSpot, [](float v) { return std::isfinite(v); }));
    }

    inline std::array<DirectLightRecord, kDirectLightRecordVectors> PackDirectLightRecords(const DirectPointLight& light)
    {
        std::array<DirectLightRecord, kDirectLightRecordVectors> records{};
        records[0] = { light.position.x, light.position.y, light.position.z, light.radius };
        records[1] = { light.radiance.x, light.radiance.y, light.radiance.z, light.castsShadow ? 0.0f : 1.0f };
        records[2] = { light.sourceRadius, light.fadeZone, light.inverseSquare ? 1.0f : 0.0f, light.spot ? 1.0f : 0.0f };
        for (size_t row = 0; row < 4; ++row) {
            const size_t offset = row * 4;
            records[row + 3] = { light.worldToSpot[offset], light.worldToSpot[offset + 1], light.worldToSpot[offset + 2], light.worldToSpot[offset + 3] };
        }
        return records;
    }

    inline void AppendDirectLightRecords(std::vector<DirectLightRecord>& records, const DirectPointLight& light)
    {
        const auto packed = PackDirectLightRecords(light);
        records.insert(records.end(), packed.begin(), packed.end());
    }
}
