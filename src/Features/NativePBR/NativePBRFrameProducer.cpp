#include "NativePBRFrameProducer.h"

#include "Utils/UI.h"
#include "Globals.h"
#include "Features/VanillaFresnel.h"
#include "Features/LinearLighting.h"
#include "Features/TerrainVariation.h"
#include "Features/WetnessEffects.h"
#include "Features/Skylighting.h"
#include "NativeWetnessPolicy.h"
#include <cmath>
#include <algorithm>
#include "ShaderCache.h"
#include "State.h"
#include "Utils/D3D.h"
#include "Utils/Game.h"

namespace
{
	constexpr uint32_t kDeveloperCoverageInterval = 120;
}

void NativePBR::FrameProducer::MigrateExtendedMaterialSettings(json& root)
{
	const auto legacy = root.find("Extended Materials");
	if (legacy == root.end() || !legacy->is_object()) return;
	const auto saved = *legacy;
	if (!root.contains("DX12")) root["DX12"] = json::object();
	auto& dx12 = root["DX12"];
	if (!dx12.is_object() || dx12.contains("NativeExtendedMaterials")) return;
	dx12["NativeExtendedMaterials"] = saved;
}

void NativePBR::FrameProducer::LoadExtendedMaterialSettings(const json& input)
{
	ExtendedMaterialSettings s{};
	if (input.is_object()) {
		auto flag = [&](const char* key, uint32_t fallback) -> uint32_t {
			const auto it = input.find(key);
			if (it == input.end()) return fallback;
			if (it->is_boolean()) return it->get<bool>() ? 1u : 0u;
			if (it->is_number_integer()) return *it != 0 ? 1u : 0u;
			return fallback;
		};
		s.complex = flag("EnableComplexMaterial", s.complex);
		s.parallax = flag("EnableParallax", s.parallax);
		s.terrain = flag("EnableTerrain", s.terrain);
		s.blending = flag("EnableHeightBlending", s.blending);
		s.shadows = flag("EnableShadows", s.shadows);
		s.warp = flag("EnableParallaxWarpingFix", s.warp);
	}
	extendedMaterialMask.store(s.Mask(), std::memory_order_release);
}

json NativePBR::FrameProducer::SaveExtendedMaterialSettings() const
{
	const auto s = GetExtendedMaterialSettings();
	return { { "EnableComplexMaterial", s.complex }, { "EnableParallax", s.parallax },
		{ "EnableTerrain", s.terrain }, { "EnableHeightBlending", s.blending },
		{ "EnableShadows", s.shadows }, { "EnableParallaxWarpingFix", s.warp } };
}

void NativePBR::FrameProducer::DataLoaded()
{
	if (GetExtendedMaterialSettings().terrain && globals::game::iniSettingCollection) {
		if (auto* setting = globals::game::iniSettingCollection->GetSetting("bLandSpecular:Landscape"); setting)
			setting->data.b = true;
	}
}

void NativePBR::FrameProducer::DrawExtendedMaterialSettings()
{
	auto s = GetExtendedMaterialSettings();
	ImGui::PushID("NativeExtendedMaterials");
	ImGui::SeparatorText(T("feature.extended_materials.name", "Extended Materials"));
	Util::CheckboxFlag(T("feature.extended_materials.enable_complex_material", "Enable Complex Material"), s.complex);
	Util::CheckboxFlag(T("feature.extended_materials.enable_parallax", "Enable Parallax"), s.parallax);
	const bool terrainChanged = Util::CheckboxFlag(T("feature.extended_materials.enable_legacy_terrain", "Enable Legacy Terrain"), s.terrain);
	Util::CheckboxFlag(T("feature.extended_materials.enable_height_blending", "Enable Terrain Height Blending"), s.blending);
	Util::CheckboxFlag(T("feature.extended_materials.enable_parallax_warping_fix", "Enable Parallax Warping Fix"), s.warp);
	Util::CheckboxFlag(T("feature.extended_materials.enable_shadows", "Enable Soft Shadows"), s.shadows);
	extendedMaterialMask.store(s.Mask(), std::memory_order_release);
	if (terrainChanged && s.terrain) DataLoaded();
	ImGui::PopID();
}

