#include "DX12NativeSceneInputs.h"
#include "DX12ShapeEquivalence.h"
#include "DX12PreparedMaterialFrame.h"

#include <unordered_set>
#include <utility>

namespace DX12Native
{
	std::shared_ptr<const SceneInputs> CollectSceneInputs(std::shared_ptr<const DX12::Grid> a_grid, bool a_includeMaterials,
		std::shared_ptr<const SceneMaterialObservations> observations,uint64_t materialRevision,
		std::shared_ptr<const SnowCoverageCatalog> snow)
	{
		auto inputs = std::make_shared<SceneInputs>();
		inputs->residency = std::move(a_grid);
		if (!inputs->residency)
			return inputs;

		const auto& grid = *inputs->residency;
		inputs->geometryRevision = grid.geometryRevision;

		// Native preparation takes precedence over equivalent observed rigid geometry.
		std::unordered_set<uint64_t> seenShapes;
		const auto appendShape = [&](const std::shared_ptr<const DX12::Shape>& shape) {
			if (!shape)
				return;
			if (shape->identity && !seenShapes.insert(shape->identity).second) {
				++inputs->duplicateShapes;
				return;
			}
			if (shape->casterSource.Valid())
				inputs->casterSources.emplace(shape->casterSource.geometry, inputs->geometry.size());
			inputs->triangles += shape->indices.size() / 3;
			inputs->geometry.push_back(shape);
		};
		for (const auto& tile : grid.resident) {
			if (!tile)
				continue;
			for (const auto& shape : tile->shapes) {
				if (shape)
					++inputs->preparedShapes;
				appendShape(shape);
			}
		}
		const size_t preparedCount = inputs->geometry.size();
		for (const auto& observed : grid.runtimeShapes) {
			if (!observed.shape)
				continue;
			++inputs->observedShapes;
			const auto prepared = std::span(inputs->geometry).first(preparedCount);
			if (std::ranges::any_of(prepared, [&](const auto& shape) {
					return DX12::EquivalentGeometry(*shape, *observed.shape);
				})) {
				++inputs->duplicateShapes;
				continue;
			}
			appendShape(observed.shape);
		}

		if (a_includeMaterials) {
			inputs->materialRevision=materialRevision;
			std::unordered_multimap<uint64_t,const SceneMaterialObservation*> observed;
			if(observations) for(const auto& row:*observations) observed.emplace(row.shapeIdentity,&row);
			inputs->materialSources.reserve(inputs->geometry.size());
			inputs->snowCoverage.reserve(inputs->geometry.size());
			for(const auto& shape:inputs->geometry) {
				inputs->snowCoverage.push_back(snow?FindBakedSnow(*snow,*shape):nullptr);
				auto source=shape->material;
				if(source) {
					const auto [first,last]=observed.equal_range(shape->identity);
					for(auto it=first;it!=last;++it) {
						const auto& row=*it->second;
						if(!row.source || !DX12::SameCasterSource(shape->casterSource,row.caster,shape->transform,row.transform)) continue;
						// Keep geometry bytes, authored NIF evidence and placement
						// provenance. Supplement metadata from the exact live material.
						auto merged=std::make_shared<DX12::PreparedMaterialSource>(*source);
						const auto& live=*row.source;
						if(!merged->authoredShaderFlags) merged->authoredShaderFlags=live.authoredShaderFlags;
						if(!merged->nifThinSurface) merged->nifThinSurface=live.nifThinSurface;
						if(!merged->nifFuzz) merged->nifFuzz=live.nifFuzz;
						merged->observedShaderFlags=live.observedShaderFlags;
						merged->alpha=live.alpha; merged->clampMode=live.clampMode; merged->uvTransform=live.uvTransform;
						merged->legacy=live.legacy;
						merged->nativeMeshVariationEligible=live.nativeMeshVariationEligible;
						if(!live.textureSetEditorId.empty()) merged->textureSetEditorId=live.textureSetEditorId;
						if(live.textureSourceIdentity && live.textureSourceRevision) {
							merged->textureSourceIdentity=live.textureSourceIdentity;
							merged->textureSourceRevision=live.textureSourceRevision;
							merged->textureMetadataRevision=live.textureMetadataRevision;
						}
						for(size_t i=0;i<live.texturePaths.size();++i)
							if(!live.texturePaths[i].empty()) merged->texturePaths[i]=live.texturePaths[i];
						source=std::move(merged);
						break;
					}
				}
				inputs->materialSources.push_back(std::move(source));
			}
			inputs->materials = CompilePreparedMaterialFrame(*inputs);
		}
		return inputs;
	}
}
