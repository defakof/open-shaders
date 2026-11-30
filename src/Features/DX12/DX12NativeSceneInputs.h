#pragma once

#include "DX12Resources.h"
#include "DX12NativeSnowCoverage.h"

#include <memory>
#include <unordered_map>
#include <vector>

namespace DX12Native
{
	struct PreparedMaterialFrame;
	// Immutable observation from the existing acceleration-owned geometry
	// binding. The copied topology witness prevents an unrelated shape from
	// consuming the observation when a streaming publication is replaced.
	struct SceneMaterialObservation
	{
		uint64_t shapeIdentity=0;
		DX12::CasterSource caster;
		std::array<float,12> transform{};
		std::shared_ptr<const DX12::PreparedMaterialSource> source;
	};
	using SceneMaterialObservations=std::vector<SceneMaterialObservation>;
	/** @brief Scene inputs retained independently of later BLAS/TLAS GPU lifetimes. */
	struct SceneInputs
	{
		std::shared_ptr<const DX12::Grid> residency;
		std::vector<std::shared_ptr<const DX12::Shape>> geometry;
		std::unordered_multimap<uintptr_t, size_t> casterSources;
		uint64_t geometryRevision = 0, materialRevision = 0;
		std::vector<std::shared_ptr<const DX12::PreparedMaterialSource>> materialSources;
		std::vector<std::shared_ptr<const BakedSnowCoverage>> snowCoverage;
		size_t preparedShapes = 0, observedShapes = 0, duplicateShapes = 0;
		uint64_t triangles = 0;
		std::shared_ptr<const PreparedMaterialFrame> materials;  // Full Native only.
	};

	/** @brief Collects geometry from the active 3x3 and runtime rigid supplements. */
	std::shared_ptr<const SceneInputs> CollectSceneInputs(std::shared_ptr<const DX12::Grid> a_grid, bool a_includeMaterials = false,
		std::shared_ptr<const SceneMaterialObservations> observations = {}, uint64_t materialRevision = 0,
		std::shared_ptr<const SnowCoverageCatalog> snow = {});
}