bool NativePBR::FrameProducer::WaitForInputRetirement(uint32_t frame)
{
	return probe && probe->WaitForInputRetirement(frame);
}

void NativePBR::FrameProducer::Poll(uint32_t frame)
{
	if (probe)
		probe->Poll(frame);
}

void NativePBR::FrameProducer::Dispatch(const GraphicsBackend& backend, std::shared_ptr<const DX12Native::RasterFrame> raster,
	std::shared_ptr<const DX12Native::TopLevel> scene, uint32_t frame, uint32_t width, uint32_t height, bool opaqueReady, uint32_t quality, std::shared_ptr<const RawInputFrame> rawInputs, std::shared_ptr<DX12Native::Acquisition::Coordinator> acquisition, const DX12Native::AccelerationWorker* geometryOwner)
{
	// A failed raw input allocation must not prevent obsolete downstream
	// buffers from retiring; otherwise a render extent change can deadlock budget recovery.
	if (probe && opaqueReady)
		probe->TrimObsoleteOutputAllocations(width, height);
	if (!rawInputs || !rawInputs->Matches({frame, rawInputs->stamp.scope, 0, 0}, width, height)) {
		if (opaqueReady && frame % 120u == 0u) logger::warn("[D01] frame={} NativePBR rejected: missing or mismatched raw inputs, extent={}x{}", frame, width, height);
		return;
	}
	if (!probe)
		probe = std::make_unique<DX12Native::NativeScreenProbe>();
	if (!opaqueReady)
		return;
	const auto stamp = rawInputs->stamp;
	auto projected = projection ? projection->GetSubmitted(stamp) : nullptr;
	const auto extended = GetExtendedMaterialSettings();
	const auto& variation = globals::features::terrainVariation;
	uint32_t materialPolicy = extended.Mask() |
		(variation.loaded && variation.settings.enableMeshSupport ? ExtendedMaterialSettings::MeshVariationMask : 0u);
	// Native color conversion is independent of DX11 shader/resource readiness.
	// Preserve the legacy user's setting in the material-frame policy. The
	// encoded 16-bit field survives secondary materialControls << 2 packing.
	const auto& linear = globals::features::linearLighting;
	if (linear.loaded && linear.settings.enableLinearLighting) {
		const float value = linear.settings.conversionSaturation;
		const float saturation = std::isfinite(value) ? std::clamp(value, 0.0f, 1.0f) : LinearLighting::Settings{}.conversionSaturation;
		if (saturation < 1.0f)
			materialPolicy |= (static_cast<uint32_t>(std::lround(saturation * 65534.0f)) + 1u) << 8u;
	}
	FresnelPolicy fresnel{};
	const auto& vanilla=globals::features::vanillaFresnel;
	if (vanilla.loaded && vanilla.settings.Enable) {
		const auto& settings=vanilla.settings;
		if (settings.EnableDynamicCubemapsConversion) materialPolicy |= ExtendedMaterialSettings::DynamicCubeConversionMask;
		const auto finite=[](float value,float fallback,float low,float high) {
			return std::isfinite(value)?std::clamp(value,low,high):fallback;
		};
		fresnel.controls={1.0f,finite(settings.ComplexMaterialF0Multiplier,1.0f,0.0f,16.0f),
			finite(settings.MinF0,0.02f,0.0f,1.0f),finite(settings.RoughnessMultiplier,1.0f,0.0f,16.0f)};
		fresnel.scalars={finite(settings.BaseF0Multiplier,0.32f,0.0f,16.0f),
			finite(settings.SpecularRoughnessBlend,1.0f,0.0f,1.0f),
			finite(settings.CubemapToF0Multiplier,1.0f,0.0f,16.0f),
			settings.EnableEyeSpecialHandling?1.0f:0.0f};
	}
	WetnessPolicy wetness{};
	const auto& wet=globals::features::wetnessEffects;
	if(wet.loaded && wet.settings.EnableWetnessEffects) {
		const auto weather=wet.GetCommonBufferData();
		const auto finite=[](float v,float fallback,float low,float high) {
			return std::isfinite(v)?std::clamp(v,low,high):fallback;
		};
		wetness.rain={1.0f,finite(weather.Wetness,0.0f,0.0f,1.0f),finite(weather.settings.MaxRainWetness,0.0f,0.0f,16.0f),finite(weather.settings.MinRainWetness,0.65f,0.0f,1.0f)};
		wetness.puddles={finite(weather.PuddleWetness,0.0f,0.0f,1.0f),finite(weather.settings.MaxPuddleWetness,0.0f,0.0f,16.0f),finite(weather.settings.PuddleRadius,1.0f,0.001f,1000.0f),finite(weather.settings.PuddleMaxAngle,0.95f,0.001f,0.9999f)};
		const auto& sky=globals::features::skylighting;
		wetness.evidence={finite(weather.settings.PuddleMinWetness,0.85f,0.0f,0.9999f),sky.loaded&&sky.settings.EnableSkylighting?1.0f:0.0f,0.0f,0.0f};
		// Weather already publishes a latched game-time clock and reciprocal
		// grid/interval settings. Native compute consumes only this CPU snapshot.
		const auto& rainSettings = weather.settings;
		if (rainSettings.EnableRaindropFx && weather.Raining > 0.0f && std::isfinite(weather.Time)) {
			wetness.impact = {weather.Time, finite(rainSettings.RaindropGridSize,0.25f,0.001f,100.0f),
				finite(rainSettings.RaindropInterval,1.0f,0.001f,100.0f),
				finite(rainSettings.RaindropChance,0.0f,0.0f,1.0f)};
			wetness.ripple = {rainSettings.EnableRipples && std::isfinite(rainSettings.RippleLifetime) &&
				 rainSettings.RippleLifetime > 0.0f ? finite(rainSettings.RippleStrength,0.0f,0.0f,16.0f) : 0.0f,
				finite(rainSettings.RippleRadius,1.0f,0.0f,1.0f),
				finite(rainSettings.RippleBreadth,0.5f,0.001f,1.0f),
				finite(rainSettings.RippleLifetime,2.0f,0.001f,1000.0f)};
			const float minimum = finite(rainSettings.SplashesMinRadius,0.3f,0.0f,1.0f);
			wetness.splash = {finite(rainSettings.SplashesLifetime,10.0f,0.001f,1000.0f),
				rainSettings.EnableSplashes ? finite(rainSettings.SplashesStrength,0.0f,0.0f,16.0f) : 0.0f,
				minimum, std::max(minimum,finite(rainSettings.SplashesMaxRadius,0.5f,0.0f,1.0f))};
			if (rainSettings.EnableWallRain && rainSettings.WallRainDensity > 0.0f) {
				// Wall controls have already passed the baseline CPU sanitizer.
				wetness.wallA = {finite(weather.Raining,0.0f,0.0f,1.0f),rainSettings.WallRainDensity,rainSettings.WallRainDropSize,rainSettings.WallRainSpeed};
				wetness.wallB = {rainSettings.WallRainLayering,rainSettings.WallRainNormalStrength,rainSettings.WallRainWetness,rainSettings.WallRainDarkening};
				wetness.wallC = {rainSettings.WallRainTrailLength,finite(rainSettings.RaindropFxRange,1000.0f,1.0f,100000.0f),1.0f,0.0f};
			}
		}
		wetness.shore[0]=finite(weather.settings.MaxShoreWetness,0.0f,0.0f,16.0f);
		wetness.shore[1]=float(std::max(weather.settings.ShoreRange,1u));
		// Interiors use the actual authored cell plane, not the player\'s
		// nearest water query. Local water objects without a cell plane
		// remain unavailable until their own spatial source is published.
		const bool interior = Util::IsInterior();
		wetness.evidence[2] = interior ? 1.0f : 0.0f;
		if (wetness.shore[0]>0.0f && interior && globals::game::tes) {
			if (auto* cell=globals::game::tes->interiorCell; cell && cell->IsInteriorCell()) {
				const auto& data=cell->GetRuntimeData();
				if (cell->cellFlags.any(RE::TESObjectCELL::Flag::kHasWater)) {
					const float waterHeight=data.waterHeight;
					// XCLW's unset/default sentinel is not a physical water plane.
					if (std::isfinite(waterHeight) && waterHeight>-RE::NI_INFINITY && waterHeight<2147483600.0f)
						wetness.waterCells[0]={waterHeight,1.0f,0.0f,0.0f};
				} else if (data.waterObjects.empty()) {
					wetness.waterCells[0][1]=2.0f;
				}
			}
		}
		// Sample actual containing exterior cells, not a nearest-eye water plane.
		// A missing cell must not become a water surface at zero height.
		if(wetness.shore[0]>0.0f && !interior && globals::game::tes && globals::game::shadowState) {
			const auto eye=Util::GetEyePosition(0);
			if(std::isfinite(eye.x)&&std::isfinite(eye.y)&&std::isfinite(eye.z)) {
				constexpr float cellSize=4096.0f;
				const float minX=std::floor(eye.x/cellSize)-2.0f,minY=std::floor(eye.y/cellSize)-2.0f;
				wetness.shore[2]=minX; wetness.shore[3]=minY;
				for(uint32_t y=0;y<5;++y) for(uint32_t x=0;x<5;++x) {
					auto position=eye;
					position.x=(minX+float(x)+0.5f)*cellSize;
					position.y=(minY+float(y)+0.5f)*cellSize;
					if(auto* cell=globals::game::tes->GetCell(position)) {
						const float waterHeight=cell->GetExteriorWaterHeight();
						auto& row=wetness.waterCells[y*5u+x];
						if(waterHeight<=-RE::NI_INFINITY) row[1]=2.0f;
						else if(std::isfinite(waterHeight)) row={waterHeight,1.0f,0.0f,0.0f};
					}
				}
			}
		}
	}
	const bool collectCoverage = globals::state && globals::state->IsDeveloperMode() && frame % kDeveloperCoverageInterval == 0;
	probe->Dispatch(backend, std::move(raster), std::move(scene), frame, width, height, true, true, collectCoverage,
		materialPolicy, extended.warp != 0, extended.shadows != 0,
		globals::state->GetMaterialMipBias(Util::GetTemporal()), std::move(projected), std::move(rawInputs), quality,
		globals::shaderCache ? globals::shaderCache->GetRuntimeTaskGate() : nullptr, std::move(acquisition), geometryOwner, fresnel, wetness);
}

bool NativePBR::FrameProducer::PublishProjection(const GraphicsBackend& backend, DX12Native::MaterialFrameContract::RasterIdentityStamp stamp,
	std::span<const DX12Native::ProjectedInputDraw> inputs)
{
	if (!projection)
		projection = std::make_unique<DX12Native::ProjectedInputCapture>();
	projection->Publish(backend, stamp, inputs);
	return bool(projection->GetSubmitted(stamp));
}

void NativePBR::FrameProducer::InvalidateGeneration()
{
	if (projection)
		projection->Reset();
	if (probe)
		probe->Reset();
}

void NativePBR::FrameProducer::Release()
{
	ReleaseProjection();
	probe.reset();
}

json NativePBR::FrameProducer::GetDiagnostics()
{
	const auto frame = globals::game::graphicsState ? globals::game::graphicsState->GetFrameCount() : UINT32_MAX;
	const auto publication = Get(frame);
	uint32_t missingMaterialDraws=0, typedDraws=0, typedTransferReady=0, typedTransferMissing=0;
	uint32_t terrainInputsRequested=0, terrainInputsReady=0, terrainInputsMissing=0, rasterPatchDraws=0;
	if (const auto raw = publication ? publication->rawRasterEvidence.lock() : nullptr; raw && raw->stamp.frame == frame) {
		const auto& evidence=*raw;
		std::vector<uint32_t> typedMasks(evidence.drawRecords.size(),0u);
		if (const auto& transfer=publication->projection) {
			const auto record=[&](uint32_t draw,uint32_t row) {
				if (!draw || draw>typedMasks.size() || row>=transfer->instances.size() ||
					row>=transfer->residentRoleMasks.size()) return;
				const auto kind=transfer->instances[row];
				if ((kind>=DX12Native::kRasterEffectRow && kind<=DX12Native::kRasterGrassRow) || kind==DX12Native::kRasterPbrGrassRow || kind==DX12Native::kRasterTerrainRow)
					typedMasks[draw-1u]=transfer->residentRoleMasks[row]|DX12Native::MaterialFrameContract::kTypedTransferRowPresent;
			};
			for (uint32_t row=0; row<transfer->rasterDraws.size(); ++row)
				record(transfer->rasterDraws[row],row);
			for (const auto& [draw,row]:transfer->rasterAliases) record(draw,row);
		}
		using Type=RE::BSShader::Type;
		for (size_t i=0; i<evidence.drawRecords.size(); ++i) {
			const auto& draw=evidence.drawRecords[i];
			if ((draw.reserved&8u)!=0u) ++rasterPatchDraws;
			const auto* source=i<evidence.drawSourceViews.size() ? evidence.drawSourceViews[i].get() : nullptr;
			if (source) {
				const auto kind=static_cast<Type>(source->shaderClass);
				if (kind==Type::Lighting) {
					using Cache=SIE::ShaderCache;
					using namespace DX12Native::MaterialFrameContract;
					const auto technique=Cache::GetLightingTechnique(draw.pixelDescriptor);
					const bool lod=technique==Cache::LightingShaderTechniques::MTLandLODBlend;
					const bool snow=(draw.pixelDescriptor & uint32_t(Cache::LightingShaderFlags::Snow))!=0u;
					const bool variation=draw.materialOrdinal && draw.materialOrdinal<=evidence.materialSourceSnapshots.size() &&
						evidence.materialSourceSnapshots[draw.materialOrdinal-1u] &&
						(evidence.materialSourceSnapshots[draw.materialOrdinal-1u]->rasterLandscapeVariationFlags&1u)!=0u;
					if (lod || (technique==Cache::LightingShaderTechniques::MTLand && (snow||variation))) {
						++terrainInputsRequested;
						const uint32_t required=kTypedTransferRowPresent|(lod?3u:0u);
						if (HasTypedTransferRoles(typedMasks[i],required)) ++terrainInputsReady;
						else ++terrainInputsMissing;
					}
				}
				if (kind==Type::Grass || kind==Type::DistantTree || kind==Type::Effect) {
					++typedDraws;
					using namespace DX12Native::MaterialFrameContract;
					const uint32_t required=kind==Type::Effect ? TypedEffectRequiredRoles(draw.pixelDescriptor) : kTypedTransferRowPresent|1u;
					// Typed transfer readiness does not imply the authored Grass recipe is available.
					if (kind==Type::Grass && (draw.extraDescriptor&(1u<<13u))!=0u &&
						(!draw.materialOrdinal || draw.materialOrdinal>evidence.materialSourceSnapshots.size() ||
						!evidence.materialSourceSnapshots[draw.materialOrdinal-1u])) ++missingMaterialDraws;
					if (HasTypedTransferRoles(typedMasks[i],required)) ++typedTransferReady;
					else ++typedTransferMissing;
					continue;
				}
			}
			if (!draw.materialOrdinal || draw.materialOrdinal>evidence.materialSourceSnapshots.size() ||
				!evidence.materialSourceSnapshots[draw.materialOrdinal-1u]) ++missingMaterialDraws;
		}
	}
	return { { "materialPublished", bool(publication) },
		{ "rasterMaterialSourceCount", publication ? publication->rasterMaterialSourceCount : 0u },
		{ "rasterUnpreparedSources", publication ? publication->rasterUnpreparedSources : 0u },
		{ "rasterMissingMaterialDraws", missingMaterialDraws },
		{ "typedRasterDraws", typedDraws },
		{ "typedRasterTransferReadyDraws", typedTransferReady },
		{ "typedRasterTransferMissingDraws", typedTransferMissing },
		{ "terrainInputsRequestedDraws", terrainInputsRequested },
		{ "terrainInputsReadyDraws", terrainInputsReady },
		{ "terrainInputsMissingDraws", terrainInputsMissing },
		{ "rasterPatchDraws", rasterPatchDraws },
		{ "projectionPublished", publication && publication->projection },
		{ "projectionRows", publication && publication->projection ? publication->projection->rowCount : 0u },
		{ "projectionMissingTextures", publication && publication->projection ? publication->projection->missingTextures : 0u },
		{ "projectionRetiredAppearanceRoleReferences", publication && publication->projection ? publication->projection->retiredAppearanceRoles : 0u },
		{ "projectionCurrentSlotBytes", publication && publication->projection ? publication->projection->allocationBytes : 0ull },
		{ "projectionTransferredTextures", publication && publication->projection ? publication->projection->transferredTextures : 0u },
		{ "projectionNewTextures", publication && publication->projection ? publication->projection->newTextures : 0u },
		{ "projectionCacheHits", publication && publication->projection ? publication->projection->cacheHits : 0u },
		{ "projectionSuppressedTextures", publication && publication->projection ? publication->projection->suppressedTextures : 0u },
		{ "projectionDeferredTextures", publication && publication->projection ? publication->projection->deferredTextures : 0u },
		{ "projectionImmutableCacheBytes", publication && publication->projection ? publication->projection->immutableCacheBytes : 0ull },
		{ "secondaryGeometryAvailable", publication && publication->HasSecondaryGeometry() }, { "materialRevision", publication ? publication->materialRevision : 0 },
		{ "geometryRevision", publication ? publication->geometryRevision : 0 },
		{ "rasterMaterialRevision", publication ? publication->rasterMaterialRevision : 0 },
		{ "rasterMaterialBindings", publication && publication->rasterMaterialEvaluation ? publication->rasterMaterialEvaluation->instanceCount : 0u },
		{ "rasterResidentRecipes", publication && publication->rasterMaterialEvaluation ? publication->rasterMaterialEvaluation->residentRecipes : 0u },
		{ "rasterOpaqueIceRecipes", publication && publication->rasterMaterialEvaluation ? publication->rasterMaterialEvaluation->opaqueIceRecipes : 0u },
		{ "rasterOpaqueIceOmittedRoleReferences", publication && publication->rasterMaterialEvaluation ? publication->rasterMaterialEvaluation->opaqueIceOmittedRoleReferences : 0u },
		{ "rasterMaterialTextureBytesIncludingSceneSeed", publication && publication->rasterMaterialEvaluation ? publication->rasterMaterialEvaluation->textureBytes : 0ull },
		{ "width", publication ? publication->width : 0u }, { "height", publication ? publication->height : 0u },
		{ "producerValue", publication ? publication->producerValue : 0 },
		{ "specializedVersion", publication ? publication->specializedVersion : 0u },
		{ "specializedDirectoryAvailable", publication && publication->HasSpecialized() },
		{ "specializedCapacity", publication ? publication->specializedCapacity : 0u },
		{ "specializedAllocationBytes", publication ? publication->specializedAllocationBytes : 0ull },
		{ "specializedSampleFrame", probe ? probe->stats.frame : 0u },
		{ "specializedRequestedPixels", probe ? probe->stats.specializedRequested : 0u },
		{ "specializedAllocatedRecords", probe ? probe->stats.specializedAllocated : 0u },
		{ "specializedOverflowPixels", probe ? probe->stats.specializedOverflow : 0u },
		{ "specializedPropertyOverflow", probe ? probe->stats.specializedPropertyOverflow : std::array<uint32_t,15>{} },
		{ "specializedTileMode", probe && probe->stats.specializedTileMode },
		{ "retainedMaterialOutputBytes", probe ? probe->stats.retainedOutputBytes : 0ull },
		{ "materialProducerGpuMs", probe ? probe->stats.gpuMilliseconds : -1.0 },
		{ "rawInputDraws", publication ? publication->rawInputDraws : 0u },
		{ "rawInputEvaluatedPixels", probe ? probe->stats.rawInputPixels : 0u },
		{ "primaryRayQueries", probe ? probe->stats.primaryRayQueries : 0u },
		{ "rasterDerivedPixels", probe ? probe->stats.rasterDerivedPixels : 0u },
		{ "unresolvedUntracedPixels", probe ? probe->stats.unresolvedUntracedPixels : 0u },
		{ "submittedFrames", probe ? probe->submittedFrames : 0u }, { "reusedAllocations", probe ? probe->reusedAllocations : 0u },
		{ "coverageMeasured", probe && probe->stats.sampled != 0 },
		{ "coverageFrame", probe ? probe->stats.frame : 0u },
		{ "coverageSampleWidth", probe ? probe->stats.width : 0u },
		{ "coverageSampleHeight", probe ? probe->stats.height : 0u },
		{ "coverageFullResolution", probe && probe->stats.fullResolution },
		{ "coverageSampleQuality", probe ? probe->stats.sampleQuality : 0u },
		{ "proceduralIceEvaluatedPixels", probe ? probe->stats.proceduralReceivers[0] : 0u },
		{ "proceduralEarlyIceSpatialDetailEligiblePixels", probe ? probe->stats.proceduralReceivers[1] : 0u },
		{ "proceduralFractionalSnowPixels", probe ? probe->stats.proceduralReceivers[2] : 0u },
		{ "proceduralFullSnowPixels", probe ? probe->stats.proceduralReceivers[3] : 0u },
		{ "proceduralSnowMissingMaskPixels", probe ? probe->stats.proceduralReceivers[4] : 0u },
		{ "proceduralIceIncompatiblePixels", probe ? probe->stats.proceduralReceivers[5] : 0u },
		{ "proceduralProjectionRecordMissingPixels", probe ? probe->stats.proceduralReceivers[6] : 0u },
		{ "proceduralProjectionClassMismatchPixels", probe ? probe->stats.proceduralReceivers[7] : 0u },
		{ "proceduralProjectionEvaluationFailedPixels", probe ? probe->stats.proceduralReceivers[8] : 0u },
		{ "proceduralTerrainOverlayUnavailablePixels", probe ? probe->stats.proceduralReceivers[9] : 0u },
		{ "sampledPixels", probe ? probe->stats.sampled : 0u }, { "evaluatedPixels", probe ? probe->stats.evaluated : 0u },
		{ "baseOnlyPixels", probe ? probe->stats.baseOnly : 0u }, { "depthMismatchPixels", probe ? probe->stats.depthMismatch : 0u },
		{ "invalidReceiverPixels", probe ? probe->stats.invalid : 0u }, { "noHitPixels", probe ? probe->stats.noHit : 0u },
		{ "rawInputPixels", probe ? probe->stats.rawInputPixels : 0u }, { "rasterDerivedPixels", probe ? probe->stats.rasterDerivedPixels : 0u },
		{ "primaryRayQueries", probe ? probe->stats.primaryRayQueries : 0u }, { "unresolvedUntracedPixels", probe ? probe->stats.unresolvedUntracedPixels : 0u },
		{ "d02RasterValid", probe ? probe->stats.rasterRejections[0] : 0u }, { "d02NoDrawTable", probe ? probe->stats.rasterRejections[1] : 0u },
		{ "d02ZeroIdentity", probe ? probe->stats.rasterRejections[2] : 0u }, { "d02DrawDecode", probe ? probe->stats.rasterRejections[3] : 0u },
		{ "d02BasisFlags", probe ? probe->stats.rasterRejections[4] : 0u }, { "d02Participation", probe ? probe->stats.rasterRejections[5] : 0u },
		{ "d02DepthDisagreement", probe ? probe->stats.rasterRejections[6] : 0u }, { "d02NonfiniteAttributes", probe ? probe->stats.rasterRejections[7] : 0u },
		{ "d02DepthOrCameraRejected", probe ? probe->stats.rasterRejections[8] : 0u },
		{ "missingMaterialPixels", probe ? probe->stats.missingMaterial : 0u }, { "unsupportedMaterialPixels", probe ? probe->stats.unsupportedMaterial : 0u },
		{ "missingTexturePixels", probe ? probe->stats.missingTextures : 0u }, { "failure", probe ? probe->failure : "" } };
}
