#include "DX12NativeScene.h"
#include "DX12NativeDiagnosticGates.h"
#include "NativeOrdinaryMaterialReuse.h"
#include "EngineFixes/LandscapeSeamsFix.h"
#include "RE/B/BGSMaterialObject.h"
#include "RE/T/TESObjectSTAT.h"
#include "DX12LightSourceIdentity.h"
#include "Features/NativeLLF/NativeLLF.h"
#include "Features/NativeCubemaps/NativeCubemaps.h"
#include "Features/NativeIBL/NativeIBL.h"
#include "Features/NativePBR/NativePBRFrameProducer.h"
#include "Features/NativePBR/NativeMaterialMetadata.h"
#include "Features/NativePBR/NativeTextureSubstitution.h"
#include "Features/NativePBR/NativeLegacyMaterialCapture.h"
#include "Features/NativePBR/ProceduralAppearancePolicy.h"
#include "Features/NativePBR/MaterialCatalog.h"
#include "DX12PreparedMaterialFrame.h"
#include "RE/T/TESModel.h"
#include "RE/T/TESObjectREFR.h"
#include <fstream>
#include "RE/B/BSTextureSet.h"
#include "RE/B/BSLightingShaderMaterialLandscape.h"
#include "RE/B/BSEffectShaderMaterial.h"
#include "RE/N/NiSourceTexture.h"
#include "RE/N/NiNode.h"
#include "Features/FoliageLighting.h"
#include "Features/SnowDeformation.h"
#include "Features/LODBlending.h"
#include "Features/TerrainVariation.h"
#include "Features/TerrainHelper.h"

#include "../LightLimitFix/ShadowCasterMath.h"
#include "../LightLimitFix/Common.h"
#include "../LightLimitFix/RadiusMath.h"
#include "../Upscaling.h"
#include "../ReverseZ.h"
#include "DX12Control.h"
#include "DX12Resources.h"
#include "Globals.h"
#include "Deferred.h"
#include "GpuPass.h"
#include "RE/B/BSLightingShaderProperty.h"
#include "RE/M/MainMenu.h"
#include "RE/T/TESObjectCELL.h"
#include "RE/T/TESObjectLIGH.h"
#include "RE/T/TESWorldSpace.h"
#include "RE/U/UI.h"
#include "State.h"
#include "ShaderCache.h"
#include "RE/R/RendererShadowState.h"
#include "Utils/D3D.h"
#include "Utils/DevBenchUx.h"
#include "Utils/Game.h"
#include "Utils/PointLightFlags.h"
#include "Utils/StringUtils.h"
#include "Utils/TracyZones.h"
#include <Windows.h>

#include <algorithm>
#include <bit>
#include <map>
#include <cmath>
#include <cstdint>
#include <format>
#include <limits>
#include <ranges>
#include <unordered_map>
#include <unordered_set>

namespace
{
	uint32_t CurrentAttachedScope()
	{
		const auto location = Util::GetPlayerSpatialLocation();
		if (!location || !location->cell || !location->cell->IsAttached() ||
			(location->cell->IsExteriorCell() && !location->worldspace))
			return 0;
		return location->worldspace ? location->worldspace->GetFormID() : location->cell->GetFormID();
	}
}

void DX12NativeScene::DrawSettings()
{
	const auto& control = globals::features::dx12Control;
	if (control.IsFullRTMode() || control.UsesExclusiveMaterials()) {
		if (control.UsesExclusiveMaterials()) {
			bool npc = npcUpdateInterval == 2u, player = playerUpdateInterval == 2u;
			if (ImGui::Checkbox("Update NPCs every second frame", &npc))
				npcUpdateInterval = npc ? 2u : 1u;
			if (ImGui::Checkbox("Update player every second frame", &player))
				playerUpdateInterval = player ? 2u : 1u;
			return;
		}
		const char* qualities[]{ T("menu.dx12.scene.rt_quality", "Quality"), T("menu.dx12.scene.rt_performance", "Performance") };
		int quality = fullRTQuality == DX12Native::kShadowQualityPerformance ? 1 : 0;
		if (ImGui::Combo(T("menu.dx12.scene.shadow_quality", "Shadow quality"), &quality, qualities, int(std::size(qualities))))
			fullRTQuality = quality == 0 ? DX12Native::kShadowQualityQuality : DX12Native::kShadowQualityPerformance;
		bool outdoor = outdoorFullRT.load(std::memory_order_relaxed);
		if (ImGui::Checkbox(T("menu.dx12.scene.outdoor_shadow_offloading", "Enable outdoor shadow offloading (DX12 only)"), &outdoor))
			outdoorFullRT.store(outdoor, std::memory_order_relaxed);
	} else if (control.IsShadowOffloadMode()) {
		bool outdoor = outdoorShadowOffloading.load(std::memory_order_relaxed);
		if (ImGui::Checkbox(T("menu.dx12.scene.outdoor_shadow_offloading", "Enable outdoor shadow offloading (DX12 only)"), &outdoor))
			outdoorShadowOffloading.store(outdoor, std::memory_order_relaxed);
	}
}

void DX12NativeScene::DrawLightConsolidationSettings()
{
	int unify = int(runtimeUnificationRadius.load(std::memory_order_relaxed));
	int exclude = int(preparedExclusionRadius.load(std::memory_order_relaxed));
	if (ImGui::SliderInt(T("menu.dx12.scene.runtime_unification_radius", "Runtime light unification radius (units)"), &unify, 0, int(DX12Native::kFullShadowRadiusMax), "%d", ImGuiSliderFlags_AlwaysClamp))
		runtimeUnificationRadius.store(DX12Native::SanitizeFullShadowRadius(uint32_t(unify)), std::memory_order_relaxed);
	if (ImGui::SliderInt(T("menu.dx12.scene.prepared_exclusion_radius", "Prepared light exclusion radius (units)"), &exclude, 0, int(DX12Native::kFullShadowRadiusMax), "%d", ImGuiSliderFlags_AlwaysClamp))
		preparedExclusionRadius.store(DX12Native::SanitizeFullShadowRadius(uint32_t(exclude)), std::memory_order_relaxed);
	bool additive = additivePreparedEmission.load(std::memory_order_relaxed);
	if (ImGui::Checkbox(T("menu.dx12.scene.additive_prepared_emission", "Add excluded runtime emission to prepared lights"), &additive))
		additivePreparedEmission.store(additive, std::memory_order_relaxed);
	int interval = int(lightObservationFrames.load(std::memory_order_relaxed));
	if (ImGui::SliderInt(T("menu.dx12.scene.light_observation_interval", "Light observation interval (frames)"), &interval, 1, int(DX12Native::kMaxLightObservationFrames)))
		lightObservationFrames.store(uint32_t(interval), std::memory_order_relaxed);
}

void DX12NativeScene::DrawDevSettings()
{
	const auto& control = globals::features::dx12Control;
	if (control.UsesExclusiveMaterials()) {
		DrawLightConsolidationSettings();
		DrawMaterialDiscovery();
		using namespace DX12Native::DiagnosticGates;
		const auto gate = [](const char* label, Gate bit) {
			bool enabled = Enabled(requested.load(std::memory_order_relaxed), bit);
			if (ImGui::Checkbox(label, &enabled)) {
				if (enabled) requested.fetch_or(uint32_t(bit), std::memory_order_relaxed);
				else requested.fetch_and(~uint32_t(bit), std::memory_order_relaxed);
			}
		};
		gate("D01: bypass global raster certification", Winner);
		gate("D02: ignore RT0 write mask", RT0Mask);
		const auto mask=requested.load(std::memory_order_relaxed);
		constexpr uint32_t viewBits[]{0u,ValidityView,BaseColorView,NormalView,RoughnessView,AOView,DirectDiffuseView,IndirectDiffuseView};
		int view=0;
		for (int i=1;i<int(std::size(viewBits));++i) if (mask & viewBits[i]) { view=i; break; }
		const char* views[]{"Normal rendering", "Native pixel validity", "Native base color", "Native world normal", "Native roughness", "Native ambient occlusion", "Native direct diffuse", "Native indirect diffuse"};
		if (ImGui::Combo("D14: native diagnostic view", &view, views, int(std::size(views)))) {
			requested.store((mask & ~ViewMask) | viewBits[view], std::memory_order_relaxed);
		}
		if (view>=2) ImGui::TextUnformatted("Magenta: missing or invalid input. Valid zero is black.");
		gate("D13: trace frame/material failures", TraceVisibility);
		if (view==1) {
			ImGui::TextUnformatted("Green: direct and indirect valid; cyan: incomplete lighting; yellow: missing textures");
			ImGui::TextUnformatted("Red: missing raster identity; purple: unsupported; orange: evaluation failed");
			ImGui::TextUnformatted("Pink: unprepared source; blue: invalid raster witness/depth/basis; gray: no receiver");

		}
		ImGui::TextUnformatted("Session-only. Diagnostic views replace opaque color for inspection.");
		if (ImGui::Button("Restore diagnostic defaults")) requested.store(DefaultMask, std::memory_order_relaxed);
		return;
	}
	if (!control.IsShadowOffloadMode() && !control.IsFullRTMode())
		return;
	bool early = earlyTraceExperiment.load(std::memory_order_relaxed);
	if (ImGui::Checkbox(T("menu.dx12.scene.early_trace", "Experimental depth-prepass trace"), &early))
		earlyTraceExperiment.store(early, std::memory_order_relaxed);
	bool audit = coverageAudit.load(std::memory_order_relaxed);
	if (ImGui::Checkbox(T("menu.dx12.scene.audit_caster_coverage", "Audit exact caster coverage"), &audit))
		coverageAudit.store(audit, std::memory_order_relaxed);
	ImGui::Text(T("menu.dx12.scene.caster_coverage_counts", "Covered: %llu | Unconfirmed: %llu"), static_cast<unsigned long long>(coveredCasterChecks.load(std::memory_order_relaxed)),
		static_cast<unsigned long long>(missingCasterChecks.load(std::memory_order_relaxed)));
	bool debugMask = DX12Native::compositeShadowDebugView.load(std::memory_order_relaxed);
	if (ImGui::Checkbox(T("menu.dx12.scene.debug_shadow_mask", "Show ray-traced shadow mask"), &debugMask))
		DX12Native::compositeShadowDebugView.store(debugMask, std::memory_order_relaxed);
	if (control.IsFullRTMode()) {
		bool slices = lightVisibilityExperiment.load(std::memory_order_relaxed);
		if (ImGui::Checkbox(T("menu.dx12.scene.light_visibility", "Experimental per-light visibility (producer only)"), &slices))
			lightVisibilityExperiment.store(slices, std::memory_order_relaxed);
		bool exact = exactShadowLights.load(std::memory_order_relaxed);
		if (ImGui::Checkbox(T("menu.dx12.scene.exact_shadow_lights", "Experimental exact shadow-light origins"), &exact))
			exactShadowLights.store(exact, std::memory_order_relaxed);
		DrawLightConsolidationSettings();
		std::scoped_lock lock(runtimeLightMutex);
		const auto stats = lightWorker.GetStats();
		ImGui::Text("%s", std::format("Light tasks: {} | Publications: {} | Unchanged: {} | Deferred: {} | Busy: {}",
							  stats.tasks, stats.publications, stats.unchanged, stats.deferred, stats.busy)
							  .c_str());
	}
	auto& enabled = control.IsFullRTMode() ? debugRTLights : debugOffloadLights;
	bool value = enabled.load(std::memory_order_relaxed);
	if (ImGui::Checkbox(T("menu.dx12.scene.debug_native_lights", "Preview native lights"), &value))
		enabled.store(value, std::memory_order_relaxed);
}

bool DX12NativeScene::WantsLightPreview(DX12::SCMNativeMode mode) const
{
	if (!globals::state || !globals::state->IsDeveloperMode())
		return false;
	switch (mode) {
	case DX12::SCMNativeMode::ShadowOffload:
		return debugOffloadLights.load(std::memory_order_relaxed);
	case DX12::SCMNativeMode::FullRT:
		return debugRTLights.load(std::memory_order_relaxed);
	default:
		return false;
	}
}

bool DX12NativeScene::IsOverlayVisible() const
{
	return WantsLightPreview(GetFrameNativeMode());
}

void DX12NativeScene::DrawOverlay()
{
	if (!IsOverlayVisible() || globals::state->isMapMenuOpen)
		return;
	const auto mask = shadows.Get(globals::game::graphicsState->GetFrameCount());
	if (!mask || mask->debugLights.empty())
		return;
	const auto* viewport = ImGui::GetMainViewport();
	auto* draw = ImGui::GetForegroundDrawList();
	constexpr float markerRadius = 4.0f;
	constexpr float labelOffset = 6.0f;
	const ImU32 color = ImGui::GetColorU32(ImGuiCol_Text);
	const ImU32 background = ImGui::GetColorU32(ImGuiCol_PopupBg);
	for (size_t i = 0; i < mask->debugLights.size(); ++i) {
		const auto& light = mask->debugLights[i];
		float2 uv;
		if (!Util::GetWorldFocusCoord(RE::NiPoint3{ light.position.x, light.position.y, light.position.z }, uv))
			continue;
		const ImVec2 point{ viewport->Pos.x + uv.x * viewport->Size.x, viewport->Pos.y + uv.y * viewport->Size.y };
		const char* source = mask->quality == DX12Native::kShadowQualityOffloading ? "M" :
		                                                                             (i < mask->debugPreparedCount ? "P" : "R");
		const auto label = light.unifiedCount > 1 ?
		                       std::format("DXR U x{} {:08X} #{}", light.unifiedCount, light.referenceID, i) :
		                       std::format("DXR {} {:08X} #{}", source, light.referenceID, i);
		const ImVec2 text{ point.x + labelOffset, point.y - ImGui::GetTextLineHeight() * 0.5f };
		const auto size = ImGui::CalcTextSize(label.c_str());
		draw->AddCircleFilled(point, markerRadius, color);
		draw->AddRectFilled(text, ImVec2(text.x + size.x, text.y + size.y), background);
		draw->AddText(text, color, label.c_str());
	}
}

void DX12NativeScene::LoadSettings(json& input)
{
	outdoorShadowOffloading = input.value("OutdoorShadowOffloading", false);
	debugOffloadLights.store(input.value("DebugNativeLights", false), std::memory_order_relaxed);
	const auto profile = input.value("FullRT", json::object());
	outdoorFullRT = profile.value("OutdoorShadowOffloading", false);
	debugRTLights.store(profile.value("DebugNativeLights", false), std::memory_order_relaxed);
	fullRTQuality = DX12Native::SanitizeRTQuality(profile.value("ShadowQualityMode", DX12Native::kShadowQualityQuality));
	const auto legacyCharacterInterval = std::clamp(input.value("CharacterUpdateInterval", 1u), 1u, 2u);
	npcUpdateInterval = std::clamp(input.value("NPCUpdateInterval", legacyCharacterInterval), 1u, 2u);
	playerUpdateInterval = std::clamp(input.value("PlayerUpdateInterval", legacyCharacterInterval), 1u, 2u);
	uint32_t unify = profile.value("RuntimeUnificationRadius", DX12Native::kDefaultRuntimeUnificationRadius);
	uint32_t exclude = profile.value("PreparedExclusionRadius", DX12Native::kDefaultPreparedExclusionRadius);
	if (!profile.contains("AdditivePreparedEmission")) {
		if (unify == DX12Native::kLegacyRuntimeUnificationRadius)
			unify = DX12Native::kDefaultRuntimeUnificationRadius;
		if (exclude == DX12Native::kLegacyPreparedExclusionRadius)
			exclude = DX12Native::kDefaultPreparedExclusionRadius;
	}
	runtimeUnificationRadius.store(DX12Native::SanitizeFullShadowRadius(unify), std::memory_order_relaxed);
	preparedExclusionRadius.store(DX12Native::SanitizeFullShadowRadius(exclude), std::memory_order_relaxed);
	additivePreparedEmission.store(profile.value("AdditivePreparedEmission", true), std::memory_order_relaxed);
	lightObservationFrames.store(std::clamp(profile.value("LightObservationFrames", DX12Native::kDefaultLightObservationFrames), 1u, DX12Native::kMaxLightObservationFrames), std::memory_order_relaxed);
	std::scoped_lock lock(runtimeLightMutex);
	ResetFullLightInventory();
}

void DX12NativeScene::SaveSettings(json& output)
{
	output = { { "OutdoorShadowOffloading", outdoorShadowOffloading.load(std::memory_order_relaxed) },
		{ "DebugNativeLights", debugOffloadLights.load(std::memory_order_relaxed) },
		{ "NPCUpdateInterval", npcUpdateInterval }, { "PlayerUpdateInterval", playerUpdateInterval },
		{ "FullRT", { { "OutdoorShadowOffloading", outdoorFullRT.load(std::memory_order_relaxed) }, { "ShadowQualityMode", fullRTQuality },
						{ "DebugNativeLights", debugRTLights.load(std::memory_order_relaxed) },
						{ "RuntimeUnificationRadius", runtimeUnificationRadius.load(std::memory_order_relaxed) },
						{ "PreparedExclusionRadius", preparedExclusionRadius.load(std::memory_order_relaxed) },
						{ "AdditivePreparedEmission", additivePreparedEmission.load(std::memory_order_relaxed) },
						{ "LightObservationFrames", lightObservationFrames.load(std::memory_order_relaxed) } } } };
}

void DX12NativeScene::RestoreDefaultSettings()
{
	outdoorShadowOffloading = false;
	outdoorFullRT = false;
	debugOffloadLights.store(false, std::memory_order_relaxed);
	debugRTLights.store(false, std::memory_order_relaxed);
	fullRTQuality = DX12Native::kShadowQualityQuality;
	npcUpdateInterval = playerUpdateInterval = 1u;
	runtimeUnificationRadius.store(DX12Native::kDefaultRuntimeUnificationRadius, std::memory_order_relaxed);
	preparedExclusionRadius.store(DX12Native::kDefaultPreparedExclusionRadius, std::memory_order_relaxed);
	additivePreparedEmission.store(true, std::memory_order_relaxed);
	lightObservationFrames.store(DX12Native::kDefaultLightObservationFrames, std::memory_order_relaxed);
	std::scoped_lock lock(runtimeLightMutex);
	ResetFullLightInventory();
}

bool DX12NativeScene::AllowsNativeSceneWork() const
{
	const auto& control = globals::features::dx12Control;
	return control.IsShadowOffloadMode() || control.IsFullRTMode() || control.IsFullNativeMode();
}

bool DX12NativeScene::AllowsOutdoorContribution() const
{
	if (globals::features::dx12Control.IsFullNativeMode())
		return true;  // Full Native preparation is independent of the shadow-mode outdoor toggles.
	return globals::features::dx12Control.IsFullRTMode() ?
	           outdoorFullRT.load(std::memory_order_relaxed) :
	           outdoorShadowOffloading.load(std::memory_order_relaxed);
}

bool DX12NativeScene::CanOffloadShadowsInCurrentCell() const
{
	if (globals::game::ui && globals::game::ui->IsMenuOpen(RE::MainMenu::MENU_NAME))
		return false;
	const auto* cell = Util::GetPlayerCell();
	return cell && AllowsScenePreparation(cell->IsExteriorCell());
}

DX12::SCMNativeMode DX12NativeScene::GetFrameNativeMode() const
{
	if (!loaded || globals::game::isVR || !globals::features::dx12Control.IsActive() ||
		globals::features::dx12Control.UsesExclusiveMaterials() ||
		globals::features::dx12Resources.IsLoading() || !globals::game::graphicsState ||
		frameNativeModeID.load(std::memory_order_acquire) != globals::game::graphicsState->GetFrameCount())
		return DX12::SCMNativeMode::Disabled;
	return frameNativeMode.load(std::memory_order_acquire);
}

bool DX12NativeScene::OwnsStaticForLight(RE::BSShadowLight* light, int32_t slot) const
{
	// SCM keeps raster dynamic casters unconditionally. Static casters may be
	// omitted only when this exact runtime light was matched to a native emitter
	// in the current frame; a nearby prepared light is not sufficient proof.
	if (!light || slot < 0 ||
		light->GetIsFrustumOrDirectionalLight() || !globals::game::graphicsState)
		return false;
	const auto scene = acceleration.GetScene();
	const auto lights = shadowLights.load(std::memory_order_acquire);
	const auto* ni = light->light.get();
	if (!scene || !scene->acceleration || !lights || !ni ||
		scene->scope != shadowLightScope.load(std::memory_order_acquire))
		return false;

	const uint32_t frame = globals::game::graphicsState->GetFrameCount();
	std::scoped_lock lock(runtimeLightMutex);
	if (runtimeLightFrame != frame)
		return false;

	const auto found = std::ranges::find_if(runtimeLightSamples, [ni](const RuntimeLightSample& sample) {
		return sample.source == ni;
	});
	if (found == runtimeLightSamples.end())
		return false;

	// The shader admits only the published prepared lights. Never suppress a
	// raster static caster for a light not actually selected for DX12 tracing.
	const size_t limit = std::min(lights->size(), size_t{ DX12Native::kMaxShadowLights });
	for (size_t i = 0; i < limit; ++i) {
		const auto& candidate = (*lights)[i];
		if (candidate.referenceID != 0 && candidate.referenceID == found->referenceID) {
			ownershipGranted.fetch_add(1, std::memory_order_relaxed);
			return true;
		}
	}
	return false;
}

void DX12NativeScene::ObserveRuntimeLight(RE::BSShadowLight* light, uint32_t referenceID,
	bool /*flickers*/, const RE::NiPoint3& restOrigin)
{
	if (!loaded || globals::game::isVR || !globals::features::dx12Control.IsActive() ||
		!light || light->GetIsFrustumOrDirectionalLight() || !globals::game::graphicsState)
		return;
	auto* ni = light->light.get();
	const auto lights = shadowLights.load(std::memory_order_acquire);
	if (!ni || !lights)
		return;
	const auto& rt = ni->GetLightRuntimeData();
	const auto& position = ni->world.translate;
	if (!std::isfinite(rt.radius.x) || rt.radius.x <= 0.0f ||
		!std::isfinite(rt.fade) || !std::isfinite(rt.diffuse.red) ||
		!std::isfinite(rt.diffuse.green) || !std::isfinite(rt.diffuse.blue) ||
		!std::isfinite(position.x) || !std::isfinite(position.y) || !std::isfinite(position.z))
		return;

	const DX12::PreparedLight* matched = nullptr;
	if (referenceID != 0) {
		const auto it = std::ranges::find_if(*lights, [referenceID](const auto& candidate) {
			return candidate.referenceID == referenceID;
		});
		if (it == lights->end())
			return;  // Never let a different nearby light inherit this source's animation.
		matched = &*it;
	} else {
		float bestDistanceSquared = std::numeric_limits<float>::infinity();
		for (const auto& candidate : *lights) {
			const float dx = candidate.position.x - restOrigin.x;
			const float dy = candidate.position.y - restOrigin.y;
			const float dz = candidate.position.z - restOrigin.z;
			const float errorSquared = dx * dx + dy * dy + dz * dz;
			const float tolerance = std::clamp(candidate.radius * 0.01f, 4.0f, 32.0f);
			if (std::isfinite(errorSquared) && errorSquared < bestDistanceSquared &&
				errorSquared <= tolerance * tolerance) {
				bestDistanceSquared = errorSquared;
				matched = &candidate;
			}
		}
	}
	if (!matched)
		return;
	DX12::PreparedLight live = *matched;
	live.position = float3{ position.x, position.y, position.z };
	live.radius = rt.radius.x;
	live.color = float3{ rt.diffuse.red, rt.diffuse.green, rt.diffuse.blue };
	live.fade = rt.fade;
	const uint32_t frame = globals::game::graphicsState->GetFrameCount();
	std::scoped_lock lock(runtimeLightMutex);
	if (runtimeLightFrame != frame) {
		runtimeLightFrame = frame;
		runtimeLightSamples.clear();
	}
	// A prepared emitter must not accidentally account for two different SCM
	// lights that happen to occupy the same position.
	const auto it = std::ranges::find_if(runtimeLightSamples, [ni](const auto& sample) {
		return sample.source == ni;
	});
	if (it != runtimeLightSamples.end()) {
		it->referenceID = matched->referenceID;
		it->value = live;
	} else if (runtimeLightSamples.size() < DX12Native::kMaxShadowLights &&
			   !std::ranges::any_of(runtimeLightSamples, [&](const auto& sample) {
				   return sample.referenceID == matched->referenceID;
			   })) {
		runtimeLightSamples.push_back({ ni, matched->referenceID, live });
	}
}

bool DX12NativeScene::WantsRenderPassHook() const
{
	return globals::features::dx12Control.IsActive() && !globals::game::isVR;
}

bool DX12NativeScene::WantsPreShadowMapsHook() const { return WantsRenderPassHook(); }
bool DX12NativeScene::WantsOpaqueRasterReadyHook() const { return WantsRenderPassHook(); }
bool DX12NativeScene::WantsDepthPrepassReadyHook() const { return WantsRenderPassHook(); }

void DX12NativeScene::OnDepthPrepassReady()
{
	if (globals::features::dx12Control.WantsMaterialPreparation()) {
		DispatchFullNativeMaterial();
		return;
	}
	if (!earlyTraceExperiment.load(std::memory_order_relaxed) || !globals::state || !globals::state->IsDeveloperMode() ||
		GetFrameNativeMode() == DX12::SCMNativeMode::Disabled)
		return;
	CS_GPU_PASS("DX12NativeScene::DepthPrepassReady");
	// The same combined mask is produced. The later hook remains the fallback.
	OnOpaqueRasterReady();
}

void DX12NativeScene::PrepareLoadingScene(std::shared_ptr<const DX12::Grid> grid)
{
	ApplyPendingLoadingReset();
	if (!grid || !globals::features::dx12Resources.IsLoading() || !globals::features::dx12Control.IsActive() || !AllowsNativeSceneWork() ||
		!globals::d3d::device || !globals::d3d::context ||
		!std::ranges::any_of(grid->resident, [](const auto& tile) { return tile && !tile->shapes.empty(); }))
		return;
	nativeSessionStarted = true;
	if (acceleration.Start(globals::d3d::device, globals::d3d::context))
		acceleration.RequestStaged(std::move(grid));
}

void DX12NativeScene::PreShadowMaps()
{
	if (backend && !GraphicsBackend::CheckNativeDeviceHealth(backend->d3d12Device.get(), backend->d3d11Device.get())) return;
	if (!loaded || globals::game::isVR || !globals::features::dx12Control.IsActive()) {
		OnRuntimeDisabled();
		return;
	}
	ApplyPendingLoadingReset();
	if (globals::features::dx12Resources.IsLoading() || !globals::state || !globals::game::graphicsState ||
		!globals::state->startupMenuInitializationComplete.load(std::memory_order_acquire) ||
		(globals::game::ui && globals::game::ui->IsMenuOpen(RE::MainMenu::MENU_NAME))) {
		frameNativeModeID.store(UINT32_MAX, std::memory_order_release);
		return;
	}
	if (!CanOffloadShadowsInCurrentCell()) {
		if (nativeSessionStarted)
			OnRuntimeDisabled();
		return;
	}
	nativeSessionStarted = true;
	const uint32_t frame = globals::game::graphicsState->GetFrameCount();
	const bool fullNative = globals::features::dx12Control.UsesExclusiveMaterials();
	if (!fullNative && frameNativeModeID.load(std::memory_order_acquire) != frame) {
		const auto& control = globals::features::dx12Control;
		const auto mode = DX12::SelectSCMNativeMode(control.IsActive(), globals::game::isVR,
			control.IsShadowOffloadMode(), control.IsFullRTMode(), CanOffloadShadowsInCurrentCell());
		const auto previous = frameNativeMode.exchange(mode, std::memory_order_acq_rel);
		const bool exact = mode == DX12::SCMNativeMode::FullRT && globals::state->IsDeveloperMode() && exactShadowLights.load(std::memory_order_relaxed);
		const bool previousExact = frameExactShadowLights.exchange(exact, std::memory_order_acq_rel);
		if (previous != mode || previousExact != exact) {
			std::scoped_lock lock(runtimeLightMutex);
			ResetFullLightInventory();
			runtimeLightFrame = UINT32_MAX;
			runtimeLightSamples.clear();
		}
		frameNativeModeID.store(frame, std::memory_order_release);
	}
	auto grid = globals::features::dx12Resources.GetGrid();
	if (!grid || grid->requested.empty() || !grid->requested.front().scope ||
		(fullNative && grid->requested.front().scope != CurrentAttachedScope())) {
		if (!fullNative) {
			shadowLightScope.store(0, std::memory_order_release);
			shadowLights.store(nullptr, std::memory_order_release);
			std::scoped_lock lock(runtimeLightMutex);
			ResetFullLightInventory();
		}
		return;
	}
	if (fullNative) {
		// The static scene remains independent of moving character casters.
		if (!backend) {
			std::string reason;
			backend = GraphicsBackend::Create(globals::d3d::device, globals::d3d::context, reason);
		}
		if (backend) {
			globals::features::nativeLLF.ObserveFrame(grid,grid->requested.front().scope,frame,backend->d3d12Device.get());
			NativePBR::PumpNativeTextureSubstitution(backend->d3d12Device.get());
			const auto size = globals::features::upscaling.GetNativeRenderSize(globals::state->frameCount, {});
			if (std::isfinite(size.x) && std::isfinite(size.y) && size.x >= 1.0f && size.y >= 1.0f &&
				size.x <= float(D3D12_REQ_TEXTURE2D_U_OR_V_DIMENSION) && size.y <= float(D3D12_REQ_TEXTURE2D_U_OR_V_DIMENSION)) {
				if (!fullNativeDirect) fullNativeDirect = std::make_unique<DX12Native::DirectLightingTrace>();
				fullNativeDirect->Prepare(*backend, frame, uint32_t(size.x), uint32_t(size.y));
			}
			nativeWater.Update(*grid,globals::d3d::device,globals::d3d::context,frame);
			if (!characterCasters) characterCasters = std::make_unique<DX12Native::NativeCharacterCasters>();
			// Acquire the owned pose early, then admit the recorded work at
			// the opaque boundary after rigid mover observations.
			if (!globals::state->isMapMenuOpen && !globals::state->nativeFirstPersonDepth &&
				!(globals::state->permutationData.ExtraShaderDescriptor & static_cast<uint32_t>(State::ExtraShaderDescriptors::IsReflections)))
				characterCasters->PrepareActors(*backend, frame, grid->requested.front().scope, npcUpdateInterval, playerUpdateInterval);
		}
		if (acceleration.Start(globals::d3d::device, globals::d3d::context))
			acceleration.Request(std::move(grid));
		return;
	}
	shadowLightScope.store(grid->requested.front().scope, std::memory_order_release);
	// SCM reads a single per-frame publication without re-enumerating tiles
	// for every shadow light; the same ordered sources feed RayQuery.
	if (GetFrameNativeMode() != DX12::SCMNativeMode::FullRT)
		shadowLights.store(std::make_shared<const std::vector<DX12::PreparedLight>>(
							   globals::features::dx12Resources.GetPreparedLights()),
			std::memory_order_release);
	// Only a revision-coalesced mailbox handoff on this thread. All BLAS/TLAS
	// allocations and command recording run as bounded shared-pool tasks.
	if (acceleration.Start(globals::d3d::device, globals::d3d::context))
		acceleration.Request(std::move(grid));
}

void DX12NativeScene::ResetFullLightInventory()
{
	lightWorker.Reset();
	fullRuntimeLights.clear();
	fullRequestedGrid.reset();
	fullRuntimeSnapshot.reset();
	fullRequestedRuntime.reset();
	fullRuntimeScope = 0;
	fullRuntimeCell = 0;
	fullLightVisit = 0;
	fullObserved = false;
}

bool DX12NativeScene::ObserveFullRuntimeLights()
{
	ZoneScopedN("DX12::Lights::Observe");
	const auto node = globals::game::smState ? globals::game::smState->shadowSceneNode[0] : nullptr;
	if (!node) {
		if (!fullRuntimeSnapshot)
			fullRuntimeSnapshot = std::make_shared<const std::vector<DX12Native::NativeRuntimeEmitter>>();
		return false;
	}
	bool dirty = !fullRuntimeSnapshot;
	const uint64_t visit = ++fullLightVisit;
	const bool preserveExact = frameExactShadowLights.load(std::memory_order_relaxed);
	const auto collect = [&](RE::BSLight* light, bool shadowLight) {
		if (!light || !light->pointLight || !light->light)
			return;
		auto* ni = light->light.get();
		auto [it, inserted] = fullRuntimeLights.try_emplace(ni);
		auto& cached = it->second;
		if (cached.seen == visit)
			return;
		cached.seen = visit;
		if (inserted) {
			cached.source = light->light;
			const auto flags = PointLightFlags::GetVanillaPointLightFlags(light, ni);
			cached.supported = !(flags & PointLightFlags::ToMask(PointLightFlags::Flags::Spot));
			cached.value.runtimeIdentity = reinterpret_cast<std::uintptr_t>(ni);
			DX12Native::ReadFullLightOwner(ni, cached.value.referenceID, cached.placedReference);
		}
		if (!cached.supported)
			return;
		const bool visible = !ni->GetFlags().any(RE::NiAVObject::Flag::kHidden);
		if (visible && !cached.sampled) {
			const auto& rt = ni->GetLightRuntimeData();
			const auto& position = ni->world.translate;
			cached.sampled = std::isfinite(rt.radius.x) && rt.radius.x > 0.0f &&
			                 std::isfinite(rt.fade) && rt.fade > 0.0f &&
			                 std::isfinite(rt.diffuse.red) && std::isfinite(rt.diffuse.green) && std::isfinite(rt.diffuse.blue) &&
			                 std::isfinite(position.x) && std::isfinite(position.y) && std::isfinite(position.z);
			if (cached.sampled) {
				auto& value = cached.value;
				value.position = float3{ position.x, position.y, position.z };
				value.radius = rt.radius.x;
				value.color = float3{ rt.diffuse.red, rt.diffuse.green, rt.diffuse.blue };
				value.fade = rt.fade;
				DX12Native::ReadFullLightRestPosition(ni, cached.placedReference, value.position);
			}
		}
		const bool active = visible && cached.sampled;
		dirty |= cached.active != active || cached.shadowLight != shadowLight;
		cached.active = active;
		cached.shadowLight = shadowLight;
	};
	if (node) {
		const auto& scene = node->GetRuntimeData();
		if (preserveExact)
			for (const auto& light : scene.activeShadowLights)
				collect(light.get(), true);
		for (const auto& light : scene.activeLights)
			collect(light.get(), false);
		if (!preserveExact)
			for (const auto& light : scene.activeShadowLights)
				collect(light.get(), false);
	}
	std::erase_if(fullRuntimeLights, [&](const auto& entry) {
		if (entry.second.seen == visit)
			return false;
		dirty |= entry.second.active;
		return true;
	});
	if (dirty) {
		auto snapshot = std::make_shared<std::vector<DX12Native::NativeRuntimeEmitter>>();
		snapshot->reserve(fullRuntimeLights.size());
		for (const auto& [identity, cached] : fullRuntimeLights)
			if (cached.active)
				snapshot->push_back({ cached.value, cached.placedReference, cached.shadowLight });
		fullRuntimeSnapshot = std::move(snapshot);
	}
	return true;
}

std::shared_ptr<const DX12Native::NativeLightPublication> DX12NativeScene::CollectFullRTLights(uint32_t frame)
{
	std::scoped_lock lock(runtimeLightMutex);
	const auto grid = globals::features::dx12Resources.GetGrid();
	const auto* cell = Util::GetPlayerCell();
	const uint32_t cellID = cell ? cell->GetFormID() : 0;
	const uint32_t scope = shadowLightScope.load(std::memory_order_acquire);
	if (!grid || !scope || !cellID || grid->requested.front().scope != scope)
		return {};
	if (fullRuntimeScope != scope || fullRuntimeCell != cellID) {
		ResetFullLightInventory();
		fullRuntimeScope = scope;
		fullRuntimeCell = cellID;
	}
	if (!fullObserved || DX12Native::NativeLightObservationDue(frame, fullLastObservation,
							 lightObservationFrames.load(std::memory_order_relaxed))) {
		fullObserved = ObserveFullRuntimeLights();
		fullLastObservation = frame;
	}
	if (!fullRuntimeSnapshot)
		return lightWorker.GetReady();
	const DX12Native::NativeLightSettings settings{
		runtimeUnificationRadius.load(std::memory_order_relaxed),
		preparedExclusionRadius.load(std::memory_order_relaxed),
		additivePreparedEmission.load(std::memory_order_relaxed),
		frameExactShadowLights.load(std::memory_order_relaxed)
	};
	const bool gridChanged = !fullRequestedGrid ||
	                         (fullRequestedGrid != grid && (fullRequestedGrid->resident != grid->resident ||
															   fullRequestedGrid->predictiveResident != grid->predictiveResident));
	const bool dirty = gridChanged || fullRequestedRuntime != fullRuntimeSnapshot ||
	                   fullRequestedSettings != settings || (lightWorker.NeedsRetry() && DX12Native::NativeLightObservationDue(frame, fullLastRequestFrame, lightObservationFrames.load(std::memory_order_relaxed)));
	// Promote the completed replacement before admitting another GPU upload.
	auto ready = lightWorker.GetReady();
	if (dirty && backend && lightWorker.Request(*backend, grid, fullRuntimeSnapshot, settings, cellID)) {
		fullRequestedGrid = grid;
		fullRequestedRuntime = fullRuntimeSnapshot;
		fullRequestedSettings = settings;
		fullLastRequestFrame = frame;
	} else if (!gridChanged) {
		fullRequestedGrid = grid;
	}
	return ready;
}

// Only opaque identities and frame-local origin values are submitted to native tracing.
void DX12NativeScene::ObserveScheduledShadowOrigin(const RE::NiLight* light, const RE::NiPoint3& origin)
{
	if (!frameExactShadowLights.load(std::memory_order_relaxed) || GetFrameNativeMode() != DX12::SCMNativeMode::FullRT ||
		!light || !std::isfinite(origin.x) || !std::isfinite(origin.y) || !std::isfinite(origin.z))
		return;
	const auto frame = globals::game::graphicsState->GetFrameCount();
	std::scoped_lock lock(runtimeLightMutex);
	if (scheduledOriginsFrame != frame) {
		scheduledOrigins.clear();
		scheduledOriginsFrame = frame;
	}
	if (scheduledOrigins.size() < DX12::kMaxPreparedLights)
		scheduledOrigins.try_emplace(reinterpret_cast<uintptr_t>(light), float3{ origin.x, origin.y, origin.z });
}

std::shared_ptr<const DX12Native::NativeScreenProbe::MaterialFrame> DX12NativeScene::GetFullNativeMaterial(uint32_t frame) const
{
	return globals::features::nativePBR.Get(frame);
}

std::shared_ptr<const DX12Native::IndirectLightingFrame> DX12NativeScene::GetFullNativeIndirect(uint32_t frame) const
{
	return globals::features::nativeIBL.loaded ? globals::features::nativeIBL.Get(frame) : nullptr;
}

std::shared_ptr<const DX12Native::NativeWorldFrame> DX12NativeScene::GetWorldFrame(uint32_t engineFrame, uint32_t pluginFrame) const
{
	const auto publication = worldFrame.load(std::memory_order_acquire);
	return publication && publication->Matches(engineFrame, pluginFrame) ? publication : nullptr;
}

void DX12NativeScene::ObserveWorldCamera(const globals::FrameBuffer& camera)
{
	using namespace DX12Native;
	const auto* state = globals::state;
	if (!globals::features::dx12Control.UsesExclusiveMaterials() || globals::game::isVR ||
		!state || !globals::game::graphicsState || !state->inWorld || state->nativeFirstPersonDepth ||
		(state->permutationData.ExtraShaderDescriptor & static_cast<uint32_t>(State::ExtraShaderDescriptors::IsReflections)))
		return;
	const auto engine = globals::game::graphicsState->GetFrameCount();
	const auto plugin = state->frameCount;
	if (GetWorldFrame(engine, plugin)) return;
	const auto* identity = RE::Main::WorldRootCamera();
	// The in-world upload is the actual GPU constant buffer after feature fixups.
	// Do not compare it with a separately timed engine camera-table entry: the
	// two can differ legitimately, especially in their previous-frame matrices.
	const auto finiteMatrix = [](const Matrix& m) {
		for (uint32_t row = 0; row < 4; ++row)
			for (uint32_t col = 0; col < 4; ++col)
				if (!std::isfinite(m.m[row][col])) return false;
		return true;
	};
	if (!identity || !finiteMatrix(camera.CameraViewProj) || !finiteMatrix(camera.CameraViewProjInverse) ||
		!std::isfinite(camera.CameraPosAdjust.x) || !std::isfinite(camera.CameraPosAdjust.y) ||
		!std::isfinite(camera.CameraPosAdjust.z)) {
		++rejectedWorldCameraUploads;
		return;
	}
	// Invalid historical data resets temporal consumers, never current color.
	const bool historyFinite = finiteMatrix(camera.CameraPreviousViewProjUnjittered) &&
		std::isfinite(camera.CameraPreviousPosAdjust.x) &&
		std::isfinite(camera.CameraPreviousPosAdjust.y) &&
		std::isfinite(camera.CameraPreviousPosAdjust.z);
	const auto& upscaling = globals::features::upscaling;
	const auto size = upscaling.GetNativeRenderSize(plugin, {});
	if (!std::isfinite(size.x) || !std::isfinite(size.y) || size.x < 1 || size.y < 1 ||
		!std::isfinite(state->screenSize.x) || !std::isfinite(state->screenSize.y) ||
		state->screenSize.x < 1 || state->screenSize.y < 1 || !globals::game::cameraNear || !globals::game::cameraFar) return;
	const auto jitter = upscaling.GetNativeRasterJitter(plugin, uint32_t(size.x), uint32_t(size.y));
	if (!jitter.valid) return;
	auto frame = std::make_shared<NativeWorldFrame>();
	frame->camera = camera;
	if (!historyFinite) {
		frame->camera.CameraPreviousViewProjUnjittered = camera.CameraViewProjUnjittered;
		frame->camera.CameraPreviousPosAdjust = camera.CameraPosAdjust;
	}
	frame->engineFrame = engine; frame->pluginFrame = plugin;
	frame->cameraIdentity = reinterpret_cast<uintptr_t>(identity);
	frame->width = uint32_t(size.x); frame->height = uint32_t(size.y);
	frame->displayWidth = uint32_t(state->screenSize.x); frame->displayHeight = uint32_t(state->screenSize.y);
	frame->jitter = jitter;
	frame->cameraNear = *globals::game::cameraNear; frame->cameraFar = *globals::game::cameraFar;
	frame->cameraFov = Util::GetVerticalFOVRad();
	frame->reverseZ = globals::features::reverseZ.IsActive();
	if (!std::isfinite(frame->cameraNear) || !std::isfinite(frame->cameraFar) || !std::isfinite(frame->cameraFov) ||
		frame->cameraNear <= 0 || frame->cameraFar <= frame->cameraNear || frame->cameraFov <= 0) return;
	const auto previous = worldFrame.load(std::memory_order_acquire);
	const bool consecutive = historyFinite && previous && previous->engineFrame + 1u == engine && previous->pluginFrame + 1u == plugin &&
		previous->cameraIdentity == frame->cameraIdentity && previous->width == frame->width && previous->height == frame->height &&
		previous->displayWidth == frame->displayWidth && previous->displayHeight == frame->displayHeight &&
		previous->reverseZ == frame->reverseZ && previous->cameraNear == frame->cameraNear &&
		previous->cameraFar == frame->cameraFar && std::abs(previous->cameraFov - frame->cameraFov) < 0.001f;
	if (consecutive) {
		frame->previousJitter = previous->jitter;
		frame->previousDynamicResolution1 = previous->camera.DynamicResolutionParams1;
		frame->previousDynamicResolution2 = previous->camera.DynamicResolutionParams2;
	}
	frame->resetHistory = !consecutive || state->ShouldResetHistory();
	worldFrame.store(std::move(frame), std::memory_order_release);
}

void DX12NativeScene::DispatchFullNativeMaterial(bool opaqueReady)
{
	if (!loaded || globals::game::isVR || !globals::features::dx12Control.WantsMaterialPreparation() ||
		!globals::game::graphicsState || !globals::state || globals::state->isMapMenuOpen ||
		globals::features::dx12Resources.IsLoading() || !nativeSessionStarted || globals::state->nativeFirstPersonDepth ||
		(globals::state->permutationData.ExtraShaderDescriptor & static_cast<uint32_t>(State::ExtraShaderDescriptors::IsReflections)))
		return;
	CS_GPU_PASS("DX12NativeScene::FullNativeMaterial");
	const auto frame = globals::game::graphicsState->GetFrameCount();
	globals::features::upscaling.nativeComposite.PollFullNative(frame);
	globals::features::nativeIBL.Poll(frame);
	if (fullNativeDirect)
		fullNativeDirect->Poll(frame);
	globals::features::nativePBR.Poll(frame);
	auto scene = acceleration.GetScene();
	const auto grid = globals::features::dx12Resources.GetGrid();
	if (scene && (!grid || grid->requested.empty() || scene->scope != grid->requested.front().scope ||
		scene->geometryRevision != grid->geometryRevision || !scene->materialEvaluation || !scene->shadingGeometry))
		scene.reset();
	if (!backend) {
		std::string reason;
		backend = GraphicsBackend::Create(globals::d3d::device, globals::d3d::context, reason);
		if (!backend)
			return;
	}
	if (!opaqueReady) {
		const auto size = globals::features::upscaling.GetNativeRenderSize(globals::state->frameCount, {});
		if (std::isfinite(size.x) && std::isfinite(size.y) && size.x >= 1.0f && size.y >= 1.0f &&
			size.x <= float(D3D12_REQ_TEXTURE2D_U_OR_V_DIMENSION) && size.y <= float(D3D12_REQ_TEXTURE2D_U_OR_V_DIMENSION)) {
			if (!fullNativeDirect) fullNativeDirect = std::make_unique<DX12Native::DirectLightingTrace>();
			fullNativeDirect->Prepare(*backend, frame, uint32_t(size.x), uint32_t(size.y));
		}
		return;
	}
	// Infrequent ownership sweep, not a frame-age eviction. Engine references
	// determine lifetime; visibility never participates in the decision.
	if(frame%120u==0u) acceleration.RetireUnownedGeometryMaterials([&](uintptr_t key) {
		proceduralPlacementWitnesses.erase(key);
	});
	const auto world = GetWorldFrame(frame, globals::state->frameCount);
	if (!world) { if (frame % 120u == 0u) logger::warn("[D01] frame={} NativePBR rejected: missing current world camera pluginFrame={}", frame, globals::state->frameCount); return; }
	const float2 viewport{ float(world->width), float(world->height) };
	if (!std::isfinite(viewport.x) || !std::isfinite(viewport.y) || viewport.x < 1.0f || viewport.y < 1.0f)
		return;
	if (globals::features::nativePBR.WantsFrame(frame)) {
		if (!raster.Get(frame)) {
			auto* renderer = globals::game::renderer;
			auto* motion = renderer ? Util::AsReal(renderer->GetRuntimeData().renderTargets[RE::RENDER_TARGETS::kMOTION_VECTOR].texture) : nullptr;
			raster.Capture(*backend, Util::GetCurrentSceneDepthSRV(false), &world->camera, frame, motion, world->jitter, world->reverseZ);
		}
		if (!GraphicsBackend::CheckNativeDeviceHealth(backend->d3d12Device.get(), backend->d3d11Device.get())) return;
		globals::features::nativePBR.Dispatch(*backend, raster.Get(frame), scene, frame, uint32_t(viewport.x), uint32_t(viewport.y), opaqueReady, GetFullNativeQuality(frame), rawInputCapture.GetForFrame(frame), acquisition, &acceleration);
	}
	const auto material = globals::features::nativePBR.Get(frame);
	if (frame % 120u == 0u || (DX12Native::DiagnosticGates::FrameMask(frame, globals::state && globals::state->IsDeveloperMode()) & DX12Native::DiagnosticGates::TraceMask)) logger::info("[D01] frame={} NativePBR status {}", frame, globals::features::nativePBR.GetDiagnostics().dump());
	if (!material)
		return;
	if (fullNativeDirect && fullNativeDirect->Get(frame))
		return;
	const auto lightGrid = grid && !grid->requested.empty() && grid->requested.front().scope == material->scope &&
		grid->geometryRevision == material->geometryRevision ? grid : nullptr;
	const auto lights = globals::features::nativeLLF.CollectDirectInputs(lightGrid, material->scope, material->geometryRevision, frame, opaqueReady, backend->d3d12Device.get());
	if (!lights) { if (frame % 120u == 0u) logger::warn("[D01] frame={} direct lighting rejected: no light inputs", frame); return; }
	if (!fullNativeDirect)
		fullNativeDirect = std::make_unique<DX12Native::DirectLightingTrace>();
	// Direct illumination is independent of secondary geometry; visibility evidence
	// describes resident casters only, and spots require a valid live projection.
	fullNativeDirect->Dispatch(*backend, material, lights->points, lights->available,
		lights->directional, uint32_t(viewport.x), uint32_t(viewport.y),
		globals::features::foliageLighting.loaded && globals::features::foliageLighting.GetCommonBufferData().EnableFoliageScattering != 0,
		characterCasters ? characterCasters->Get(frame, material->scope) : nullptr, GetFullNativeQuality(frame), lights->clusters, lights->packedPoints);
}

void DX12NativeScene::ResetFullNativeEnvironment()
{
	if (!globals::features::dx12Control.UsesExclusiveMaterials())
		return;
	if (globals::features::nativePBR.HasEvaluator())
		globals::features::upscaling.nativeComposite.ResetFullNative();
	worldFrame.store(nullptr, std::memory_order_release);
	globals::features::nativeIBL.InvalidateGeneration();
	globals::features::nativeCubemaps.InvalidateGeneration();
}

void DX12NativeScene::DispatchFullNativeIndirect()
{
	if (backend && !GraphicsBackend::CheckNativeDeviceHealth(backend->d3d12Device.get(), backend->d3d11Device.get())) return;
	using namespace DX12Native;
	using namespace DX12Native::MaterialFrameContract;
	if (!loaded || !globals::features::dx12Control.WantsMaterialPreparation() ||
		!globals::state || !globals::game::graphicsState || globals::state->isMapMenuOpen ||
		globals::features::dx12Resources.IsLoading() || !nativeSessionStarted || globals::state->nativeFirstPersonDepth ||
		(globals::state->permutationData.ExtraShaderDescriptor & static_cast<uint32_t>(State::ExtraShaderDescriptors::IsReflections)))
		return;
	const auto frame = globals::game::graphicsState->GetFrameCount();
	if (!backend)
		return;
	const auto material = GetFullNativeMaterial(frame);
	if (!material || !material->scope)
		return;
	if (!globals::features::dx12Control.UsesLegacyReflectionCapture() &&
		globals::features::nativeCubemaps.loaded && globals::features::nativeIBL.loaded) {
		bool environmentChanged = false;
		const auto stamp = globals::features::nativeCubemaps.Prepare(material->scope, frame, environmentChanged);
		if (environmentChanged)
			globals::features::nativeIBL.InvalidateGeneration();
		globals::features::nativeIBL.Dispatch(*backend, material, globals::features::nativeCubemaps.Get(), stamp,
			characterCasters ? characterCasters->Get(frame, material->scope) : nullptr, GetFullNativeQuality(frame),
			globals::features::dx12Control.NativeSSREnabled() ? GetFullNativeDirect(frame) : nullptr);
	}
	globals::features::upscaling.nativeComposite.ComposeFullNative(*backend, material, GetFullNativeDirect(frame), GetFullNativeIndirect(frame));
}

void DX12NativeScene::CaptureFullNativeEnvironment(ID3D11ShaderResourceView* sceneColor, uint32_t frame)
{
	if (globals::features::dx12Control.UsesLegacyReflectionCapture() || !globals::features::nativeCubemaps.loaded) return;
	if (backend && !GraphicsBackend::CheckNativeDeviceHealth(backend->d3d12Device.get(), backend->d3d11Device.get())) return;
	if (!loaded || !globals::features::dx12Control.WantsMaterialPreparation() || !nativeSessionStarted ||
		!globals::state || globals::state->isMapMenuOpen || globals::features::dx12Resources.IsLoading() || globals::state->nativeFirstPersonDepth ||
		(globals::state->permutationData.ExtraShaderDescriptor & static_cast<uint32_t>(State::ExtraShaderDescriptors::IsReflections)))
		return;
	if (!backend) {
		std::string reason;
		backend = GraphicsBackend::Create(globals::d3d::device, globals::d3d::context, reason);
		if (!backend)
			return;
	}
	globals::features::nativeCubemaps.Capture(*backend, sceneColor, frame,
		GetFullNativeMaterial(frame), GetFullNativeDirect(frame));
}

ID3D11ShaderResourceView* DX12NativeScene::BeginNativeFog(const DX12Native::FogRadianceGrid& fogGrid, const Matrix& clipToWorld, const float4& cameraData)
{
    if (!globals::features::dx12Control.WantsMaterialPreparation() || !backend || !globals::state ||
        !globals::game::graphicsState || globals::game::isVR || globals::state->isMapMenuOpen ||
        globals::features::dx12Resources.IsLoading() || GraphicsBackend::NativeDeviceLost()) return nullptr;
    const uint32_t frame=globals::game::graphicsState->GetFrameCount();
    auto grid=globals::features::dx12Resources.GetGrid();
    auto scene=acceleration.GetScene();
    if (!grid || grid->requested.empty() || !scene || scene->scope!=grid->requested.front().scope ||
        scene->scope!=CurrentAttachedScope() || scene->geometryRevision!=grid->geometryRevision) return nullptr;
    const auto inventory=globals::features::nativeLLF.CollectDirectInputs(grid,scene->scope,scene->geometryRevision,frame,false,backend->d3d12Device.get());
    auto characters=characterCasters?characterCasters->Get(frame,scene->scope):nullptr;
    if (!characters && characterCasters) characters=characterCasters->Get(frame-1u,scene->scope);
    const auto& camera=globals::game::frameBufferCached;
    const DX12Native::FogRadianceInputs inputs{inventory,scene,characters,clipToWorld,camera.GetCameraViewProjUnjittered(0),
        camera.GetCameraView(0),camera.GetCameraPosAdjust(0),cameraData,frame,globals::features::reverseZ.IsActive()};
    return nativeFog.Begin(globals::d3d::device,globals::d3d::context,fogGrid,inputs);
}

void DX12NativeScene::OnOpaqueRasterReady()
{
	if (backend && !GraphicsBackend::CheckNativeDeviceHealth(backend->d3d12Device.get(), backend->d3d11Device.get())) return;
	if (globals::features::dx12Control.WantsMaterialPreparation()) {
		if (!globals::state || globals::state->nativeFirstPersonDepth ||
			(globals::state->permutationData.ExtraShaderDescriptor & static_cast<uint32_t>(State::ExtraShaderDescriptors::IsReflections)))
			return;
		FinishFullNativeRasterDraws();
		if (backend && !GraphicsBackend::CheckNativeDeviceHealth(backend->d3d12Device.get(), backend->d3d11Device.get())) return;
		const auto grid = globals::features::dx12Resources.GetGrid();
		if (characterCasters && backend && globals::game::graphicsState && globals::state &&
			!globals::state->isMapMenuOpen && !globals::features::dx12Resources.IsLoading() &&
			!(globals::state->permutationData.ExtraShaderDescriptor &
				static_cast<uint32_t>(State::ExtraShaderDescriptors::IsReflections)) &&
			grid && !grid->requested.empty() && grid->requested.front().scope == CurrentAttachedScope())
			characterCasters->Publish(*backend, globals::game::graphicsState->GetFrameCount(), grid->requested.front().scope, npcUpdateInterval, playerUpdateInterval, grid->geometryRevision);
		DispatchFullNativeMaterial(true);
		DispatchFullNativeIndirect();
		return;
	}
	if (!loaded || globals::game::isVR || !globals::features::dx12Control.IsActive())
		return;
	if (!globals::game::graphicsState || !globals::state || globals::state->isMapMenuOpen ||
		(globals::state->permutationData.ExtraShaderDescriptor &
			static_cast<uint32_t>(State::ExtraShaderDescriptors::IsReflections)))
		return;
	// Only capture the depth and camera used by the independent shadow layer.
	const auto mode = GetFrameNativeMode();
	const bool fullRT = mode == DX12::SCMNativeMode::FullRT;
	if (mode != DX12::SCMNativeMode::ShadowOffload && !fullRT)
		return;

	CS_GPU_PASS("DX12NativeScene::OpaqueRasterReady");
	const uint32_t frame = globals::game::graphicsState->GetFrameCount();
	globals::features::upscaling.nativeComposite.RetireCompletedInputs();
	shadows.BeginFrame(frame);
	if (shadows.Get(frame))
		return;
	shadows.ReportSkipped(DX12Native::ShadowMaskTrace::Outcome::None);

	std::shared_ptr<const DX12Native::NativeLightPublication> fullInventory;
	if (fullRT) {
		if (!backend) {
			std::string reason;
			backend = GraphicsBackend::Create(globals::d3d::device, globals::d3d::context, reason);
			if (!backend)
				return;
		}
		fullInventory = CollectFullRTLights(frame);
	}
	const auto built = acceleration.GetScene();
	const auto lights = shadowLights.load(std::memory_order_acquire);
	if (!built || !built->acceleration || (fullRT ? !fullInventory : !lights) ||
		built->scope != shadowLightScope.load(std::memory_order_acquire))
		return shadows.ReportSkipped(DX12Native::ShadowMaskTrace::Outcome::NoScene);

	// Admit only matched runtime emitters that the SCM policy can account for.
	// Iterate the immutable prepared selection to preserve its deterministic order.
	std::vector<DX12::PreparedLight> liveLights;
	if (!fullRT) {
		std::scoped_lock lock(runtimeLightMutex);
		if (runtimeLightFrame != frame || runtimeLightSamples.empty())
			return shadows.ReportSkipped(DX12Native::ShadowMaskTrace::Outcome::NoLights);
		std::unordered_map<uint32_t, const DX12::PreparedLight*> liveByReference;
		liveByReference.reserve(runtimeLightSamples.size());
		for (const auto& sample : runtimeLightSamples)
			if (sample.referenceID)
				liveByReference.try_emplace(sample.referenceID, &sample.value);
		const size_t limit = std::min(lights->size(), size_t{ DX12Native::kMaxShadowLights });
		liveLights.reserve(std::min(limit, liveByReference.size()));
		for (size_t i = 0; i < limit; ++i) {
			const auto it = liveByReference.find((*lights)[i].referenceID);
			if (it != liveByReference.end())
				liveLights.push_back(*it->second);
		}
	}
	std::span<const DX12::PreparedLight> submittedLights = fullRT ?
	                                                           std::span<const DX12::PreparedLight>(fullInventory->lights) :
	                                                           std::span<const DX12::PreparedLight>(liveLights);
	uint32_t moving = 0;
	if (fullRT && frameExactShadowLights.load(std::memory_order_relaxed)) {
		std::scoped_lock lock(runtimeLightMutex);
		if (scheduledOriginsFrame == frame) {
			constexpr float kMinOriginShift = 0.25f;
			for (size_t i = 0; i < submittedLights.size(); ++i) {
				const auto it = scheduledOrigins.find(submittedLights[i].runtimeIdentity);
				if (it == scheduledOrigins.end())
					continue;
				const auto& p = submittedLights[i].position;
				const auto& q = it->second;
				const float dx = q.x - p.x, dy = q.y - p.y, dz = q.z - p.z;
				if (dx * dx + dy * dy + dz * dz < kMinOriginShift * kMinOriginShift)
					continue;
				if (!moving)
					lightsAtShadowOrigins.assign(submittedLights.begin(), submittedLights.end());
				lightsAtShadowOrigins[i].position = q;
				++moving;
			}
		}
		if (moving)
			submittedLights = lightsAtShadowOrigins;
	}
	const auto previousMoving = movingOriginCount.exchange(moving, std::memory_order_relaxed);
	// Until per-light history exists, reject the combined history on moving-origin frames.
	if (moving || previousMoving)
		globals::features::upscaling.nativeComposite.ResetShadowHistory();
	if (submittedLights.empty())
		return shadows.ReportSkipped(DX12Native::ShadowMaskTrace::Outcome::NoLights);

	if (!backend) {
		std::string reason;
		backend = GraphicsBackend::Create(globals::d3d::device, globals::d3d::context, reason);
		if (!backend)
			return;
	}

	const auto viewport = Util::ConvertToDynamic(globals::state->screenSize);
	const uint32_t viewportWidth = std::isfinite(viewport.x) && viewport.x > 0.0f ? uint32_t(viewport.x) : 0u;
	const uint32_t viewportHeight = std::isfinite(viewport.y) && viewport.y > 0.0f ? uint32_t(viewport.y) : 0u;
	if (!viewportWidth || !viewportHeight)
		return shadows.ReportSkipped(DX12Native::ShadowMaskTrace::Outcome::ViewportMismatch);
	raster.Capture(*backend, Util::GetCurrentSceneDepthSRV(false),
		&globals::game::frameBufferCached.nonVR, frame);
	const DX12Native::ShadowTraceControls controls{
		.viewportWidth = viewportWidth,
		.viewportHeight = viewportHeight,
		.quality = fullRT ? fullRTQuality : DX12Native::kShadowQualityOffloading,
		.captureDebugLights = WantsLightPreview(mode),
		.debugPreparedCount = fullRT ? fullInventory->preparedCount : 0u,
		.nativeLights = fullInventory,
		.uploadLights = moving != 0,
		.captureLightVisibility = fullRT && globals::state->IsDeveloperMode() && lightVisibilityExperiment.load(std::memory_order_relaxed)
	};
	shadows.Dispatch(*backend, raster.Get(frame), built, submittedLights, frame, controls);
}

void DX12NativeScene::ObserveMaterialDiscovery(const std::shared_ptr<const DX12::PreparedMaterialSource>& source,
	uint32_t pixel, uint32_t vertex, bool opaqueDraw)
{
	if (!source || !source->discoveryCollected) return;
	std::unique_lock lock(materialDiscoveryMutex,std::try_to_lock);
	if (!lock.owns_lock()) return;
	auto& seen = materialDiscoverySeen[((reinterpret_cast<uintptr_t>(source.get())>>4u)^pixel^vertex)%materialDiscoverySeen.size()];
	if (seen.pixel==pixel && seen.vertex==vertex && seen.opaqueDraw==opaqueDraw && seen.source.lock()==source) return;
	seen = {source,pixel,vertex,opaqueDraw};
	if (materialDiscoveryRows.size()>=4096u) { ++materialDiscoveryOverflow; return; }
	// Full canonical signature is the dedup key; no pointer-derived identity.
	// Length delimiters keep distinct role/path sequences distinct.
	std::string signature;
	const auto field = [&](std::string_view value) {
		signature += std::to_string(value.size()) + ":" + std::string(value);
	};
	const auto canonical = [](std::string_view path) {
		auto name=Util::ToLowerAscii(std::string(path));
		std::ranges::replace(name,'/','\\');
		if (name.starts_with("data\\textures\\")) name.erase(0,14);
		else if (name.starts_with("textures\\")) name.erase(0,9);
		return name;
	};
	field(Util::ToLowerAscii(source->textureSetEditorId));
	field(Util::ToLowerAscii(source->discoveryTxstPlugin));
	field(std::to_string(source->discoveryTxstLocalFormID));
	field(canonical(source->discoveryMeshPath));
	field(source->discoveryShapeName);
	field(std::to_string(source->authoredShaderFlags.value_or(0)));
	field(source->authoredShaderFlags?"authored":"unknown-authored");
	field(std::to_string(source->observedShaderFlags));
	field(std::to_string(pixel)); field(std::to_string(vertex));
	field(std::to_string(std::bit_cast<uint32_t>(source->alpha)));
	field(std::to_string(source->clampMode));
	field(std::to_string(source->discoveryGeometryClass));
	field(source->discoveryAlphaProperty?"alpha-property":"no-alpha-property");
	field(source->discoveryIntrinsicOpaqueGeometry?"intrinsic-opaque":"not-intrinsic-opaque");
	field(source->discoveryStationaryPlacement?"stationary":"unverified-motion");
	field(opaqueDraw?"opaque-draw":"non-opaque-or-unverified-draw");
	field(source->rasterOpaqueIceCandidate?"candidate":"not-candidate");
	field(source->rasterMaterialObjectEditorId);
	std::array<std::string,8> texturePaths{};
	for (size_t i=0;i<texturePaths.size();++i) {
		texturePaths[i]=canonical(source->texturePaths[i]);
		field(texturePaths[i]);
	}
	for (size_t i=0;i<source->rasterLandscapeEditorIds.size();++i) {
		field(source->rasterLandscapeEditorIds[i]);
		for (const auto& path:source->rasterLandscapeTextures[i]) field(canonical(path));
		field(std::to_string(std::bit_cast<uint32_t>(source->rasterLandscapeSnow[i])));
	}
	if (materialDiscoveryRows.contains(signature)) return;
	const auto catalog=NativePBR::MaterialCatalog::Shared().GetSnapshot();
	const uint32_t profile=catalog?catalog->FindIceProfile(source->textureSetEditorId):0u;
	const auto recipe=DX12Native::CompilePreparedMeshRecipe(*source,1u,1u,catalog.get(),
		source->rasterMaterialObjectEditorId,nullptr,nullptr,true);
	const bool supportedPermutation=NativePBR::IsOpaqueIceRasterDraw(pixel,vertex);
	const bool retirementOptIn=catalog && catalog->RetiresOpaqueIceAppearance(source->textureSetEditorId);
	const bool replacement=recipe && recipe->parameters.nativeOpaqueIceReplacement && opaqueDraw && supportedPermutation &&
		!(recipe->issues & (NativePBR::InvalidSnapshot|NativePBR::InvalidTexturePath|NativePBR::MissingRequiredTextures));
	json reasons=json::array();
	if(profile==0u) reasons.push_back("classification unknown");
	if(profile==1u) reasons.push_back("explicitly non-ice");
	if(!source->discoveryIntrinsicOpaqueGeometry) reasons.push_back("intrinsic opaque geometry unsupported");
	if(source->alpha!=1.0f || source->discoveryAlphaProperty) reasons.push_back("alpha-dependent material");
	if(!opaqueDraw) reasons.push_back("opaque raster publication not certified");
	if(!supportedPermutation) reasons.push_back("unsupported live permutation");
	if(!retirementOptIn) reasons.push_back("retirement not opted in");
	if(!recipe) reasons.push_back("unsupported preparation flags or technique");
	else if(recipe->issues & (NativePBR::InvalidSnapshot|NativePBR::InvalidTexturePath|NativePBR::MissingRequiredTextures))
		reasons.push_back("recipe rejected");
	if(!replacement && reasons.empty()) reasons.push_back("retirement recipe excluded");
	uint64_t fingerprint=14695981039346656037ull;
	for (const unsigned char c:signature) { fingerprint^=c; fingerprint*=1099511628211ull; }
	json row={
		{"signatureFingerprint",std::format("{:016x}",fingerprint)},
		{"observationRevision",materialDiscoveryRows.size()+1u},
		{"textureMetadataRevision",source->discoveryMetadataRevision},
		{"txstEditorId",source->textureSetEditorId},{"txstFormID",source->discoveryTxstFormID},{"txstLocalFormID",source->discoveryTxstLocalFormID},
		{"txstPlugin",source->discoveryTxstPlugin},{"ownerBaseFormID",source->discoveryBaseFormID},
		{"ownerBaseMeshPath",source->discoveryMeshPath},{"shapeName",source->discoveryShapeName},
		{"lightingTechnique",(pixel>>24u)&63u},{"pixelDescriptor",pixel},{"vertexDescriptor",vertex},
		{"authoredFlags",source->authoredShaderFlags?json(*source->authoredShaderFlags):json(nullptr)},
		{"observedFlags",source->observedShaderFlags},{"texturePathsByEngineSlot",texturePaths},
		{"materialAlpha",source->alpha},{"alphaProperty",source->discoveryAlphaProperty},
		{"geometryClass",source->discoveryGeometryClass},{"stationaryPlacementEvidence",source->discoveryStationaryPlacement},
		{"stableCoordinateAvailable",source->discoveryStationaryPlacement},
		{"stationaryCoordinateWitness",source->stationaryIceCoordinates},
		{"materialObjectEditorId",source->rasterMaterialObjectEditorId},{"iceProfile",profile},
		{"iceClassificationKnown",profile!=0u},{"explicitlyNonIce",profile==1u},
		{"intrinsicOpaqueGeometryEligible",source->discoveryIntrinsicOpaqueGeometry},
		{"supportedLivePermutation",supportedPermutation},{"opaqueDrawCertified",opaqueDraw},
		{"retirementOptIn",retirementOptIn},{"effectiveReplacementActivation",replacement},
		{"rejectionReasons",reasons},
		{"landscapeEditorIds",source->rasterLandscapeEditorIds},
		{"landscapeTexturePaths",source->rasterLandscapeTextures},{"landscapeSnow",source->rasterLandscapeSnow}
	};
	materialDiscoveryRows.emplace(std::move(signature),std::move(row));
}

void DX12NativeScene::DrawMaterialDiscovery()
{
	bool collect=collectMaterialDiscovery.load(std::memory_order_relaxed);
	if (ImGui::Checkbox("Collect observed NativePBR materials", &collect))
		collectMaterialDiscovery.store(collect,std::memory_order_relaxed);
	size_t count=0; uint32_t overflow=0;
	{
		std::scoped_lock lock(materialDiscoveryMutex);
		count=materialDiscoveryRows.size(); overflow=materialDiscoveryOverflow;
	}
	ImGui::Text("Material observations: %zu / 4096 (capacity misses: %u)",count,overflow);
	if (ImGui::Button("Export observed material catalog")) {
		json exported={{"schemaVersion",2},{"geometryClassLegend",{"unknown","stationary","moving_or_unverified","posed"}},
			{"materials",json::array()}};
		{
			std::scoped_lock lock(materialDiscoveryMutex);
			exported["capacityMisses"]=materialDiscoveryOverflow;
			for (const auto& [key,row]:materialDiscoveryRows) exported["materials"].push_back(row);
		}
		try {
			// Explicit developer action only. No frame-loop serialization.
			std::ofstream file("Data/SKSE/Plugins/NativePBRMaterialDiscovery.json",std::ios::trunc);
			file << exported.dump(2) << '\n';
			file.close();
			materialDiscoveryExportStatus=file?"Exported Data/SKSE/Plugins/NativePBRMaterialDiscovery.json":"Material export write failed";
		} catch (const std::exception& e) { materialDiscoveryExportStatus=e.what(); }
	}
	ImGui::SameLine();
	if (ImGui::Button("Clear material observations")) {
		std::scoped_lock lock(materialDiscoveryMutex);
		materialDiscoveryRows.clear(); materialDiscoverySeen={}; materialDiscoveryOverflow=0;
	}
	if (!materialDiscoveryExportStatus.empty()) ImGui::TextUnformatted(materialDiscoveryExportStatus.c_str());
}

void DX12NativeScene::BeginFullNativeRasterInputs()
{
	if (!globals::features::dx12Control.UsesExclusiveMaterials() || !globals::game::graphicsState) return;
	ZoneScopedN("DX12::RasterInputs::Begin");
	auto& draws = fullNativeRasterDraws;
	nativeSourceRevisionCache.clear();
	const auto oldInputs = draws.scene ? draws.scene->inputs : nullptr;
	// Preserve capacity while resetting frame-local state and COM references.
	FullNativeRasterDrawState next;
	next.seen = std::move(draws.seen);
	next.seenEpoch = draws.seenEpoch + 1u;
	if (!next.seenEpoch) {
		std::ranges::fill(next.seen, 0u);
		next.seenEpoch = 1u;
	}
	next.casterMatches = std::move(draws.casterMatches);
	next.geometryOrdinals = std::move(draws.geometryOrdinals);
	next.geometryBindings = std::move(draws.geometryBindings);
	next.materialOrdinals = std::move(draws.materialOrdinals);
	next.drawRecords = std::move(draws.drawRecords);
	next.drawSourceViews = std::move(draws.drawSourceViews);
	next.materialSources = std::move(draws.materialSources);
	next.projection = std::move(draws.projection);
	next.projectionTextures = std::move(draws.projectionTextures);
	next.rasterProjectionTextures = std::move(draws.rasterProjectionTextures);
	next.geometryOrdinals.clear();
	next.geometryBindings.clear();
	next.materialOrdinals.clear();
	next.drawRecords.clear();
	next.drawSourceViews.clear();
	next.materialSources.clear();
	next.projection.clear();
	next.projectionTextures.clear();
	next.rasterProjectionTextures.clear();
	next.grassConstants.clear();
	next.grassConstantSnapshots=0;
	draws = std::move(next);
	const auto frame = globals::game::graphicsState->GetFrameCount();
	const auto scene = acceleration.GetScene();
	const auto grid = globals::features::dx12Resources.GetGrid();
	draws.stamp.frame = frame;
	draws.active = true;
	draws.diagnosticGates = DX12Native::DiagnosticGates::FrameMask(frame, globals::state && globals::state->IsDeveloperMode());
	draws.diagnosticSample = frame % 120u == 0u || (draws.diagnosticGates & DX12Native::DiagnosticGates::TraceMask);
	draws.diagnosticRT0Bypass = DX12Native::DiagnosticGates::Enabled(draws.diagnosticGates, DX12Native::DiagnosticGates::RT0Mask);
	// Primary raster scope is the actual attached engine location, not the
	// asynchronous streaming grid. A missing or old grid cannot establish
	// secondary correspondence, but must not suppress original raster inputs.
	draws.stamp.scope = CurrentAttachedScope();
	if (terrainSnapshotScope!=draws.stamp.scope) {
		acceleration.ReleaseGeometryMaterials();
		proceduralPlacementWitnesses.clear();
		acquisition->Reset(draws.stamp.scope);
		terrainSnapshotScope=draws.stamp.scope;
		terrainSnapshotStart=0;
	}
	if (draws.stamp.scope && grid && !grid->requested.empty() &&
		grid->requested.front().scope == draws.stamp.scope)
		draws.stamp.geometryRevision = grid->geometryRevision;
	if (scene && scene->inputs && draws.stamp.scope && draws.stamp.geometryRevision &&
		scene->scope == draws.stamp.scope && scene->geometryRevision == draws.stamp.geometryRevision) {
		draws.scene = scene;
		draws.seen.resize(scene->inputs->geometry.size());
		draws.stamp.materialRevision = scene->materialEvaluation ? scene->materialEvaluation->revision : 0;
		if (oldInputs != scene->inputs || draws.casterMatches.empty()) {
			draws.casterMatches.clear();
			draws.casterMatches.resize(FullNativeRasterDrawState::kCasterMatchSlots);
		}
	} else {
		draws.casterMatches.clear();
	}
	// One snapshot at the opaque boundary; subsequent state changes are observed
	// by binding detours. No per-draw OM/PS/IA queries.
	if (auto* ctx = globals::d3d::context) {
		std::array<ID3D11RenderTargetView*, 8> views{};
		winrt::com_ptr<ID3D11DepthStencilView> dsv;
		winrt::com_ptr<ID3D11PixelShader> ps;
		winrt::com_ptr<ID3D11BlendState> blend;
		winrt::com_ptr<ID3D11DepthStencilState> depth;
		winrt::com_ptr<ID3D11Buffer> index;
		DXGI_FORMAT format{};
		UINT mask = 0, stencil = 0;
		float factors[4]{};
		ctx->OMGetRenderTargets(UINT(views.size()), views.data(), dsv.put());
		ctx->PSGetShader(ps.put(), nullptr, nullptr);
		ctx->OMGetBlendState(blend.put(), factors, &mask);
		ctx->OMGetDepthStencilState(depth.put(), &stencil);
		std::array<ID3D11ShaderResourceView*, NativePBR::RasterSourceViews::kTrackedSlots> sourceViews{};
		ctx->PSGetShaderResources(0, UINT(sourceViews.size()), sourceViews.data());
		ObserveNativeInputSourceViews(0, UINT(sourceViews.size()), sourceViews.data());
		for (auto* view : sourceViews) if (view) view->Release();
		ctx->IAGetPrimitiveTopology(&nativeInputTopology);
		ctx->IAGetIndexBuffer(index.put(), &format, &nativeInputIndexOffset);
		ObserveNativeInputIndexOffset(format, nativeInputIndexOffset);
		ObserveNativeInputTargets(UINT(views.size()), views.data(), dsv.get());
		ObserveNativeInputPS(ps.get());
		ObserveNativeInputBlend(blend.get(), mask);
		ObserveNativeInputDepth(depth.get());
		for (auto* view : views) if (view) view->Release();
	}
}

void DX12NativeScene::ObserveNativeInputTargets(UINT count, ID3D11RenderTargetView* const* views, ID3D11DepthStencilView* depth)
{
	auto& draws = fullNativeRasterDraws;
	if (!draws.active || draws.finalized || count == D3D11_KEEP_RENDER_TARGETS_AND_DEPTH_STENCIL) return;
	draws.targetsBound = draws.identityTargetsBound = false;
	draws.touchesVisibility = true;
	if (!globals::game::renderer) return;
	auto& targets = globals::game::renderer->GetRuntimeData().renderTargets;
	winrt::com_ptr<ID3D11Resource> boundDepth;
	if (depth) depth->GetResource(boundDepth.put());
	const auto mainDepth = globals::game::renderer->GetDepthStencilData().depthStencils[RE::RENDER_TARGETS_DEPTHSTENCIL::kMAIN].texture;
	draws.touchesVisibility = boundDepth && boundDepth.get() == Util::AsReal(mainDepth);
	if (views) for (UINT i=0;i<count;++i)
		for (auto target : { RE::RENDER_TARGET::kMAIN, ALBEDO, SPECULAR, REFLECTANCE, MASKS, MASKS2 })
			draws.touchesVisibility |= views[i] && views[i] == Util::AsReal(targets[target].RTV);
	if (!views || count != 8) return;
	const RE::RENDER_TARGET expected[]{ RE::RENDER_TARGET::kMAIN, RE::RENDER_TARGET::kMOTION_VECTOR,
		NORMALROUGHNESS, ALBEDO, SPECULAR, REFLECTANCE, MASKS, MASKS2 };
	draws.identityTargetsBound=true;
	for (UINT i=3;i<8;++i)
		draws.identityTargetsBound &= views[i] && views[i]==Util::AsReal(targets[expected[i]].RTV);
	for (UINT i = 0; i < 8; ++i)
		if (!views[i] || views[i] != Util::AsReal(targets[expected[i]].RTV)) return;
	if (boundDepth.get() != Util::AsReal(mainDepth)) return;
	draws.targetsBound = true;
}

void DX12NativeScene::ObserveNativeInputBlend(ID3D11BlendState* state, UINT sampleMask)
{
	auto& draws = fullNativeRasterDraws;
	if (!draws.active || draws.finalized) return;
	draws.replacement = draws.opaqueReplacement = (sampleMask & 1u) != 0;
	draws.rt0Blend = draws.rt0AlphaToCoverage = false;
	draws.rt0WriteMask = D3D11_COLOR_WRITE_ENABLE_ALL;
	if (!state) return;
	D3D11_BLEND_DESC desc{};
	state->GetDesc(&desc);
	draws.replacement &= !desc.AlphaToCoverageEnable;
	const auto& color = desc.RenderTarget[0];
	draws.rt0Blend = color.BlendEnable != FALSE;
	draws.rt0AlphaToCoverage = desc.AlphaToCoverageEnable != FALSE;
	draws.rt0WriteMask = color.RenderTargetWriteMask;
	draws.opaqueReplacement = draws.replacement && !desc.AlphaToCoverageEnable && !color.BlendEnable && color.RenderTargetWriteMask == D3D11_COLOR_WRITE_ENABLE_ALL;
	for (UINT i = 3; i < 8; ++i) {
		const auto& rt = desc.RenderTarget[desc.IndependentBlendEnable ? i : 0];
		draws.replacement &= !rt.BlendEnable && rt.RenderTargetWriteMask == D3D11_COLOR_WRITE_ENABLE_ALL;
	}
}

void DX12NativeScene::ObserveNativeInputDepth(ID3D11DepthStencilState* state)
{
	auto& draws = fullNativeRasterDraws;
	if (!draws.active || draws.finalized) return;
	D3D11_DEPTH_STENCIL_DESC desc{};
	if (state) state->GetDesc(&desc);
	draws.depthTest = !state || desc.DepthEnable;
}

void DX12NativeScene::ObserveNativeInputSourceViews(UINT start, UINT count, ID3D11ShaderResourceView* const* views)
{
	if (!fullNativeRasterDraws.active || fullNativeRasterDraws.finalized || start >= nativeSourceViews.size()) return;
	const UINT limit = std::min(count, UINT(nativeSourceViews.size())-start);
	for (UINT i=0;i<limit;++i) {
		const UINT slot=start+i;
		// Material slots, terrain displacement and seam slots. Exclude frame-global
		// depth/shadow/lighting SRVs, which must not become material inputs.
		if (slot >= 16 && !(slot >= 80 && slot <= 97) && !(slot >= 107 && slot <= 112) && slot!=124u) continue;
		auto* view=views ? views[i] : nullptr;
		if (nativeSourceViews[slot].get()!=view) {
			if (view) nativeSourceViews[slot].copy_from(view);
			else nativeSourceViews[slot]=nullptr;
			nativeSourceViewsDirty=true;
		}
	}
}

void DX12NativeScene::ResetNativeInputBindingState()
{
	if (fullNativeRasterDraws.active && !fullNativeRasterDraws.finalized && fullNativeRasterDraws.diagnosticSample) ++fullNativeRasterDraws.unknownResets;
	InvalidateNativeInputVisibility();
	nativeSourceSnapshot.reset();
	nativeSourceViews={};
	nativeSourceViewsDirty=true;
	nativeInputPS=nullptr;
	nativeInputTopology=D3D11_PRIMITIVE_TOPOLOGY_UNDEFINED;
	nativeInputIndexOffset=UINT_MAX;
	nativeInputIndexElementBytes=0;
	auto& draws=fullNativeRasterDraws;
	draws.targetsBound=draws.identityTargetsBound=false;
	draws.touchesVisibility=true;
	draws.replacement=draws.opaqueReplacement=draws.depthTest=false;
}

void DX12NativeScene::ObserveNativeInputClear(ID3D11View* view)
{
	if (!view || !fullNativeRasterDraws.active || !fullNativeRasterDraws.knownWriters || !globals::game::renderer) return;
	winrt::com_ptr<ID3D11Resource> resource;
	view->GetResource(resource.put());
	auto& targets=globals::game::renderer->GetRuntimeData().renderTargets;
	for (auto target : { ALBEDO, SPECULAR, REFLECTANCE, MASKS, MASKS2 })
		if (resource.get()==Util::AsReal(targets[target].texture)) { if (fullNativeRasterDraws.diagnosticSample) ++fullNativeRasterDraws.unknownClears; InvalidateNativeInputVisibility(); return; }
	const auto mainDepth=globals::game::renderer->GetDepthStencilData().depthStencils[RE::RENDER_TARGETS_DEPTHSTENCIL::kMAIN].texture;
	if (resource.get()==Util::AsReal(mainDepth)) { if (fullNativeRasterDraws.diagnosticSample) ++fullNativeRasterDraws.unknownClears; InvalidateNativeInputVisibility(); }
}

void DX12NativeScene::InvalidateNativeInputVisibility()
{
	auto& draws = fullNativeRasterDraws;
	if (draws.active && !draws.finalized) {
		draws.allWritersKnown = false;
		++draws.unknownWriters;
	}
}

const RE::TESObjectREFR* DX12NativeScene::ObserveDrawOwner(RE::BSGeometry& geometry, DrawOwnerObservation& observation)
{
	if (!observation.queried) {
		CS_DRAW_ZONE("DX12::Acquisition::DrawOwner");
		observation.owner = Util::FindSceneOwner(&geometry, false, &observation.read);
		observation.queried = true;
		++fullNativeRasterDraws.ownerQueries;
	} else ++fullNativeRasterDraws.ownerReuses;
	return observation.owner;
}

std::shared_ptr<const DX12::PreparedMaterialSource> DX12NativeScene::TryReuseOrdinaryRasterMaterial(RE::BSGeometry& geometry,
	DrawOwnerObservation& ownerObservation, bool staticOwnerCovered, OrdinaryDrawWitness& witness)
{
	CS_DRAW_ZONE("DX12::Acquisition::OrdinaryCandidate");
	// The material cache and live value checks are independent of ray
	// correspondence. Existing static caster evidence can only avoid an
	// owner lookup; it is not a material revision or prerequisite.
	auto& draws = fullNativeRasterDraws;
	++draws.ordinaryCacheCandidates;
	if ((collectMaterialDiscovery.load(std::memory_order_relaxed) && globals::state && globals::state->IsDeveloperMode()))
		return {};
	const auto& runtime = geometry.GetGeometryRuntimeData();
	const auto* base = runtime.shaderProperty.get();
	if (!base || runtime.alphaProperty || runtime.skinInstance || !geometry.AsTriShape() || geometry.AsDynamicTriShape())
		return {};
	const auto identity = reinterpret_cast<uintptr_t>(base);
	const auto* binding = acceleration.FindGeometryMaterial(geometry);
	if (!binding) return {};
	const auto& entry = *binding;
	// The geometry is lifetime-owned by acceleration. Mutable material
	// values still require the complete live source witness.
	if (!entry.snapshot || !entry.ordinaryEligible || entry.property != identity ||
		base->GetRTTI() != globals::rtti::BSLightingShaderPropertyRTTI.get() ||
		!base->material || entry.material != reinterpret_cast<uintptr_t>(base->material) ||
		base->material->GetType() != RE::BSShaderMaterial::Type::kLighting ||
		base->material->GetFeature() != RE::BSShaderMaterial::Feature::kDefault ||
		NativePBR::HasGrassMaterialSource(*base))
		return {};
	const auto* property = static_cast<const RE::BSLightingShaderProperty*>(base);
	const auto* material = static_cast<const RE::BSLightingShaderMaterialBase*>(property->material);
	const auto flags = static_cast<uint64_t>(property->flags.underlying());
	using Flag = RE::BSShaderProperty::EShaderPropertyFlag;
	if ((flags & static_cast<uint64_t>(Flag::kProjectedUV)) || flags != entry.scalars.observedShaderFlags ||
		material->materialAlpha != 1.0f) return {};
	auto* set = material->textureSet.get();
	const auto* expected = REL::Relocation<const RE::NiRTTI*>{ RE::BSTextureSet::Ni_RTTI }.get();
	if (!set || !expected || !set->GetRTTI() || !set->GetRTTI()->IsKindOf(expected)) return {};
	if (!staticOwnerCovered) {
		// Keep the transitional route restricted to static placements, even
		// before acceleration or character-caster preparation is available.
		const auto* owner = ObserveDrawOwner(geometry, ownerObservation);
		const auto* object = owner && ownerObservation.read ? owner->data.objectReference : nullptr;
		if (!object || object->formType != RE::FormType::Static || owner->IsDynamicForm() || owner->IsActor() || geometry.GetControllers()) return {};
	}

	CS_DRAW_ZONE("DX12::Acquisition::OrdinaryLiveWitness");
	++draws.ordinaryLiveWitnesses;
	++draws.textureSnapshotReads;
	witness.textures = NativePBR::CaptureTextureSetSnapshot(set);
	auto& live = witness.material.emplace();
	live.observedShaderFlags = flags;
	++draws.authoredFlagReads;
	live.authoredShaderFlags = NativePBR::ReadAuthoredFlags(*property);
	++draws.nifParameterReads;
	NativePBR::ReadNifParameters(*property, live.nifThinSurface, live.nifFuzz);
	live.legacy = NativePBR::CaptureLegacyMaterial(*material,live.authoredShaderFlags.value_or(flags));
	live.nativeMeshVariationEligible = globals::features::terrainVariation.IsMeshVariationEligible(geometry);
	live.alpha = material->materialAlpha;
	live.clampMode = material->textureClampMode;
	++draws.materialUvReads;
	live.uvTransform = { material->texCoordOffset[0].x, material->texCoordOffset[0].y,
		material->texCoordScale[0].x, material->texCoordScale[0].y };
	live.colorOffset = runtime.vertexDesc.HasFlag(RE::BSGraphics::Vertex::VF_COLORS) ? 0u : UINT32_MAX;
	const auto& textures = witness.textures;
	const auto catalog = textures && !textures->editorId.empty() ? NativePBR::MaterialCatalog::Shared().GetSnapshot() : nullptr;
	if (!textures || textures->oversized || !DX12Native::Acquisition::CanReuseOrdinaryMaterial(entry.scalars, live,
		entry.textures, textures, entry.ordinaryCatalog, catalog)) {
		++draws.ordinaryRejectedWitnesses;
		return {};
	}
	++draws.ordinaryCacheHits;
	if (!staticOwnerCovered) ++draws.ordinaryIndependentHits;
	++draws.materialSnapshotHits;
	return entry.snapshot;
}

std::shared_ptr<const DX12::PreparedMaterialSource> DX12NativeScene::ObserveRasterMaterial(RE::BSGeometry& geometry, DrawOwnerObservation& ownerObservation,
	const OrdinaryDrawWitness& witness)
{
	CS_DRAW_ZONE("DX12::RasterInputs::MaterialSnapshot");
	++fullNativeRasterDraws.expensiveMaterialObservations;
	const auto& runtime = geometry.GetGeometryRuntimeData();
	const auto* base = runtime.shaderProperty.get();
	DX12::PreparedMaterialSource scalars;
	uintptr_t materialIdentity = 0;
	std::shared_ptr<const NativePBR::TextureSetSnapshot> textures;
	std::shared_ptr<const NativePBR::MaterialCatalogSnapshot> classificationCatalog;
	bool ordinaryLighting = false;
	const auto getOwner = [&]() { return ObserveDrawOwner(geometry, ownerObservation); };
	if (base && !witness.material && NativePBR::HasGrassMaterialSource(*base)) {
		++fullNativeRasterDraws.grassSourceReads;
		const auto source=NativePBR::ReadGrassMaterialSource(*base);
		if (source && base->material && base->material->GetType()==RE::BSShaderMaterial::Type::kLighting) {
			const auto* material=static_cast<const RE::BSLightingShaderMaterialBase*>(base->material);
			materialIdentity=reinterpret_cast<uintptr_t>(material);
			scalars.rasterPbrGrass=true;
			scalars.authoredShaderFlags=source->flags;
			scalars.observedShaderFlags=static_cast<uint64_t>(base->flags.underlying());
			scalars.nifThinSurface=source->thin; scalars.nifFuzz=source->fuzz;
			scalars.alpha=material->materialAlpha; scalars.clampMode=material->textureClampMode;
			++fullNativeRasterDraws.materialUvReads;
			scalars.uvTransform={material->texCoordOffset[0].x,material->texCoordOffset[0].y,material->texCoordScale[0].x,material->texCoordScale[0].y};
			scalars.textureSetEditorId=source->textures.editorId;
			scalars.texturePaths=source->textures.paths;
			if (const auto path=NativePBR::OriginalMaterialTexturePath(*material,material->diffuseTexture,0); !path.empty() && path.size()<=260u)
				scalars.texturePaths[0]=path;
		}
	} else if (base && base->GetRTTI() == globals::rtti::BSLightingShaderPropertyRTTI.get()) {
		const auto* property = static_cast<const RE::BSLightingShaderProperty*>(base);
		if (witness.material) {
			// Same original draw, no intervening engine invocation. The
			// rejected candidate already acquired all these owned values.
			++fullNativeRasterDraws.ordinaryWitnessReuses;
			DX12Native::Acquisition::ApplyOrdinaryMaterialWitness(scalars, *witness.material);
			textures = witness.textures;
		} else {
			++fullNativeRasterDraws.authoredFlagReads;
			scalars.authoredShaderFlags = NativePBR::ReadAuthoredFlags(*property);
			scalars.observedShaderFlags = static_cast<uint64_t>(property->flags.underlying());
			++fullNativeRasterDraws.nifParameterReads;
			NativePBR::ReadNifParameters(*property, scalars.nifThinSurface, scalars.nifFuzz);
		}
		using Flag = RE::BSShaderProperty::EShaderPropertyFlag;
		if (property->flags.any(Flag::kProjectedUV) && property->flags.any(Flag::kVertexLighting)) {
			const auto* reference = getOwner();
			if (ownerObservation.read && reference && reference->data.objectReference &&
				reference->data.objectReference->formType==RE::FormType::Static) {
				const auto* stat=static_cast<const RE::TESObjectSTAT*>(reference->data.objectReference);
				const auto* mato=stat->data.materialObj;
				if (mato && mato->directionalData.singlePass) {
					const auto* id=mato->GetFormEditorID();
					if (id && std::string_view(id).size()<=260u) scalars.rasterMaterialObjectEditorId=id;
				}
			}
		}
		if (property->material && property->material->GetType() == RE::BSShaderMaterial::Type::kLighting) {
			const auto* material = static_cast<const RE::BSLightingShaderMaterialBase*>(property->material);
			materialIdentity = reinterpret_cast<uintptr_t>(material);
			if (!witness.material) {
				scalars.legacy = NativePBR::CaptureLegacyMaterial(*material,scalars.authoredShaderFlags.value_or(scalars.observedShaderFlags));
				scalars.nativeMeshVariationEligible = globals::features::terrainVariation.IsMeshVariationEligible(geometry);
				scalars.alpha = material->materialAlpha;
				scalars.clampMode = material->textureClampMode;
			}
			// The original deferred draw still owns depth, coverage and opacity.
			// Restrict retirement to ordinary or legacy multilayer opaque shapes.
			const auto feature = material->GetFeature();
			ordinaryLighting = feature == RE::BSShaderMaterial::Feature::kDefault &&
				!runtime.alphaProperty && !runtime.skinInstance && geometry.AsTriShape() &&
				!geometry.AsDynamicTriShape() && scalars.alpha == 1.0f;
			scalars.rasterOpaqueIceCandidate = !runtime.alphaProperty && !runtime.skinInstance &&
				geometry.AsTriShape() && !geometry.AsDynamicTriShape() &&
				(feature == RE::BSShaderMaterial::Feature::kDefault ||
				 feature == RE::BSShaderMaterial::Feature::kMultilayerParallax);
			if (!witness.material) {
				++fullNativeRasterDraws.materialUvReads;
				scalars.uvTransform = { material->texCoordOffset[0].x, material->texCoordOffset[0].y,
					material->texCoordScale[0].x, material->texCoordScale[0].y };
			}
			// The vanilla landscape material has a base diffuse/normal pair
			// followed by five additional pairs. The per-pixel weights are
			// already published in ABI v6; acquire their real texture names.
			if (material->GetFeature() == RE::BSShaderMaterial::Feature::kMultiTexLandLODBlend) {
				const auto* landscape = static_cast<const RE::BSLightingShaderMaterialLandscape*>(material);
				if (landscape->numLandscapeTextures <= 6u) {
					scalars.rasterLandscapeLayers = 6u;
					scalars.rasterLandscapeDisableVertexColors = globals::features::lodBlending.loaded && globals::features::lodBlending.settings.DisableTerrainVertexColors;
					const auto& variation=globals::features::terrainVariation;
					scalars.rasterLandscapeVariationFlags=variation.loaded ? (1u|(variation.settings.enableLODTerrainTilingFix?2u:0u)) : 0u;
					scalars.rasterLandscapeTerrainHelper=globals::features::terrainHelper.loaded && globals::features::terrainHelper.enabled;
					const auto path=[&](const RE::NiSourceTexturePtr& field,uint32_t slot=NativePBR::DummyTextures::kNoSlot) {
						auto original=NativePBR::OriginalMaterialTexturePath(*material,field,slot);
						return original.size()<=260u?original:std::string{};
					};
					scalars.rasterLandscapeTextures[0] = { path(material->diffuseTexture,0), path(material->normalTexture,1) };
					for (uint32_t layer = 1u; layer < 6u; ++layer)
						scalars.rasterLandscapeTextures[layer] = { path(landscape->landscapeDiffuseTexture[layer-1u]),
							path(landscape->landscapeNormalTexture[layer-1u]) };
					const auto borrowed = LandscapeSeamsFix::GetInstance().BorrowedTexturePaths(&geometry);
					for (uint32_t layer = 0; layer < borrowed.size(); ++layer)
						scalars.rasterLandscapeTextures[6u + layer] = borrowed[layer];
					for (uint32_t layer = 0u; layer < 6u; ++layer) {
						scalars.rasterLandscapeSnow[layer] = landscape->textureIsSnow[layer];
						scalars.rasterLandscapeSpecular[layer] = landscape->textureIsSpecPower[layer];
					}
					const auto sources=LandscapeSeamsFix::GetInstance().NativeLayerSources(&geometry);
					const auto canonical=[](std::string_view path) {
						auto value=Util::ToLowerAscii(std::string(path));
						std::ranges::replace(value,'/','\\');
						if (value.starts_with("data\\textures\\")) value.erase(0,14);
						else if (value.starts_with("textures\\")) value.erase(0,9);
						return value;
					};
					for (uint32_t layer=0;layer<sources.size();++layer) {
						const auto& source=sources[layer];
						if (!source.textures || source.textures->oversized) continue;
						const auto& snapshot=*source.textures;
						const auto& bound=scalars.rasterLandscapeTextures[layer];
						// Never apply a stale seasonal or neighboring TXST to another layer.
						if (bound[0].empty() || bound[1].empty() ||
							canonical(bound[0])!=canonical(snapshot.paths[0]) ||
							canonical(bound[1])!=canonical(snapshot.paths[1])) continue;
						scalars.rasterLandscapeEditorIds[layer]=snapshot.editorId;
						scalars.rasterLandscapePbrPaths[layer]={snapshot.paths[5],snapshot.paths[3]};
						if (layer>=6u) {
							scalars.rasterLandscapeSnow[layer]=source.snow;
							scalars.rasterLandscapeSpecular[layer]=source.specular;
						}
					}
				}
			}
			if (!witness.material) {
				auto* set = material->textureSet.get();
				const auto* expected = REL::Relocation<const RE::NiRTTI*>{ RE::BSTextureSet::Ni_RTTI }.get();
				if (set && expected && set->GetRTTI() && set->GetRTTI()->IsKindOf(expected)) {
					++fullNativeRasterDraws.textureSnapshotReads;
					textures = NativePBR::CaptureTextureSetSnapshot(set);
				}
			}
		}
	} else if (base && base->material && base->material->GetType() == RE::BSShaderMaterial::Type::kEffect) {
		const auto* effect = static_cast<const RE::BSEffectShaderMaterial*>(base->material);
		materialIdentity = reinterpret_cast<uintptr_t>(effect);
		scalars.observedShaderFlags = static_cast<uint64_t>(base->flags.underlying());
		auto& source = scalars.rasterEffect.emplace();
		const auto path = [](const RE::NiSourceTexture* texture, const char* authored) -> std::string {
			const auto* name = texture ? texture->name.c_str() : nullptr;
			if (!name || !*name) name = authored;
			return name && std::string_view(name).size() <= 260u ? std::string(name) : std::string{};
		};
		source.texturePaths = { path(effect->sourceTexture.get(), effect->sourceTexturePath.c_str()),
			path(effect->greyscaleTexture.get(), effect->greyscaleTexturePath.c_str()) };
		source.baseColor = { effect->baseColor.red, effect->baseColor.green, effect->baseColor.blue, effect->baseColor.alpha };
		++fullNativeRasterDraws.materialUvReads;
		source.uvTransform = { effect->texCoordOffset[0].x, effect->texCoordOffset[0].y,
			effect->texCoordScale[0].x, effect->texCoordScale[0].y };
		source.falloff = { effect->falloffStartAngle, effect->falloffStopAngle,
			effect->falloffStartOpacity, effect->falloffStopOpacity };
		source.baseColorScale = effect->baseColorScale;
		source.softFalloffDepth = effect->softFalloffDepth;
		source.clampMode = static_cast<int32_t>(effect->effectClampMode.get());
	}
	if (!witness.material)
		scalars.colorOffset = runtime.vertexDesc.HasFlag(RE::BSGraphics::Vertex::VF_COLORS) ? 0u : UINT32_MAX;
	const bool discovery = collectMaterialDiscovery.load(std::memory_order_relaxed) &&
		globals::state && globals::state->IsDeveloperMode();
	const bool intrinsicOpaque=scalars.rasterOpaqueIceCandidate;
	const auto& iceId=textures?textures->editorId:scalars.textureSetEditorId;
	bool classifiedIce=false;
	if(!iceId.empty() && !scalars.rasterPbrGrass) {
		classificationCatalog = NativePBR::MaterialCatalog::Shared().GetSnapshot();
		bool hit = false;
		const auto classification = iceClassification.Get(classificationCatalog, iceId,
			[](const NativePBR::MaterialCatalogSnapshot* source, const std::string& id) -> uint8_t {
				CS_DRAW_ZONE("DX12::Acquisition::IceClassification");
				if (!source || source->FindIceProfile(id) < 2u) return 0u;
				return source->RetiresOpaqueIceAppearance(id) ? 3u : 1u;
			}, hit);
		if (hit) ++fullNativeRasterDraws.iceClassificationHits;
		else ++fullNativeRasterDraws.iceClassificationMisses;
		classifiedIce = (classification & 1u) != 0u;
		scalars.rasterOpaqueIceCandidate = intrinsicOpaque && (classification & 2u) != 0u;
	} else scalars.rasterOpaqueIceCandidate=false;
	// Explicitly part of snapshot equality, even when all acquired metadata
	// is empty, so toggling discovery reacquires already observed materials.
	scalars.discoveryCollected=discovery;
	scalars.discoveryIntrinsicOpaqueGeometry=discovery && intrinsicOpaque;
	const bool projected=(scalars.observedShaderFlags & static_cast<uint64_t>(RE::BSShaderProperty::EShaderPropertyFlag::kProjectedUV))!=0u;
	if (classifiedIce || projected || discovery) {
		const auto* owner = getOwner();
		const auto* ownerBase = owner && ownerObservation.read ? owner->data.objectReference : nullptr;
		// Static base placement, not membership in a TLAS, establishes the
		// stationary coordinate route. Controlled/dynamic/posed shapes are
		// deliberately reduced-detail until local/rest coordinates exist.
		bool uncontrolled=true;
		RE::NiAVObject* node=&geometry;
		for (uint32_t depth=0;node && depth<32u;++depth,node=node->parent)
			if (node->GetControllers()!=nullptr) { uncontrolled=false; break; }
		uncontrolled=uncontrolled && node==nullptr;
		const bool stationaryPlacement = uncontrolled && ownerBase && ownerBase->formType == RE::FormType::Static &&
			!owner->IsDynamicForm() && !owner->IsActor() && !runtime.skinInstance &&
			!geometry.AsDynamicTriShape() && geometry.GetControllers() == nullptr;
		bool stationary=stationaryPlacement;
		if (stationary && (classifiedIce || projected)) {
			std::array<float,12> transform{};
			for (uint32_t row=0;row<3u;++row)
				for (uint32_t col=0;col<3u;++col) transform[row*4u+col]=geometry.world.rotate.entry[row][col]*geometry.world.scale;
			transform[3]=geometry.world.translate.x; transform[7]=geometry.world.translate.y; transform[11]=geometry.world.translate.z;
			const auto key=reinterpret_cast<uintptr_t>(&geometry);
			auto found=proceduralPlacementWitnesses.find(key);
			if(found==proceduralPlacementWitnesses.end())
				found=proceduralPlacementWitnesses.try_emplace(key,ProceduralPlacementWitness{owner->GetFormID(),materialIdentity,transform,false}).first;
			if(found==proceduralPlacementWitnesses.end()) stationary=false;
			else {
				auto& placementWitness=found->second;
				if(placementWitness.reference!=owner->GetFormID() || placementWitness.material!=materialIdentity)
					placementWitness={owner->GetFormID(),materialIdentity,transform,false};
				for(uint32_t i=0;i<12u;++i) {
					const float tolerance=(i%4u)==3u?0.01f:1e-5f;
					if(!std::isfinite(transform[i]) || !std::isfinite(placementWitness.transform[i]) ||
						std::abs(transform[i]-placementWitness.transform[i])>tolerance) placementWitness.moved=true;
				}
				stationary=!placementWitness.moved;
			}
		}
		scalars.stationaryIceCoordinates = classifiedIce && stationary;
		scalars.stationarySnowCoordinates = projected && stationary;
		if (discovery) {
			scalars.discoveryStationaryPlacement=stationary;
			scalars.discoveryGeometryClass = runtime.skinInstance ? 3u : stationary ? 1u :
				(owner && ownerObservation.read ? 2u : 0u);
			scalars.discoveryAlphaProperty = bool(runtime.alphaProperty);
			if (textures) {
				scalars.discoveryTxstFormID = textures->formID;
				scalars.discoveryTxstLocalFormID = textures->localFormID;
				scalars.discoveryTxstPlugin = textures->plugin;
				scalars.discoveryMetadataRevision = textures->metadataRevision;
			}
			if (ownerBase) {
				scalars.discoveryBaseFormID = ownerBase->GetFormID();
				if (const auto* model = ownerBase->As<RE::TESModel>())
					if (const auto* path = model->GetModel(); path && std::string_view(path).size() <= 260u)
						scalars.discoveryMeshPath = path;
			}
			if (const auto* name = geometry.name.c_str(); name && std::string_view(name).size() <= 260u)
				scalars.discoveryShapeName = name;
		}
	}
	const bool ordinaryEligible = ordinaryLighting && !projected && !classifiedIce && !discovery &&
		textures && !textures->oversized && !scalars.rasterPbrGrass;
	const auto identity = reinterpret_cast<uintptr_t>(base);
	auto* entry = acceleration.AcquireGeometryMaterial(geometry);
	if (entry && entry->snapshot && entry->property == identity && entry->material == materialIdentity &&
		entry->textures == textures && entry->scalars == scalars) {
		entry->ordinaryEligible = ordinaryEligible;
		entry->ordinaryCatalog = ordinaryEligible ? classificationCatalog : nullptr;
		++fullNativeRasterDraws.materialSnapshotHits;
		return entry->snapshot;
	}
	++fullNativeRasterDraws.materialSnapshotMisses;
	auto result = std::make_shared<DX12::PreparedMaterialSource>(scalars);
	if (textures) {
		result->textureSetEditorId = textures->editorId;
		result->texturePaths = textures->paths;
		result->textureSourceIdentity = textures->provenanceIdentity;
		result->textureSourceRevision = textures->provenanceRevision;
		result->textureMetadataRevision = textures->metadataRevision;
	}
	// A failed TXST observation is not a source revision. Preserve the
	// last immutable binding of the same material instead of publishing
	// an empty texture namespace to the primary native evaluator.
	if (entry && entry->snapshot && entry->property == identity && entry->material == materialIdentity &&
		entry->textures && (!textures || textures->oversized)) {
		++fullNativeRasterDraws.materialSnapshotHits;
		return entry->snapshot;
	}
	if (entry && !(textures && textures->oversized)) {
		// The texture observation cache can evict and recreate an exact
		// immutable value. Pointer churn alone is not a material revision.
		const bool unchanged=entry->snapshot && entry->property==identity &&
			entry->material==materialIdentity && *entry->snapshot==*result;
		entry->property = identity;
		entry->material = materialIdentity;
		entry->scalars = std::move(scalars);
		entry->textures = std::move(textures);
		if (!unchanged) entry->snapshot = result;
		entry->ordinaryCatalog = ordinaryEligible ? classificationCatalog : nullptr;
		entry->ordinaryEligible = ordinaryEligible;
		return entry->snapshot;
	}
	return result;
}

void DX12NativeScene::ObserveFullNativeRasterDraw(RE::BSGeometry& geometry)
{
	using namespace DX12Native::MaterialFrameContract;
	if (fullNativeRasterDraws.active && !fullNativeRasterDraws.finalized && fullNativeRasterDraws.diagnosticSample) ++fullNativeRasterDraws.geometryObservations;
	if (!globals::deferred || !globals::deferred->deferredPass || !globals::game::graphicsState ||
		!globals::state || globals::state->isMapMenuOpen || globals::features::dx12Resources.IsLoading() || globals::state->nativeFirstPersonDepth ||
		(globals::state->permutationData.ExtraShaderDescriptor &
			static_cast<uint32_t>(State::ExtraShaderDescriptors::IsReflections))) {
		if (fullNativeRasterDraws.active && !fullNativeRasterDraws.finalized && fullNativeRasterDraws.diagnosticSample) ++fullNativeRasterDraws.geometryObservationRejected;
		return;
	}
	const auto frame = globals::game::graphicsState->GetFrameCount();
	auto& draws = fullNativeRasterDraws;
	DrawOwnerObservation ownerObservation;
	bool coveredStatic = false;
	// Only known dynamic non-actor owners are admitted here. Actor attachments
	// are already captured by the actor path; static geometry must not be duplicated.
	if (characterCasters && backend) {
		const auto& rt = geometry.GetGeometryRuntimeData();
		// Reject ineligible rigid movers before walking the live ancestry chain.
		if (const auto* tri = geometry.AsTriShape(); tri && !geometry.AsDynamicTriShape() && !rt.skinInstance && !rt.alphaProperty &&
			rt.rendererData && rt.rendererData->rawVertexData && rt.rendererData->rawIndexData) {
			// An exact, already-published prepared static instance does not need
			// duplicate mover admission. Revalidate the live source and transform
			// against the revision-bound cache; misses still query real ancestry.
			if (draws.active && !draws.finalized && draws.stamp.frame == frame && draws.scene &&
				draws.scene->inputs && !draws.casterMatches.empty() && draws.scene == acceleration.GetScene()) {
				const auto counts = tri->GetTrishapeRuntimeData();
				auto vertexDesc = rt.vertexDesc;
				const DX12::CasterSource live{ reinterpret_cast<uintptr_t>(&geometry),
					reinterpret_cast<uintptr_t>(rt.rendererData->rawVertexData), reinterpret_cast<uintptr_t>(rt.rendererData->rawIndexData),
					counts.vertexCount, uint32_t(counts.triangleCount) * 3u, vertexDesc.GetSize(), 0 };
				const auto& cached = draws.casterMatches[(live.geometry >> 4u) % draws.casterMatches.size()];
				if (cached.match.Valid() && cached.match.ordinal < draws.scene->inputs->geometry.size()) {
					const auto& shape = draws.scene->inputs->geometry[cached.match.ordinal];
					if (shape && !shape->runtimeObjectKey && cached.source == live) {
						std::array<float, 12> transform{};
						for (uint32_t row = 0; row < 3; ++row)
							for (uint32_t col = 0; col < 3; ++col)
								transform[4 * row + col] = geometry.world.rotate.entry[row][col] * geometry.world.scale;
						transform[3] = geometry.world.translate.x;
						transform[7] = geometry.world.translate.y;
						transform[11] = geometry.world.translate.z;
						coveredStatic = DX12::SameCasterSource(cached.source, live, cached.transform, transform);
					}
				}
			}
			if (coveredStatic) ++draws.staticOwnerBypasses;
			else {
			CS_DRAW_ZONE("DX12::RigidMover::OwnerLookup");
			const auto* reference = ObserveDrawOwner(geometry, ownerObservation);
			if (ownerObservation.read && reference && reference->IsDynamicForm() && !reference->IsActor()) {
				const auto moverGrid = globals::features::dx12Resources.GetGrid();
				if (moverGrid && !moverGrid->requested.empty())
					characterCasters->ObserveRigidMover(*backend, geometry, frame, moverGrid->requested.front().scope, moverGrid->geometryRevision);
			}
			}
		}
	}
	if (!draws.active || draws.finalized || draws.stamp.frame != frame) return;
	++draws.draws;
	const auto& runtime = geometry.GetGeometryRuntimeData();
	const auto geometryKey = static_cast<const void*>(&geometry);
	const auto [geometryOrdinal, newGeometry] = draws.geometryOrdinals.try_emplace(geometryKey, uint32_t(draws.geometryOrdinals.size()+1));
	draws.activeGeometry = geometryOrdinal->second;
	if (newGeometry) {
		auto* binding = acceleration.AcquireGeometryMaterial(geometry);
		draws.geometryBindings.push_back(binding);
		DX12::CasterSource topology{};
		if (const auto* tri = geometry.AsTriShape(); tri && !geometry.AsDynamicTriShape() &&
			!runtime.skinInstance && runtime.rendererData) {
			const auto counts = tri->GetTrishapeRuntimeData();
			auto desc = runtime.vertexDesc;
			topology = { reinterpret_cast<uintptr_t>(&geometry),
				reinterpret_cast<uintptr_t>(runtime.rendererData->rawVertexData),
				reinterpret_cast<uintptr_t>(runtime.rendererData->rawIndexData),
				counts.vertexCount, uint32_t(counts.triangleCount)*3u, desc.GetSize(), 0 };
		}
		acceleration.ObserveProceduralTopology(*binding,topology);
	}
	draws.activeMaterial = 0;
	if (runtime.shaderProperty) {
		// A shared property pointer does not prove identical material inputs:
		// vertex color participation, placement overrides and live material
		// revisions can differ. Intern the immutable observed source instead.
		OrdinaryDrawWitness witness;
		auto source = TryReuseOrdinaryRasterMaterial(geometry, ownerObservation, coveredStatic, witness);
		if (!source) {
			++draws.ordinaryCacheMisses;
			CS_DRAW_ZONE("DX12::Acquisition::OrdinaryCandidateMiss");
			source = ObserveRasterMaterial(geometry, ownerObservation, witness);
		}
		if (source) {
			const auto [entry, inserted] = draws.materialOrdinals.try_emplace(source.get(), uint32_t(draws.materialSources.size()+1));
			draws.activeMaterial = entry->second;
			if (inserted)
				draws.materialSources.push_back(source);
		}
	}
	// A raster-only draw identity is assigned even without a scene/material generation.
	const auto scene = draws.scene;
	if (!scene || !scene->inputs || scene != acceleration.GetScene()) return;
	const auto* tri = geometry.AsTriShape();
	const auto& rt = geometry.GetGeometryRuntimeData();
	if (!tri || !rt.rendererData || rt.skinInstance || geometry.AsDynamicTriShape() ||
		!rt.shaderProperty || rt.shaderProperty->GetRTTI() != globals::rtti::BSLightingShaderPropertyRTTI.get()) {
		++draws.rejected;
		return;
	}
	const auto* property = static_cast<const RE::BSLightingShaderProperty*>(rt.shaderProperty.get());
	using PropertyFlag = RE::BSShaderProperty::EShaderPropertyFlag;
	const bool projected = property->flags.any(PropertyFlag::kProjectedUV);
	if (projected) ++draws.projectedDraws;
	const auto counts = tri->GetTrishapeRuntimeData();
	auto desc = rt.vertexDesc;
	const DX12::CasterSource live{ reinterpret_cast<uintptr_t>(&geometry),
		reinterpret_cast<uintptr_t>(rt.rendererData->rawVertexData), reinterpret_cast<uintptr_t>(rt.rendererData->rawIndexData),
		counts.vertexCount, uint32_t(counts.triangleCount) * 3u, desc.GetSize(), 0 };
	std::array<float, 12> transform{};
	for (uint32_t row = 0; row < 3; ++row)
		for (uint32_t col = 0; col < 3; ++col)
			transform[4 * row + col] = geometry.world.rotate.entry[row][col] * geometry.world.scale;
	transform[3] = geometry.world.translate.x;
	transform[7] = geometry.world.translate.y;
	transform[11] = geometry.world.translate.z;
	UniqueRasterCandidate match;
	{
		CS_DRAW_ZONE("DX12::RasterInputs::CasterLookup");
		// Preserve exact source/transform checks and ambiguous-match rejection.
		// A hash collision only causes a miss; no engine pointer is dereferenced.
		auto* entry = draws.casterMatches.empty() ? nullptr :
			&draws.casterMatches[(live.geometry >> 4u) % draws.casterMatches.size()];
		if (entry && DX12::SameCasterSource(entry->source, live, entry->transform, transform)) {
			match = entry->match;
			++draws.matchHits;
		} else {
			++draws.matchMisses;
			const auto [first, rangeEnd] = scene->inputs->casterSources.equal_range(live.geometry);
			for (auto it = first; it != rangeEnd; ++it) {
				const auto ordinal = it->second;
				if (ordinal >= scene->inputs->geometry.size() || ordinal >= UINT32_MAX)
					continue;
				const auto& shape = scene->inputs->geometry[ordinal];
				if (shape && DX12::SameCasterSource(shape->casterSource, live, shape->transform, transform))
					match.Observe(uint32_t(ordinal));
			}
			if (entry) *entry = { live, transform, match };
		}
	}
	// Projection evidence remains independently stamped. A feature-limited
	// material may still publish raw geometry; shading eligibility is separate.
	if (match.Valid()) {
		auto& observation = draws.projection[match.ordinal];
		if (projected) {
			const auto& params = property->projectedUVParams;
			const auto& color = property->projectedUVColor;
			observation.Observe(true, { { params.red, params.green, params.blue, params.alpha },
				{ color.red, color.green, color.blue, color.alpha } });
			if (observation.ValidProjection())
				draws.activeProjectedInstance = match.ordinal;
		} else observation.Observe(false);
		// Conflicting live projection invalidates this instance's draw identity.
		if (observation.conflicted) {
			++draws.rejected;
			return;
		}
	} else if (projected) ++draws.unmatchedProjectedDraws;
	if (!match.Valid() || match.ordinal >= draws.seen.size()) {
		if (match.ambiguous)
			++draws.ambiguous;
		else
			++draws.rejected;
		return;
	}
	++draws.candidates;
	// The scene publication, rather than the original draw, identifies
	// missing metadata/texture roles. Feed only that exact geometry owner.
	if(const auto& eval=scene->materialEvaluation; !eval ||
		match.ordinal>=eval->exactBaseCandidates.size() || !eval->exactBaseCandidates[match.ordinal] ||
		(match.ordinal<eval->bindingNeedsTextureRetry.size() && eval->bindingNeedsTextureRetry[match.ordinal])) {
		if(auto* binding=acceleration.AcquireGeometryMaterial(geometry); binding && scene->inputs->geometry[match.ordinal])
			acceleration.ObserveMissingSceneMaterial(*binding,*scene->inputs->geometry[match.ordinal]);
	}
	if (draws.seen[match.ordinal] != draws.seenEpoch) {
		draws.seen[match.ordinal] = draws.seenEpoch;
		++draws.uniqueInstances;
	}
	const auto primitiveCount = uint32_t(counts.triangleCount);
	if (!NativePBR::InputOnly::ValidIdentity(match.ordinal, primitiveCount) || match.ordinal >= 0x7ffffffeu) return;
	draws.activeSceneInstance = match.ordinal + 1u;
	draws.activePrimitiveCount = primitiveCount;
}

bool DX12NativeScene::CaptureProjectedConstants(ProjectedTextureObservation& observation)
{
	using namespace DX12Native::MaterialFrameContract;
	auto& draws = fullNativeRasterDraws;
	if (!ConstantSnapshotFits(draws.constantSnapshots,draws.grassConstantSnapshots,kOtherSnapshotCapacity) || !globals::d3d::device || !globals::d3d::context)
		return false;
	const auto& state = globals::game::shadowState->GetRuntimeData();
	if (!state.currentVertexShader || !state.currentPixelShader)
		return false;
	constexpr auto group = static_cast<size_t>(RE::BSGraphics::ConstantGroupLevel::PerGeometry);
	const auto& vs = *state.currentVertexShader;
	const auto& ps = *state.currentPixelShader;
	const auto& constants = ShaderConstants::LightingPS::Get();
	const bool rasterDirectionOnly = (observation.descriptor & uint32_t(SIE::ShaderCache::LightingShaderFlags::Skinned)) != 0;
	const std::array<uint32_t, 4> offsets{
		rasterDirectionOnly ? UINT32_MAX : uint32_t(vs.constantTable[ShaderConstants::LightingTextureProj]) * uint32_t(sizeof(float)),
		uint32_t(ps.constantTable[constants.ProjectedUVParams]) * uint32_t(sizeof(float)),
		uint32_t(ps.constantTable[constants.ProjectedUVParams2]) * uint32_t(sizeof(float)),
		uint32_t(ps.constantTable[constants.ProjectedUVParams3]) * uint32_t(sizeof(float))
	};
	// TextureProj is a row-major float3x4; the PS fields are float4.
	// Zero offsets cannot identify these non-leading fields.
	if (std::ranges::any_of(offsets, [](uint32_t offset) { return offset == 0; }) ||
		offsets[1] == offsets[2] || offsets[1] == offsets[3] || offsets[2] == offsets[3])
		return false;
	std::array<ID3D11Buffer*, 2> sources{ Util::AsReal(vs.constantBuffers[group].buffer),
		Util::AsReal(ps.constantBuffers[group].buffer) };
	// Confirm the actual bound buffers agree with the engine shader groups.
	// Reject a stale group rather than copying an unrelated constant buffer.
	winrt::com_ptr<ID3D11Buffer> boundVS, boundPS;
	globals::d3d::context->VSGetConstantBuffers(uint32_t(group), 1, boundVS.put());
	globals::d3d::context->PSGetConstantBuffers(uint32_t(group), 1, boundPS.put());
	if ((!rasterDirectionOnly && boundVS.get() != sources[0]) || boundPS.get() != sources[1])
		return false;
	std::array<D3D11_BUFFER_DESC, 2> descriptions{};
	for (size_t i = rasterDirectionOnly ? 1u : 0u; i < sources.size(); ++i) {
		if (!sources[i]) return false;
		sources[i]->GetDesc(&descriptions[i]);
		if (!(descriptions[i].BindFlags & D3D11_BIND_CONSTANT_BUFFER) ||
			descriptions[i].ByteWidth > D3D11_REQ_CONSTANT_BUFFER_ELEMENT_COUNT * 16u)
			return false;
	}
	for (size_t i = rasterDirectionOnly ? 1u : 0u; i < offsets.size(); ++i)
		if (!ValidProjectionConstantExtent(offsets[i], i == 0 ? 48u : 16u, descriptions[i == 0 ? 0 : 1].ByteWidth))
			return false;
	if (projectedConstantDevice.get() != globals::d3d::device) {
		projectedConstantPool = {};
		projectedConstantDevice.copy_from(globals::d3d::device);
	}
	auto& slot = projectedConstantPool[draws.constantSnapshots];
	for (size_t i = rasterDirectionOnly ? 1u : 0u; i < sources.size(); ++i) {
		if (!slot.buffers[i] || !slot.views[i] || slot.byteWidths[i] != descriptions[i].ByteWidth) {
			D3D11_BUFFER_DESC desc{};
			desc.ByteWidth = descriptions[i].ByteWidth;
			desc.Usage = D3D11_USAGE_DEFAULT;
			desc.BindFlags = D3D11_BIND_SHADER_RESOURCE;
			desc.MiscFlags = D3D11_RESOURCE_MISC_BUFFER_ALLOW_RAW_VIEWS;
			winrt::com_ptr<ID3D11Buffer> replacement;
			if (FAILED(globals::d3d::device->CreateBuffer(&desc, nullptr, replacement.put())))
				return false;
			D3D11_SHADER_RESOURCE_VIEW_DESC viewDesc{};
			viewDesc.Format = DXGI_FORMAT_R32_TYPELESS;
			viewDesc.ViewDimension = D3D11_SRV_DIMENSION_BUFFEREX;
			viewDesc.BufferEx.NumElements = desc.ByteWidth / sizeof(uint32_t);
			viewDesc.BufferEx.Flags = D3D11_BUFFEREX_SRV_FLAG_RAW;
			winrt::com_ptr<ID3D11ShaderResourceView> replacementView;
			if (FAILED(globals::d3d::device->CreateShaderResourceView(replacement.get(), &viewDesc, replacementView.put())))
				return false;
			slot.buffers[i] = std::move(replacement);
			slot.views[i] = std::move(replacementView);
			slot.byteWidths[i] = desc.ByteWidth;
		}
	}
	// CopyResource preserves the submitted GPU buffer version and does not
	// access the engine's invalidated mapped pointer. Both copies are queued
	// before the next draw can replace the engine geometry constants.
	for (size_t i = rasterDirectionOnly ? 1u : 0u; i < sources.size(); ++i)
		globals::d3d::context->CopyResource(slot.buffers[i].get(), sources[i]);
	observation.constantSlot = draws.constantSnapshots++;
	observation.constantOffsets = offsets;
	return true;
}

void DX12NativeScene::CaptureRasterPbrGrass(uint32_t rasterDraw)
{
	auto& draws=fullNativeRasterDraws;
	if (!rasterDraw || !DX12Native::MaterialFrameContract::ConstantSnapshotFits(draws.constantSnapshots,draws.grassConstantSnapshots,kOtherSnapshotCapacity) ||
		!globals::d3d::device || !globals::d3d::context) return;
	winrt::com_ptr<ID3D11Buffer> source;
	globals::d3d::context->PSGetConstantBuffers(1,1,source.put());
	if (!source) return;
	D3D11_BUFFER_DESC desc{};
	source->GetDesc(&desc);
	if (!(desc.BindFlags&D3D11_BIND_CONSTANT_BUFFER) || desc.ByteWidth<80u ||
		desc.ByteWidth>D3D11_REQ_CONSTANT_BUFFER_ELEMENT_COUNT*16u) return;
	if (projectedConstantDevice.get()!=globals::d3d::device) {
		projectedConstantPool={};
		projectedConstantDevice.copy_from(globals::d3d::device);
	}
	const uint32_t index=kOtherSnapshotCapacity-1u-draws.grassConstantSnapshots;
	auto& slot=projectedConstantPool[index];
	if (!slot.buffers[1] || !slot.views[1] || slot.byteWidths[1]!=desc.ByteWidth) {
		D3D11_BUFFER_DESC copy{};
		copy.ByteWidth=desc.ByteWidth; copy.Usage=D3D11_USAGE_DEFAULT;
		copy.BindFlags=D3D11_BIND_SHADER_RESOURCE; copy.MiscFlags=D3D11_RESOURCE_MISC_BUFFER_ALLOW_RAW_VIEWS;
		winrt::com_ptr<ID3D11Buffer> buffer;
		if (FAILED(globals::d3d::device->CreateBuffer(&copy,nullptr,buffer.put()))) return;
		D3D11_SHADER_RESOURCE_VIEW_DESC view{};
		view.Format=DXGI_FORMAT_R32_TYPELESS; view.ViewDimension=D3D11_SRV_DIMENSION_BUFFEREX;
		view.BufferEx.NumElements=copy.ByteWidth/4u; view.BufferEx.Flags=D3D11_BUFFEREX_SRV_FLAG_RAW;
		winrt::com_ptr<ID3D11ShaderResourceView> srv;
		if (FAILED(globals::d3d::device->CreateShaderResourceView(buffer.get(),&view,srv.put()))) return;
		slot.buffers[1]=std::move(buffer); slot.views[1]=std::move(srv); slot.byteWidths[1]=copy.ByteWidth;
	}
	globals::d3d::context->CopyResource(slot.buffers[1].get(),source.get());
	draws.grassConstants.emplace_back(rasterDraw,index);
	++draws.grassConstantSnapshots;
}

void DX12NativeScene::CaptureRasterTerrainDraw(uint32_t rasterDraw,uint32_t descriptor)
{
	using namespace DX12Native;
	using namespace DX12Native::MaterialFrameContract;
	using Cache=SIE::ShaderCache;
	auto& draws=fullNativeRasterDraws;
	const auto technique=Cache::GetLightingTechnique(descriptor);
	const bool lod=technique==Cache::LightingShaderTechniques::MTLandLODBlend;
	const bool snow=(descriptor & uint32_t(Cache::LightingShaderFlags::Snow))!=0u;
	const bool variation=globals::features::terrainVariation.loaded;
	if ((!lod && !snow && !variation) || !rasterDraw) return;
	const bool needsPixelConstants=lod||snow;
	const uint32_t candidate=draws.terrainCandidates++;
	if (!SnapshotPageContains(candidate,terrainSnapshotStart,kTerrainSnapshotCapacity) ||
		draws.terrainConstantSnapshots>=kTerrainSnapshotCapacity ||
		!globals::game::shadowState || !globals::d3d::device || !globals::d3d::context) return;
	const auto& state=globals::game::shadowState->GetRuntimeData();
	if (!state.currentVertexShader || !state.currentPixelShader) return;
	const auto& vs=*state.currentVertexShader;
	const auto& ps=*state.currentPixelShader;
	const auto& constants=ShaderConstants::LightingPS::Get();
	ProjectedTextureObservation observation;
	observation.rowKind=kRasterTerrainRow;
	const auto& settings=globals::features::lodBlending.settings;
	observation.descriptor=std::bit_cast<uint32_t>(globals::features::lodBlending.loaded ? settings.LODTerrainGamma : 1.f);
	observation.extraData=std::bit_cast<uint32_t>(globals::features::lodBlending.loaded ? settings.LODTerrainBrightness : 1.f);
	observation.constantOffsets={
		uint32_t(vs.constantTable[0])*4u,uint32_t(vs.constantTable[3])*4u,
		lod ? uint32_t(ps.constantTable[constants.LODTexParams])*4u : UINT32_MAX,
		snow ? uint32_t(ps.constantTable[constants.LandscapeTexture5to6IsSnow])*4u : UINT32_MAX};
	if (!observation.constantOffsets[1] || (snow && !observation.constantOffsets[3])) return;
	constexpr auto geometryGroup=static_cast<size_t>(RE::BSGraphics::ConstantGroupLevel::PerGeometry);
	constexpr size_t materialGroup=1u;
	std::array<ID3D11Buffer*,2> sources{Util::AsReal(vs.constantBuffers[geometryGroup].buffer),Util::AsReal(ps.constantBuffers[materialGroup].buffer)};
	winrt::com_ptr<ID3D11Buffer> boundVS,boundPS;
	globals::d3d::context->VSGetConstantBuffers(uint32_t(geometryGroup),1,boundVS.put());
	globals::d3d::context->PSGetConstantBuffers(uint32_t(materialGroup),1,boundPS.put());
	if (!sources[0] || boundVS.get()!=sources[0] || (needsPixelConstants && (!sources[1] || boundPS.get()!=sources[1]))) return;
	const size_t sourceCount=needsPixelConstants?2u:1u;
	std::array<D3D11_BUFFER_DESC,2> descriptions{};
	for (size_t i=0;i<sourceCount;++i) {
		sources[i]->GetDesc(&descriptions[i]);
		if (!(descriptions[i].BindFlags&D3D11_BIND_CONSTANT_BUFFER) ||
			descriptions[i].ByteWidth>D3D11_REQ_CONSTANT_BUFFER_ELEMENT_COUNT*16u) return;
	}
	for (size_t i=0;i<4;++i)
		if (observation.constantOffsets[i]!=UINT32_MAX &&
			!ValidProjectionConstantExtent(observation.constantOffsets[i],i==0?48u:16u,descriptions[i<2?0:1].ByteWidth)) return;
	if (lod) {
		constexpr std::array<uint32_t,2> slots{13u,15u};
		for (size_t i=0;i<slots.size();++i) {
			const auto mode=uint32_t(state.PSTextureAddressMode[slots[i]].get());
			auto* view=nativeSourceViews[slots[i]].get();
			if (!view || mode>3u) return;
			D3D11_SHADER_RESOURCE_VIEW_DESC desc{};
			view->GetDesc(&desc);
			if (desc.ViewDimension!=D3D11_SRV_DIMENSION_TEXTURE2D || desc.Format==DXGI_FORMAT_UNKNOWN) return;
			observation.views[i].copy_from(view);
			observation.samplerModes|=mode<<(2u*i);
			if (DirectX::IsSRGB(desc.Format)) observation.samplerModes|=1u<<(8u+i);
		}
	}
	if (projectedConstantDevice.get()!=globals::d3d::device) {
		projectedConstantPool={};
		projectedConstantDevice.copy_from(globals::d3d::device);
	}
	const uint32_t index=kOtherSnapshotCapacity+draws.terrainConstantSnapshots;
	auto& slot=projectedConstantPool[index];
	for (size_t i=0;i<sourceCount;++i) {
		if (!slot.buffers[i] || !slot.views[i] || slot.byteWidths[i]!=descriptions[i].ByteWidth) {
			D3D11_BUFFER_DESC desc{};
			desc.ByteWidth=descriptions[i].ByteWidth;
			desc.Usage=D3D11_USAGE_DEFAULT;
			desc.BindFlags=D3D11_BIND_SHADER_RESOURCE;
			desc.MiscFlags=D3D11_RESOURCE_MISC_BUFFER_ALLOW_RAW_VIEWS;
			winrt::com_ptr<ID3D11Buffer> buffer;
			if (FAILED(globals::d3d::device->CreateBuffer(&desc,nullptr,buffer.put()))) return;
			D3D11_SHADER_RESOURCE_VIEW_DESC view{};
			view.Format=DXGI_FORMAT_R32_TYPELESS;
			view.ViewDimension=D3D11_SRV_DIMENSION_BUFFEREX;
			view.BufferEx.NumElements=desc.ByteWidth/4u;
			view.BufferEx.Flags=D3D11_BUFFEREX_SRV_FLAG_RAW;
			winrt::com_ptr<ID3D11ShaderResourceView> srv;
			if (FAILED(globals::d3d::device->CreateShaderResourceView(buffer.get(),&view,srv.put()))) return;
			slot.buffers[i]=std::move(buffer);
			slot.views[i]=std::move(srv);
			slot.byteWidths[i]=desc.ByteWidth;
		}
	}
	for (size_t i=0;i<sourceCount;++i) globals::d3d::context->CopyResource(slot.buffers[i].get(),sources[i]);
	observation.constantSlot=index;
	observation.observed=true;
	++draws.terrainConstantSnapshots;
	draws.rasterProjectionTextures.push_back({rasterDraw,UINT32_MAX,std::move(observation)});
}

void DX12NativeScene::CaptureRasterProjectedDraw(uint32_t rasterDraw, uint32_t sceneInstance)
{
	auto& draws=fullNativeRasterDraws;
	if (!rasterDraw || draws.finalized || !globals::game::shadowState) return;
	const auto& state=globals::game::shadowState->GetRuntimeData();
	if (!state.currentPixelShader) return;
	using Cache=SIE::ShaderCache;
	using Flags=Cache::LightingShaderFlags;
	const auto descriptor=state.currentPixelShader->id;
	const bool ordinary=Cache::GetLightingTechnique(descriptor)==Cache::LightingShaderTechniques::None;
	const bool special=NativePBR::IsSpecialSnowProjector(descriptor);
	if (!(descriptor & static_cast<uint32_t>(Flags::ProjectedUV)) || (!ordinary && !special)) return;
	// Completed geometry coverage is independent of raster projector publication.
	if(NativePBR::IsOrdinarySnowProjector(descriptor) && draws.scene &&
		draws.scene->shadingGeometry && draws.scene->shadingGeometry->HasBakedSnow(sceneInstance))
		return;
	const auto property=draws.projection.find(sceneInstance);
	const bool secondary=ordinary && sceneInstance!=UINT32_MAX && property!=draws.projection.end() &&
		property->second.ValidProjection() && !(descriptor & static_cast<uint32_t>(Flags::Skinned));
	// Even a failed second observation invalidates secondary reuse.
	if (secondary) {
		const auto existing=draws.projectionTextures.find(sceneInstance);
		if (existing!=draws.projectionTextures.end()) existing->second.repeatedConstants=true;
	}
	ProjectedTextureObservation observation;
	observation.descriptor=descriptor;
	// Only stationary, ordinary authored snow is eligible for permanent
	// world-space projector constants. Moving/skinned projectors still
	// require fresh posed evidence; never reuse a stale transform for them.
	if (NativePBR::IsOrdinarySnowProjector(descriptor) &&
		!(descriptor & static_cast<uint32_t>(Flags::Skinned)) &&
		draws.activeGeometry && draws.activeGeometry<=draws.geometryBindings.size() &&
		draws.activeMaterial && draws.activeMaterial<=draws.materialSources.size()) {
		auto* binding=draws.geometryBindings[draws.activeGeometry-1u];
		const auto& source=draws.materialSources[draws.activeMaterial-1u];
		if (binding && source && source->stationarySnowCoordinates && source==binding->snapshot) {
			auto& snow=binding->snowProjections[descriptor];
			if (!snow) snow=std::make_shared<DX12Native::SnowProjectionBinding>();
			observation.snowBinding=snow;
			observation.snowSource=source;
			// Placement is write-once for the live stationary geometry. A
			// refreshed material snapshot or appearance policy is not a new placement.
			if (snow->publication) {
				observation.nativeSnow=snow->publication;
				observation.samplerModes=observation.nativeSnow->samplerModes;
				observation.observed=true;
				if (secondary) draws.projectionTextures.try_emplace(sceneInstance,observation);
				draws.rasterProjectionTextures.push_back({rasterDraw,secondary?sceneInstance:UINT32_MAX,std::move(observation)});
				return;
			}
		}
	}
	if (!DX12Native::MaterialFrameContract::ConstantSnapshotFits(draws.constantSnapshots,draws.grassConstantSnapshots,kOtherSnapshotCapacity)) return;
	constexpr std::array<uint32_t,4> slots{3,8,10,11};
	for (size_t i=0;i<slots.size();++i) {
		observation.samplerModes|=(static_cast<uint32_t>(state.PSTextureAddressMode[slots[i]].get())&3u)<<(2u*i);
		auto* view=nativeSourceViews[slots[i]].get();
		if (view) {
			D3D11_SHADER_RESOURCE_VIEW_DESC desc{};
			view->GetDesc(&desc);
			if (desc.ViewDimension!=D3D11_SRV_DIMENSION_TEXTURE2D || desc.Format==DXGI_FORMAT_UNKNOWN) return;
			observation.views[i].copy_from(view);
			if (i==0 && DirectX::IsSRGB(desc.Format)) observation.samplerModes|=256u;
		}
	}
	if (!observation.views.back()) return;
	if (!CaptureProjectedConstants(observation)) { ++draws.constantSnapshotFailures; return; }
	observation.observed=true;
	if (secondary) draws.projectionTextures.try_emplace(sceneInstance,observation);
	draws.rasterProjectionTextures.push_back({rasterDraw,secondary?sceneInstance:UINT32_MAX,std::move(observation)});
}

void DX12NativeScene::StampFullNativeIndexedDraw(uint32_t count, uint32_t start, int32_t base, bool indexed, uint32_t instances, uint32_t firstInstance, bool gpuCounted, bool automatic)
{
	auto* state = globals::state;
	auto& draws = fullNativeRasterDraws;
	if (!draws.active || draws.finalized || !state || !globals::game::graphicsState ||
		draws.stamp.frame != globals::game::graphicsState->GetFrameCount()) return;
	++draws.originalDrawCalls;
	auto& data = state->permutationData;
	data.nativeRasterInstance = data.nativeRasterPrimitiveCount = 0;
	data.nativeRasterMaterialIndex = UINT32_MAX;
	using Type = RE::BSShader::Type;
	using Cache = SIE::ShaderCache;
	const auto descriptor = state->modifiedPixelDescriptor;
	bool writer = false;
	bool attributes = false, instanceVarying = false;
	if (!draws.touchesVisibility) { state->UpdatePermutationBuffer(); return; }
	if (state->currentShader && state->customPixelShader &&
		nativeInputPS == Util::AsReal(state->customPixelShader->shader)) {
		switch (state->currentShader->shaderType.get()) {
		case Type::Lighting:
			writer = attributes = (descriptor & uint32_t(Cache::LightingShaderFlags::Deferred)) != 0;
			instanceVarying = writer;
			break;
		case Type::DistantTree:
			writer = attributes = (descriptor & uint32_t(Cache::DistantTreeShaderFlags::Deferred)) != 0 && !(descriptor & 1u);
			instanceVarying = writer;
			break;
		case Type::Effect:
			writer = attributes = (descriptor & uint32_t(Cache::EffectShaderFlags::Deferred)) != 0;
			instanceVarying = writer;
			break;
		case Type::Grass: {
			const auto technique = descriptor & 15u;
			writer = attributes = technique != uint32_t(Cache::GrassShaderTechniques::RenderDepth);
			instanceVarying = writer;
			break;
		}
		default: break; // Unverified permutations must not certify visibility.
		}
	}
	const bool localInvalidator = writer && draws.identityTargetsBound && draws.replacement;
	const bool coherent = localInvalidator && draws.targetsBound && draws.depthTest;
	if (localInvalidator) ++draws.knownWriters;
	else {
		if (draws.diagnosticSample && draws.unknownWriters == draws.unknownClears + draws.unknownResets)
			logger::warn("[D02] frame={} first unknown draw shader={} shaderId={} descriptor={:#x} originalPSMatch={} writer={} identityTargets={} allTargets={} replacement={} depthTest={} rt0Blend={} rt0Mask={:#x} alphaToCoverage={} topology={} activeGeometry={} indexed={} count={}",
				draws.stamp.frame, state->currentShader ? magic_enum::enum_name(state->currentShader->shaderType.get()) : std::string_view("none"), state->currentShader ? uint32_t(state->currentShader->shaderType.get()) : UINT32_MAX, descriptor,
				bool(state->customPixelShader && nativeInputPS == Util::AsReal(state->customPixelShader->shader)), writer, draws.identityTargetsBound, draws.targetsBound, draws.replacement, draws.depthTest, draws.rt0Blend, draws.rt0WriteMask, draws.rt0AlphaToCoverage, uint32_t(nativeInputTopology), draws.activeGeometry, indexed, count);
		InvalidateNativeInputVisibility();
	}
	// A recognized blended or unsupported writer still emits the zero
	// identity in the original raster operation, invalidating only its pixels.
	const bool strip=nativeInputTopology==D3D11_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP;
	const bool list=nativeInputTopology==D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST;
	// A tessellated pixel's SV_PrimitiveID identifies the original patch,
	// not a triangle in a secondary BLAS. Admit only our verified 3-point stages.
	const bool patch=nativeInputTopology==D3D11_PRIMITIVE_TOPOLOGY_3_CONTROL_POINT_PATCHLIST &&
		state->currentShader && state->currentShader->shaderType.get()==Type::Lighting &&
		globals::features::snowDeformation.HasNativeLightingPatch();
	const uint32_t directBound=NativePBR::InputOnly::RasterTriangleBound(count,strip);
	// Recognized foliage can issue original bounded direct or GPU-driven draws
	// without a geometry callback. The original draw and bound source SRVs
	// establish raster-local evidence, never exact scene correspondence.
	const bool drawLocalFoliage = !draws.activeGeometry && state->currentShader &&
		(state->currentShader->shaderType.get() == Type::Grass || state->currentShader->shaderType.get() == Type::DistantTree);
	const bool geometryReady = draws.activeGeometry || drawLocalFoliage;
	const bool topologyReady = strip || list || patch;
	const bool rangeReady = gpuCounted || (directBound && instances);
	// RT0 is not a material plane. Isolate only its write-mask predicate;
	// genuine blend, alpha-to-coverage and all MRT/depth checks remain intact.
	const bool maskBypassed = draws.diagnosticRT0Bypass && !draws.opaqueReplacement && draws.replacement &&
		!draws.rt0Blend && !draws.rt0AlphaToCoverage && draws.rt0WriteMask != D3D11_COLOR_WRITE_ENABLE_ALL;
	if (draws.diagnosticSample) {
		++draws.diagnosticDraws;
		draws.rejectWriter += !attributes;
		draws.rejectIdentityTargets += !draws.identityTargetsBound;
		draws.rejectTargets += !draws.targetsBound;
		draws.rejectReplacement += !draws.replacement;
		draws.rejectDepth += !draws.depthTest;
		draws.rejectOpaque += !draws.opaqueReplacement;
		draws.rejectRT0Blend += draws.rt0Blend;
		draws.rejectRT0Mask += draws.rt0WriteMask != D3D11_COLOR_WRITE_ENABLE_ALL;
		draws.rejectGeometry += !geometryReady;
		draws.rejectTopology += !topologyReady;
		draws.rejectRange += !rangeReady;
	}
	// Discovery observes actual Lighting draws even when not admitted into
	// the opaque material publication. This does not certify their opacity.
	if (collectMaterialDiscovery.load(std::memory_order_relaxed) && state->IsDeveloperMode() &&
		state->currentShader && state->currentShader->shaderType.get()==Type::Lighting &&
		draws.activeMaterial && draws.activeMaterial<=draws.materialSources.size())
		ObserveMaterialDiscovery(draws.materialSources[draws.activeMaterial-1u],descriptor,state->modifiedVertexDescriptor,
			coherent && attributes && draws.opaqueReplacement && geometryReady && topologyReady && rangeReady && !patch);
	if (!coherent || !attributes || (!draws.opaqueReplacement && !maskBypassed) || !geometryReady || !topologyReady || !rangeReady) {
		state->UpdatePermutationBuffer();
		return;
	}
	// Partial ranges keep their own raster identity. Only an entire matched
	// triangle list with an unshifted index binding maps to a TLAS ordinal.
	const bool exact = !maskBypassed && !gpuCounted && list && indexed && instances == 1 && firstInstance == 0 &&
		draws.activeSceneInstance && start == 0 && base == 0 && nativeInputIndexOffset == 0 && nativeInputIndexElementBytes != 0 &&
		NativePBR::InputOnly::WholeTriangleList(count, draws.activePrimitiveCount);
	// GPU-generated arguments are not read back. Reserve a bounded
	// instance/primitive address space for permutations with a flat instance ID.
	const uint32_t primitiveStride = gpuCounted ? (automatic || !instanceVarying ? UINT32_MAX : 65536u) : directBound;
	const uint32_t instanceLimit = gpuCounted ? (automatic || !instanceVarying ? 1u : 65536u) : instances;
	if ((!instanceVarying && (instances != 1 || (gpuCounted && indexed))) ||
		uint64_t(primitiveStride)*instanceLimit > uint64_t(UINT32_MAX)+1u ||
		draws.nextRasterDraw >= UINT32_MAX/80u-1u) {
		if (draws.diagnosticSample) ++draws.rejectBounds;
		state->UpdatePermutationBuffer();
		return;
	}
	const uint32_t encoded = uint32_t(draws.drawRecords.size()+1u);
	if (maskBypassed) draws.allWritersKnown = false; // do not falsely certify experimental admission
	if (draws.diagnosticSample) {
		++draws.diagnosticAdmitted;
		draws.diagnosticBypassed += maskBypassed;
		draws.admittedMissingMaterial += !drawLocalFoliage && !draws.activeMaterial;
	}
	++draws.nextRasterDraw;
	if (drawLocalFoliage) ++draws.draws;
	data.nativeRasterInstance = encoded;
	data.nativeRasterPrimitiveCount = primitiveStride;
	const uint32_t sceneInstance = exact ? draws.activeSceneInstance-1u : UINT32_MAX;
	if (exact && draws.scene && draws.scene->materialEvaluation) {
		const auto& indices = draws.scene->materialEvaluation->rasterMaterialIndices;
		if (sceneInstance < indices.size()) data.nativeRasterMaterialIndex = indices[sceneInstance];
	}
	const uint32_t shaderClass=uint32_t(state->currentShader->shaderType.get());
	std::array<uint8_t, 16> addressModes{};
	addressModes.fill(UINT8_MAX);
	if (globals::game::shadowState) {
		const auto& shadow = globals::game::shadowState->GetRuntimeData();
		for (uint32_t i = 0; i < addressModes.size(); ++i)
			addressModes[i] = static_cast<uint8_t>(shadow.PSTextureAddressMode[i].get());
	}
	using namespace DX12Native::TextureRevision;
	const uint64_t revisionEpoch=epoch.load(std::memory_order_acquire);
	const uint64_t revisionSerial=serial.load(std::memory_order_acquire);
	if (nativeSourceRevisionEpoch!=revisionEpoch || nativeSourceRevisionSerial!=revisionSerial) {
		nativeSourceRevisionCache.clear();
		nativeSourceRevisionEpoch=revisionEpoch;
		nativeSourceRevisionSerial=revisionSerial;
	}
	if (nativeSourceViewsDirty || !nativeSourceSnapshot || nativeSourceSnapshot->shaderClass != shaderClass ||
		nativeSourceSnapshot->addressModes != addressModes ||
		nativeSourceSnapshot->revisionEpoch!=revisionEpoch || nativeSourceSnapshot->revisionSerial!=revisionSerial) {
		auto sources=std::make_shared<NativePBR::RasterSourceViews>();
		sources->shaderClass=shaderClass;
		sources->addressModes=addressModes;
		sources->views=nativeSourceViews;
		sources->revisionEpoch=revisionEpoch;
		sources->revisionSerial=revisionSerial;
		// All cached pointers are retained by immutable draw snapshots until
		// this pass ends. Limit metadata work and memory even on large scenes.
		for (uint32_t role=0;role<sources->revisions.size();++role) {
			const uint32_t slot=role==16u ? 124u : role;
			auto* view=sources->views[slot].get();
			if (!view) continue;
			if (auto found=nativeSourceRevisionCache.find(view);found!=nativeSourceRevisionCache.end())
				sources->revisions[role]=found->second;
			else {
				const auto stamp=ReadView(view);
				sources->revisions[role]=stamp;
				if (nativeSourceRevisionCache.size()<4096u) nativeSourceRevisionCache.emplace(view,stamp);
			}
		}
		// A concurrent write makes this observation uncertain. Do not publish
		// the captured version as known; a later draw will reacquire it.
		if (epoch.load(std::memory_order_acquire)!=revisionEpoch || serial.load(std::memory_order_acquire)!=revisionSerial) {
			sources->revisions={};
			nativeSourceRevisionCache.clear();
		}
		nativeSourceSnapshot=std::move(sources);
		nativeSourceViewsDirty=false;
	}
	draws.drawSourceViews.push_back(nativeSourceSnapshot);
	uint32_t materialOrdinal = drawLocalFoliage ? 0u : draws.activeMaterial;
	if (materialOrdinal && materialOrdinal <= draws.materialSources.size()) {
		const auto source = draws.materialSources[materialOrdinal-1u];
		// The actual draw descriptor is authoritative, not the material
		// feature observed before the engine selected its permutation.
		if (source && source->rasterOpaqueIceCandidate &&
			(state->currentShader->shaderType.get()!=Type::Lighting ||
			 !NativePBR::IsOpaqueIceRasterDraw(descriptor,state->modifiedVertexDescriptor) || patch)) {
			const auto [it, inserted] = draws.incompatibleIceRows.try_emplace(materialOrdinal,0u);
			if (inserted) {
				auto ordinary = std::make_shared<DX12::PreparedMaterialSource>(*source);
				ordinary->rasterOpaqueIceCandidate = false;
				draws.materialSources.push_back(std::move(ordinary));
				it->second = uint32_t(draws.materialSources.size());
			}
			materialOrdinal = it->second;
		}
	}
	draws.drawRecords.push_back({ encoded, draws.activeGeometry, materialOrdinal, sceneInstance,
		primitiveStride, 0u, data.nativeRasterMaterialIndex, count, start, nativeInputIndexOffset, nativeInputIndexElementBytes,
		base, descriptor, state->modifiedVertexDescriptor, data.ExtraShaderDescriptor, data.ExtraFeatureDescriptor,
		instanceLimit, firstInstance, indexed ? 1u : 0u, (gpuCounted ? 1u : 0u) | (strip ? 2u : 0u) | (automatic ? 4u : 0u) | (patch ? 8u : 0u) });
	if (state->currentShader->shaderType.get()==Type::Lighting &&
		(descriptor & uint32_t(Cache::LightingShaderFlags::ProjectedUV)))
		CaptureRasterProjectedDraw(encoded,sceneInstance);
	if (state->currentShader->shaderType.get()==Type::Lighting &&
		(Cache::GetLightingTechnique(descriptor)==Cache::LightingShaderTechniques::MTLand || Cache::GetLightingTechnique(descriptor)==Cache::LightingShaderTechniques::MTLandLODBlend))
		CaptureRasterTerrainDraw(encoded,descriptor);
	if (state->currentShader->shaderType.get()==Type::Grass &&
		(descriptor&15u)==uint32_t(Cache::GrassShaderTechniques::TruePbr)) CaptureRasterPbrGrass(encoded);
	state->UpdatePermutationBuffer();
}

void DX12NativeScene::FinishFullNativeRasterDraws()
{
	ZoneScopedN("DX12::RasterInputs::Publish");
	if (!globals::game::graphicsState)
		return;
	auto& draws = fullNativeRasterDraws;
	if (!draws.active || draws.finalized) return;
	if (draws.stamp.frame != globals::game::graphicsState->GetFrameCount()) return;
	draws.finalized = true;
	draws.active = false;
	nativeSourceSnapshot.reset();
	nativeSourceViews={};
	nativeSourceViewsDirty=true;
	if (!backend) {
		std::string reason;
		backend = GraphicsBackend::Create(globals::d3d::device, globals::d3d::context, reason);
	}
	if (backend && globals::game::renderer) {
		auto& targets = globals::game::renderer->GetRuntimeData().renderTargets;
		std::array<ID3D11Texture2D*, NativePBR::InputOnly::kPlaneCount> inputs{
			Util::AsReal(targets[ALBEDO].texture), Util::AsReal(targets[SPECULAR].texture),
			Util::AsReal(targets[REFLECTANCE].texture), Util::AsReal(targets[MASKS].texture) };
		const auto world = globals::state ? GetWorldFrame(draws.stamp.frame, globals::state->frameCount) : nullptr;
		rawInputCapture.Publish(*backend, Util::AsReal(targets[MASKS2].texture), inputs, draws.stamp, draws.drawRecords, draws.materialSources, draws.drawSourceViews, draws.draws,
			world ? world->width : 0u, world ? world->height : 0u,
			draws.allWritersKnown && draws.knownWriters != 0 && world != nullptr,
			DX12Native::DiagnosticGates::Enabled(draws.diagnosticGates, DX12Native::DiagnosticGates::Winner), draws.diagnosticGates,
			[frame = draws.stamp.frame] { return globals::features::nativePBR.WaitForInputRetirement(frame); });
		if (draws.diagnosticSample) {
			const auto raw = rawInputCapture.GetForFrame(draws.stamp.frame);
			logger::info("[D01] frame={} raster scope={} extent={}x{} draws={} rows={} known={} unknown={} published={} certified={} bypass={} failure={}",
				draws.stamp.frame, draws.stamp.scope, world ? world->width : 0u, world ? world->height : 0u, draws.draws, draws.drawRecords.size(), draws.knownWriters, draws.unknownWriters,
				bool(raw), raw && raw->evidence->winnerCertified, raw && raw->diagnosticBypass, rawInputCapture.Failure());
			logger::info("[D02] frame={} drawCalls={} admitted={} bypassEnabled={} bypassAdmitted={} rejectWriter={} rejectIdentityTargets={} rejectAllTargets={} rejectMRTReplacement={} rejectDepth={} rejectOpaque={} rt0Blend={} rt0Mask={} rejectGeometry={} rejectTopology={} rejectRange={} rejectBounds={} admittedMissingMaterial={} geometryObservations={} geometryObservationRejected={} unknownClears={} unknownResets={}",
				draws.stamp.frame, draws.diagnosticDraws, draws.diagnosticAdmitted, draws.diagnosticRT0Bypass, draws.diagnosticBypassed, draws.rejectWriter, draws.rejectIdentityTargets, draws.rejectTargets, draws.rejectReplacement, draws.rejectDepth, draws.rejectOpaque, draws.rejectRT0Blend, draws.rejectRT0Mask, draws.rejectGeometry, draws.rejectTopology, draws.rejectRange, draws.rejectBounds, draws.admittedMissingMaterial, draws.geometryObservations, draws.geometryObservationRejected, draws.unknownClears, draws.unknownResets);
		}
	}
	// Primary projector rows are keyed by the original draw ordinal. A
	// secondary instance lookup is published only for unambiguous matches.
	if (backend) {
		using namespace DX12Native;
		std::vector<ProjectedInputDraw> inputs, residentSnow;
		// Stage at most one publication worth of candidates per class; the
		// GPU row, descriptor and upload limits remain unchanged.
		inputs.reserve(kMaxProjectedDraws * MaterialFrameContract::kTransferClassCount);
		std::array<std::vector<size_t>,MaterialFrameContract::kTransferClassCount> classes;
		const bool secondaryScene=draws.scene && draws.scene==acceleration.GetScene() &&
			draws.stamp.geometryRevision && draws.stamp.materialRevision;
		const auto snowAppearance = static_cast<NativePBR::ProjectedSnowAppearance>(
			NativePBR::projectedSnowAppearance.load(std::memory_order_relaxed));
		for (const auto& projectionDraw:draws.rasterProjectionTextures) {
			const auto& observation=projectionDraw.texture;
			if (!projectionDraw.rasterDraw || projectionDraw.rasterDraw>draws.drawRecords.size() ||
				observation.conflicted) continue;
			const bool terrain=observation.rowKind==kRasterTerrainRow;
			uint32_t instance=observation.rowKind;
			if (instance==UINT32_MAX && secondaryScene && projectionDraw.sceneInstance!=UINT32_MAX) {
				const auto property=draws.projection.find(projectionDraw.sceneInstance);
				const auto match=draws.projectionTextures.find(projectionDraw.sceneInstance);
				if (property!=draws.projection.end() && property->second.ValidProjection() &&
					match!=draws.projectionTextures.end() && !match->second.conflicted && !match->second.repeatedConstants)
					instance=projectionDraw.sceneInstance;
			}
			if (observation.nativeSnow) {
				ProjectedInputDraw input;
				input.instance=instance;
				input.descriptor=observation.descriptor;
				input.rasterDraw=projectionDraw.rasterDraw;
				input.nativeSnow=observation.nativeSnow;
				input.samplerModes=observation.nativeSnow->samplerModes & ~NativePBR::kProjectedSnowReducedDetail;
				if (DX12Native::ShadowPerformanceSampling(GetFullNativeQuality(draws.stamp.frame)))
					input.samplerModes|=NativePBR::kProjectedSnowReducedDetail;
				residentSnow.push_back(std::move(input));
				continue;
			}
			if (terrain ? (observation.constantSlot<kOtherSnapshotCapacity ||
				observation.constantSlot-kOtherSnapshotCapacity>=draws.terrainConstantSnapshots) :
				observation.constantSlot>=draws.constantSnapshots) continue;
			const auto& slot=projectedConstantPool[observation.constantSlot];
			const bool needsPixelConstants=!terrain || observation.constantOffsets[2]!=UINT32_MAX || observation.constantOffsets[3]!=UINT32_MAX;
			if ((observation.constantOffsets[0]!=UINT32_MAX && !slot.views[0]) || (needsPixelConstants && !slot.views[1])) continue;
			if (inputs.size() == kMaxProjectedDraws) continue;
			const uint32_t lane=observation.rowKind==kRasterTerrainRow ? 6u : 0u;
			classes[lane].push_back(inputs.size());
			inputs.push_back({instance,observation.descriptor,observation.samplerModes,
				{observation.constantOffsets[0]==UINT32_MAX ? nullptr : slot.views[0].get(),needsPixelConstants?slot.views[1].get():nullptr},observation.constantOffsets,observation.views,projectionDraw.rasterDraw});
			inputs.back().extraSamplerModes=observation.extraData;
			inputs.back().snowBinding=observation.snowBinding;
			inputs.back().snowSource=observation.snowSource;
			// Retire the three appearance roles for each classified snow
			// projector whose coverage consumer is procedural. Keep
			// authored mask, constants and all engine-owned views.
			const bool ordinarySnow=NativePBR::IsOrdinarySnowProjector(observation.descriptor);
			const bool specialSnow=NativePBR::IsSpecialSnowProjector(observation.descriptor);
			if (!terrain && (ordinarySnow || specialSnow)) {
				auto& input = inputs.back();
				const auto mode=snowAppearance;
				input.samplerModes = NativePBR::PackProjectedSnowPolicy(input.samplerModes, mode);
				const auto ordinal=draws.drawRecords[projectionDraw.rasterDraw-1u].materialOrdinal;
				if (ordinal && ordinal<=draws.materialSources.size() && draws.materialSources[ordinal-1u] &&
					draws.materialSources[ordinal-1u]->stationarySnowCoordinates)
					input.samplerModes|=NativePBR::kProjectedSnowStationaryCoordinates;
				if (DX12Native::ShadowPerformanceSampling(GetFullNativeQuality(draws.stamp.frame)))
					input.samplerModes|=NativePBR::kProjectedSnowReducedDetail;
				if (mode == NativePBR::ProjectedSnowAppearance::ProceduralRetire) {
					for (size_t role = 0; role < 3u; ++role) {
						if (input.views[role]) ++input.retiredAppearanceRoles;
						input.views[role] = nullptr;
					}
				}
			}
			const auto& source=draws.drawSourceViews[projectionDraw.rasterDraw-1u];
			const std::array<uint32_t,4> slots=terrain ? std::array<uint32_t,4>{13u,15u,UINT32_MAX,UINT32_MAX} : std::array<uint32_t,4>{3u,8u,10u,11u};
			for (size_t role=0;role<slots.size();++role) {
				const uint32_t original=slots[role];
				if (source && original<source->views.size() && source->views[original].get()==observation.views[role].get())
					inputs.back().revisions[role]=source->Revision(original);
			}
		}
		// Non-Lighting shader classes use their actual bound PS SRVs. Import
		// through the same typed mip transfer, but use reserved row kinds and
		// no projector constants. Never reinterpret these as Lighting TXSTs.
		using Type = RE::BSShader::Type;
		std::map<std::array<uintptr_t,8>,size_t> materialRows;
		const auto drawCount=std::min(draws.drawRecords.size(),draws.drawSourceViews.size());
		uint32_t projectedRequested=0;
		const size_t start=drawCount ? (uint64_t(nativeMaterialTransferSequence)*kMaxProjectedDraws)%drawCount : 0u;
		for (size_t offset=0; offset<drawCount; ++offset) {
			const size_t i=(start+offset)%drawCount;
			const auto& record=draws.drawRecords[i];
			const auto& source=draws.drawSourceViews[i];
			if (!source || !record.encodedIdentity) continue;
			ProjectedInputDraw input;
			input.rasterDraw=record.encodedIdentity;
			const DX12::PreparedMaterialSource* effectSource=nullptr;
			std::array<uint32_t,4> slots{0u,UINT32_MAX,UINT32_MAX,UINT32_MAX};
			switch (static_cast<Type>(source->shaderClass)) {
			case Type::Lighting: {
				using Cache=SIE::ShaderCache;
				using Flags=Cache::LightingShaderFlags;
				using Techniques=Cache::LightingShaderTechniques;
				const auto technique=Cache::GetLightingTechnique(record.pixelDescriptor);
				// Keep actual gloss, FaceGen and fur texture semantics separate.
				// Projectors already own a distinct draw row; combinations stay limited.
				if (record.pixelDescriptor&uint32_t(Flags::ProjectedUV)) { ++projectedRequested; continue; }
				const bool fur=(record.pixelDescriptor&uint32_t(Flags::FurShells))!=0u;
				const bool face=technique==Techniques::Facegen;
				const bool gloss=(record.vertexDescriptor&uint32_t(Flags::ModelSpaceNormals)) &&
					(record.pixelDescriptor&uint32_t(Flags::Specular)) &&
					(technique==Techniques::None || face || technique==Techniques::FacegenRGBTint ||
					 technique==Techniques::Hair || technique==Techniques::Glowmap);
				if (!fur && !face && !gloss) continue;
				input.instance=kRasterModelSpecularRow;
				slots={gloss ? 2u : UINT32_MAX,face ? 3u : UINT32_MAX,face ? 4u : UINT32_MAX,fur ? 124u : UINT32_MAX};
				break;
			}
			case Type::Grass: {
				if ((record.pixelDescriptor&15u)!=uint32_t(SIE::ShaderCache::GrassShaderTechniques::TruePbr)) {
					input.instance=kRasterGrassRow; break;
				}
				const auto captured=std::ranges::lower_bound(draws.grassConstants,record.encodedIdentity,{},[](const auto& entry){return entry.first;});
				if (captured==draws.grassConstants.end() || captured->first!=record.encodedIdentity) continue;
				input.instance=kRasterPbrGrassRow;
				input.constants[1]=projectedConstantPool[captured->second].views[1].get();
				input.descriptor=captured->second; // distinct immutable constant snapshot; never alias by SRV alone
				slots={0u,2u,3u,4u};
				for (uint32_t role=0;role<2u;++role) {
					const uint32_t slot=5u+role;
					input.extraViews[role]=source->views[slot];
					input.extraRevisions[role]=source->Revision(slot);
					input.extraSamplerModes|=uint32_t(source->addressModes[slot]&3u)<<(2u*role);
					if (input.extraViews[role]) {
						D3D11_SHADER_RESOURCE_VIEW_DESC view{};
						input.extraViews[role]->GetDesc(&view);
						if (DirectX::IsSRGB(view.Format)) input.extraSamplerModes|=1u<<(8u+role);
					}
				}
				break;
			}
			case Type::DistantTree: input.instance=kRasterDistantTreeRow; break;
			case Type::Effect: {
				if (!record.materialOrdinal || record.materialOrdinal>draws.materialSources.size()) continue;
				const auto& material=draws.materialSources[record.materialOrdinal-1u];
				if (!material || !material->rasterEffect) continue;
				effectSource=material.get();
				const auto& effect=*material->rasterEffect;
				if (!std::ranges::all_of(effect.baseColor, [](float v) { return std::isfinite(v); }) ||
					!std::isfinite(effect.baseColorScale)) continue;
				input.instance=kRasterEffectRow;
				input.offsets=std::bit_cast<std::array<uint32_t,4>>(effect.baseColor);
				input.descriptor=std::bit_cast<uint32_t>(effect.baseColorScale);
				// Only import the grayscale slot if this draw actually uses it.
				if (record.pixelDescriptor & ((1u<<19u)|(1u<<20u))) slots[1]=4u;
				if (!(record.pixelDescriptor & ((1u<<6u)|(1u<<19u)|(1u<<20u)))) slots[0]=UINT32_MAX;
				break;
			}
			default: continue;
			}
			bool supported=true;
			for (size_t role=0; role<slots.size(); ++role) {
				const auto slot=slots[role];
				if (slot==UINT32_MAX) continue;
				// Fur t124 explicitly samples the original color sampler s0.
				const uint32_t sampler=slot==124u ? 0u : slot;
				if (sampler>=source->addressModes.size() || source->addressModes[sampler]>3u) { supported=false; break; }
				input.samplerModes|=uint32_t(source->addressModes[sampler])<<(2u*role);
				input.views[role]=source->views[slot];
				input.revisions[role]=source->Revision(slot);
				if (!input.views[role]) continue;
				D3D11_SHADER_RESOURCE_VIEW_DESC view{};
				input.views[role]->GetDesc(&view);
				if (DirectX::IsSRGB(view.Format)) input.samplerModes|=1u<<(8u+role);
			}
			if (!supported || (slots[0]!=UINT32_MAX && !input.views[0] && input.instance!=kRasterModelSpecularRow)) continue;
			const std::array<uintptr_t,8> key{input.instance,input.samplerModes,
				reinterpret_cast<uintptr_t>(input.views[0].get()),reinterpret_cast<uintptr_t>(input.views[1].get()),
				reinterpret_cast<uintptr_t>(input.views[2].get()),reinterpret_cast<uintptr_t>(input.views[3].get()),
				reinterpret_cast<uintptr_t>(effectSource),input.descriptor};
			if (const auto found=materialRows.find(key); found!=materialRows.end() &&
				inputs[found->second].revisions==input.revisions && inputs[found->second].extraRevisions==input.extraRevisions) {
				inputs[found->second].rasterAliases.push_back(input.rasterDraw);
				continue;
			}
			const uint32_t lane=UINT32_MAX-input.instance;
			if (lane>=classes.size() || classes[lane].size()>=kMaxProjectedDraws) continue;
			materialRows.emplace(key,inputs.size());
			classes[lane].push_back(inputs.size());
			inputs.push_back(std::move(input));
		}
		// Interleave classes before both row admission and texture allocation.
		// Rotate the lead class and the candidate within each class across
		// publications, including when the byte budget allows only one import.
		std::array<uint32_t,MaterialFrameContract::kTransferClassCount> remaining{}, used{};
		for (size_t lane=0; lane<classes.size(); ++lane) remaining[lane]=uint32_t(classes[lane].size());
		std::vector<ProjectedInputDraw> admitted;
		admitted.reserve(residentSnow.size()+kMaxProjectedDraws);
		for (auto& resident:residentSnow) {
			if (admitted.size()>=kMaxPublishedProjectionRows) break;
			admitted.push_back(std::move(resident));
		}
		// Rebind already acquired stationary coverage to the current TLAS
		// independently of this frame's projected draw observations. Match the
		// exact live geometry/topology and original world placement, not an old
		// instance ordinal or an unverified engine pointer.
		if (secondaryScene && draws.scene->inputs) {
			std::unordered_set<uint32_t> residentInstances;
			for (const auto& row : admitted)
				if (row.instance != UINT32_MAX) residentInstances.insert(row.instance);
			const auto& geometry = draws.scene->inputs->geometry;
			for (size_t i = 0; i < geometry.size() && i < UINT32_MAX; ++i) {
				const auto ordinal = uint32_t(i);
				if (residentInstances.contains(ordinal) || !geometry[i] ||
					(draws.scene->shadingGeometry && draws.scene->shadingGeometry->HasBakedSnow(ordinal))) continue;
				const auto& shape = *geometry[i];
				const auto key = shape.casterSource.geometry;
				const auto* binding = acceleration.FindGeometryMaterial(reinterpret_cast<const RE::BSGeometry*>(key));
				const auto witness = proceduralPlacementWitnesses.find(key);
				if (!binding || !binding->proceduralTopology.Valid() ||
					witness == proceduralPlacementWitnesses.end() || witness->second.moved ||
					!DX12::SameCasterSource(shape.casterSource, binding->proceduralTopology, shape.transform, witness->second.transform))
					continue;
				ProjectedInputDraw row;
				for (const auto& [descriptor, snow] : binding->snowProjections) {
					if (!snow || !snow->publication || !NativePBR::IsOrdinarySnowProjector(descriptor)) continue;
					// The current secondary lookup has one row per instance.
					// Do not choose an arbitrary projector when more than one exists.
					if (row.nativeSnow) { row.nativeSnow.reset(); break; }
					row.descriptor = descriptor;
					row.nativeSnow = snow->publication;
				}
				if (!row.nativeSnow) continue;
				if (admitted.size() >= kMaxPublishedProjectionRows) break;
				row.instance = ordinal;
				row.samplerModes = row.nativeSnow->samplerModes & ~NativePBR::kProjectedSnowReducedDetail;
				if (DX12Native::ShadowPerformanceSampling(GetFullNativeQuality(draws.stamp.frame)))
					row.samplerModes |= NativePBR::kProjectedSnowReducedDetail;
				admitted.push_back(std::move(row));
				residentInstances.insert(ordinal);
			}
			// A later fresh transfer must not overwrite the authoritative
			// secondary placement. It may still serve its original primary draw.
			for (auto& row : inputs)
				if (residentInstances.contains(row.instance)) row.instance = UINT32_MAX;
		}
		const auto residentRows=admitted.size();
		uint32_t cursor=nativeMaterialTransferSequence%MaterialFrameContract::kTransferClassCount;
		// Reserve rows for every captured terrain candidate. Interleave import
		// ordering, but do not let unrelated classes exhaust its row quota.
		const uint32_t otherRowLimit=kMaxProjectedDraws-remaining[6];
		uint32_t otherRows=0;
		while (admitted.size()-residentRows<kMaxProjectedDraws && admitted.size()<kMaxPublishedProjectionRows) {
			const uint32_t lane=otherRows>=otherRowLimit ? (remaining[6]?6u:UINT32_MAX) : MaterialFrameContract::NextTransferClass(remaining,cursor);
			if (lane==UINT32_MAX) break;
			if (lane!=6u) ++otherRows;
			const auto& candidates=classes[lane];
			const size_t row=(uint64_t(nativeMaterialTransferSequence/MaterialFrameContract::kTransferClassCount)+used[lane]++)%candidates.size();
			admitted.push_back(std::move(inputs[candidates[row]]));
			--remaining[lane];
			cursor=(lane+1u)%MaterialFrameContract::kTransferClassCount;
		}
		const bool published=!admitted.empty() && globals::features::nativePBR.PublishProjection(*backend,draws.stamp,admitted);
		if (draws.diagnosticGates & DX12Native::DiagnosticGates::TraceMask)
			logger::info("[D14] frame={} projectedRequested={} projectedCaptured={} projectedConstantFailures={} projectedCandidates={} projectedAdmitted={} terrainCandidates={} terrainCaptured={} terrainPageStart={} terrainRows={} terrainAdmitted={} transferRows={} published={}",
				draws.stamp.frame,projectedRequested,draws.constantSnapshots,draws.constantSnapshotFailures,classes[0].size(),
				classes[0].size()-remaining[0],draws.terrainCandidates,draws.terrainConstantSnapshots,terrainSnapshotStart,
				classes[6].size(),classes[6].size()-remaining[6],admitted.size(),published);
		if (published) ++nativeMaterialTransferSequence;
		// A page with no capturable rows must not permanently stall the cursor.
		if (published || !draws.terrainConstantSnapshots)
			terrainSnapshotStart=MaterialFrameContract::NextSnapshotPage(terrainSnapshotStart,draws.terrainCandidates,kTerrainSnapshotCapacity);
	}
}

std::function<void()> DX12NativeScene::OnRenderPassBegin(const RE::BSRenderPass* pass)
{
	if (loaded && !globals::game::isVR && globals::features::dx12Control.WantsMaterialPreparation()) {
		if (!globals::state)
			return nullptr;
		auto& data = globals::state->permutationData;
		const auto oldBase = data.nativeRasterInstance;
		const auto oldCount = data.nativeRasterPrimitiveCount;
		const auto oldMaterialIndex = data.nativeRasterMaterialIndex;
		const auto oldGeometry = fullNativeRasterDraws.activeGeometry, oldMaterial = fullNativeRasterDraws.activeMaterial;
		const auto oldSceneInstance = fullNativeRasterDraws.activeSceneInstance, oldPrimitiveCount = fullNativeRasterDraws.activePrimitiveCount;
		const auto oldProjection = fullNativeRasterDraws.activeProjectedInstance;
		const auto oldStamp = fullNativeRasterDraws.stamp;
		fullNativeRasterDraws.activeProjectedInstance = UINT32_MAX;
		data.nativeRasterInstance = data.nativeRasterPrimitiveCount = 0;
		data.nativeRasterMaterialIndex = UINT32_MAX;
		fullNativeRasterDraws.activeGeometry = fullNativeRasterDraws.activeMaterial = 0;
		fullNativeRasterDraws.activeSceneInstance = fullNativeRasterDraws.activePrimitiveCount = 0;
		if (pass && pass->geometry) {
			ObserveFullNativeRasterDraw(*pass->geometry);
			// Capture the original material identity first. The subsequent
			// reference swap never edits TXST names or the engine texture cache.
			const auto& runtime=pass->geometry->GetGeometryRuntimeData();
			if (!globals::state->isMapMenuOpen && runtime.shaderProperty && runtime.shaderProperty->material) {
				if (NativePBR::IsProtectedTextureProperty(*runtime.shaderProperty))
					NativePBR::PreserveProtectedMaterialTextures(*runtime.shaderProperty->material);
				else NativePBR::SubstituteLoadedMaterial(*runtime.shaderProperty->material);
			}
		}
		return [this, oldBase, oldCount, oldMaterialIndex, oldGeometry, oldMaterial, oldSceneInstance, oldPrimitiveCount, oldProjection, oldStamp] {
			fullNativeRasterDraws.activeProjectedInstance =
				fullNativeRasterDraws.stamp == oldStamp && !fullNativeRasterDraws.finalized ? oldProjection : UINT32_MAX;
			const bool same = fullNativeRasterDraws.stamp == oldStamp && !fullNativeRasterDraws.finalized;
			fullNativeRasterDraws.activeGeometry = same ? oldGeometry : 0;
			fullNativeRasterDraws.activeMaterial = same ? oldMaterial : 0;
			fullNativeRasterDraws.activeSceneInstance = same ? oldSceneInstance : 0;
			fullNativeRasterDraws.activePrimitiveCount = same ? oldPrimitiveCount : 0;
			if (globals::state) {
				globals::state->permutationData.nativeRasterInstance = same ? oldBase : 0;
				globals::state->permutationData.nativeRasterPrimitiveCount = same ? oldCount : 0;
				globals::state->permutationData.nativeRasterMaterialIndex = same ? oldMaterialIndex : UINT32_MAX;
			}
		};
	}
	// Observe visible static geometry already drawn by the existing opaque
	// render path. This does not change render-pass state or DX11 draw behavior.
	if (!loaded || !globals::features::dx12Control.IsActive() || globals::game::isVR ||
		!pass || !pass->geometry ||
		GetFrameNativeMode() == DX12::SCMNativeMode::Disabled ||
		!globals::features::upscaling.loaded ||
		!globals::state || globals::state->isMapMenuOpen ||
		(globals::state->permutationData.ExtraShaderDescriptor &
			static_cast<uint32_t>(State::ExtraShaderDescriptors::IsReflections)))
		return nullptr;
	ObserveSCMRigidCaster(*pass->geometry, true);
	return nullptr;
}

void DX12NativeScene::ObserveSCMRigidCaster(RE::BSGeometry& geometry, bool requireStability)
{
	// SCM and already-submitted opaque render passes share this bounded
	// CPU-only capture path. No scene traversal, readback or GPU wait.
	if (!loaded || globals::game::isVR || !globals::features::dx12Control.IsActive() ||
		GetFrameNativeMode() == DX12::SCMNativeMode::Disabled)
		return;
	auto* tri = geometry.AsTriShape();
	if (!tri || geometry.AsDynamicTriShape())
		return;
	const auto& runtime = geometry.GetGeometryRuntimeData();
	if (runtime.skinInstance || runtime.alphaProperty || !runtime.rendererData ||
		!runtime.rendererData->rawVertexData || !runtime.rendererData->rawIndexData)
		return;
	// Ignore effects, sky, water and other non-lighting draws; geometry only.
	const auto* property = runtime.shaderProperty.get();
	if (!property || property->GetRTTI() != globals::rtti::BSLightingShaderPropertyRTTI.get())
		return;
	// A drawn BSTriShape often has no user data of its own; Skyrim keeps the
	// placed reference on an ancestor NiNode. Walk only the existing parent chain.
	bool ancestryRead = false;
	const RE::TESForm* reference = Util::FindSceneOwner(&geometry, false, &ancestryRead);
	if (!ancestryRead || (reference && (reference->IsDynamicForm() || reference->IsActor())))
		return;
	const auto* file = reference ? reference->GetFile(0) : nullptr;
	auto desc = runtime.vertexDesc;
	if (!desc.HasFlag(RE::BSGraphics::Vertex::VF_VERTEX))
		return;
	const auto counts = tri->GetTrishapeRuntimeData();
	const uint32_t stride = desc.GetSize();
	if (stride < 16 || stride > 256 || !counts.vertexCount || !counts.triangleCount ||
		counts.vertexCount > 65535 || counts.triangleCount > 65535)
		return;

	DX12Native::RuntimeGeometryCandidate candidate;
	candidate.referenceKey = reference && file && !file->GetFilename().empty() ?
	                             std::format("{:06X}:{}", reference->GetLocalFormID(), file->GetFilename()) :
	                             std::format("render:{:016X}", reinterpret_cast<std::uintptr_t>(&geometry));
	candidate.shapeName = geometry.name.empty() ? "<unnamed>" : geometry.name.c_str();
	candidate.requiresStability = requireStability;
	candidate.objectIdentity = reinterpret_cast<std::uintptr_t>(&geometry);
	candidate.stride = stride;
	candidate.vertexCount = counts.vertexCount;
	candidate.triangleCount = counts.triangleCount;
	candidate.vertices = runtime.rendererData->rawVertexData;
	candidate.indices = runtime.rendererData->rawIndexData;
	for (uint32_t row = 0; row < 3; ++row)
		for (uint32_t col = 0; col < 3; ++col)
			candidate.transform[4 * row + col] = geometry.world.rotate.entry[row][col] * geometry.world.scale;
	candidate.transform[3] = geometry.world.translate.x;
	candidate.transform[7] = geometry.world.translate.y;
	candidate.transform[11] = geometry.world.translate.z;
	candidate.centerX = geometry.worldBound.center.x;
	candidate.centerY = geometry.worldBound.center.y;
	const uint32_t frame = globals::game::graphicsState ?
	                           globals::game::graphicsState->GetFrameCount() :
	                           0;
	geometryCapture.Observe(candidate, frame, globals::features::dx12Resources.GetGrid());
}

void DX12NativeScene::OnLoadingMenuEvent(bool opening)
{
	if (opening)
		loadingResetPending.store(true, std::memory_order_release);
}

void DX12NativeScene::OnSceneTransitionReset(bool a_opening)
{
	if (a_opening)
		ApplyPendingLoadingReset();
}

void DX12NativeScene::ApplyPendingLoadingReset()
{
	if (!loadingResetPending.exchange(false, std::memory_order_acq_rel))
		return;
	nativeFog.Reset();
	nativeWater.Reset();
	acquisition->Reset();
	terrainSnapshotScope = 0;
	iceClassification.Reset();
	frameNativeModeID.store(UINT32_MAX, std::memory_order_release);
	frameNativeMode.store(DX12::SCMNativeMode::Disabled, std::memory_order_release);
	if (nativeSessionStarted) {
		shadowLightScope.store(0, std::memory_order_release);
		shadowLights.store(nullptr, std::memory_order_release);
		{
			std::scoped_lock lock(runtimeLightMutex);
			runtimeLightFrame = UINT32_MAX;
			runtimeLightSamples.clear();
			ResetFullLightInventory();
		}
		globals::features::upscaling.nativeComposite.ResetShadowHistory();
		fullNativeRasterDraws = {};
		acceleration.ReleaseGeometryMaterials();
		proceduralPlacementWitnesses.clear();
		rawInputCapture.Reset();
		if (characterCasters) characterCasters->Reset();
		ResetFullNativeEnvironment();
		if (fullNativeDirect)
			fullNativeDirect->Reset();
		if (globals::features::dx12Control.UsesExclusiveMaterials()) {
			globals::features::nativePBR.InvalidateGeneration();
			globals::features::nativeLLF.ResetParticleInput();
		}
		raster.Reset();
		shadows.Reset();
		acceleration.Reset();
		geometryCapture.Reset();
	}
}

void DX12NativeScene::OnRuntimeDisabled()
{
	nativeFog.Reset();
	nativeWater.Reset();
	acquisition->Reset();
	terrainSnapshotScope = 0;
	iceClassification.Reset();
	rawInputCapture.Reset();
	projectedConstantPool = {};
	projectedConstantDevice = nullptr;
	if (globals::features::dx12Control.UsesExclusiveMaterials())
		globals::features::nativePBR.ReleaseProjection();
	characterCasters.reset();
	loadingResetPending.store(false, std::memory_order_release);
	frameNativeModeID.store(UINT32_MAX, std::memory_order_release);
	frameNativeMode.store(DX12::SCMNativeMode::Disabled, std::memory_order_release);
	frameExactShadowLights.store(false, std::memory_order_relaxed);
	movingOriginCount.store(0, std::memory_order_relaxed);
	if (!nativeSessionStarted) {
		if (globals::features::dx12Control.UsesExclusiveMaterials()) {
			globals::features::nativeLLF.OnRuntimeDisabled();
			globals::features::nativeIBL.OnRuntimeDisabled();
			globals::features::nativeCubemaps.OnRuntimeDisabled();
			globals::features::nativePBR.OnRuntimeDisabled();
			DX12Native::NativeMaterialEvaluation::ResetSharedTextures();
		}
		return;
	}
	nativeSessionStarted = false;
	shadowLightScope.store(0, std::memory_order_release);
	shadowLights.store(nullptr, std::memory_order_release);
	{
		std::scoped_lock lock(runtimeLightMutex);
		runtimeLightFrame = UINT32_MAX;
		runtimeLightSamples.clear();
		ResetFullLightInventory();
	}
	globals::features::upscaling.nativeComposite.ResetShadowHistory();
	fullNativeRasterDraws = {};
		acceleration.ReleaseGeometryMaterials();
		proceduralPlacementWitnesses.clear();
	ResetFullNativeEnvironment();
	fullNativeDirect.reset();
	if (globals::features::dx12Control.UsesExclusiveMaterials()) {
		globals::features::nativeIBL.Release();
		globals::features::nativeCubemaps.Release();
		globals::features::nativePBR.Release();
		globals::features::nativeLLF.OnRuntimeDisabled();
	}
	raster.Reset();
	shadows.Reset();
	acceleration.Stop();
	if (globals::features::dx12Control.UsesExclusiveMaterials())
		DX12Native::NativeMaterialEvaluation::ResetSharedTextures();
	geometryCapture.Reset();
}

bool DX12NativeScene::CasterInTlas(RE::BSGeometry& geometry) const
{
	const auto scene = acceleration.GetScene();
	if (!scene || !scene->inputs || scene->scope != shadowLightScope.load(std::memory_order_acquire))
		return false;
	const auto* tri = geometry.AsTriShape();
	const auto& rt = geometry.GetGeometryRuntimeData();
	if (!tri || !rt.rendererData || rt.skinInstance || rt.alphaProperty || geometry.AsDynamicTriShape())
		return false;
	const auto counts = tri->GetTrishapeRuntimeData();
	auto desc = rt.vertexDesc;
	const DX12::CasterSource live{ reinterpret_cast<uintptr_t>(&geometry),
		reinterpret_cast<uintptr_t>(rt.rendererData->rawVertexData), reinterpret_cast<uintptr_t>(rt.rendererData->rawIndexData),
		counts.vertexCount, uint32_t(counts.triangleCount) * 3u, desc.GetSize(), 0 };
	std::array<float, 12> transform{};
	for (uint32_t row = 0; row < 3; ++row)
		for (uint32_t col = 0; col < 3; ++col)
			transform[4 * row + col] = geometry.world.rotate.entry[row][col] * geometry.world.scale;
	transform[3] = geometry.world.translate.x;
	transform[7] = geometry.world.translate.y;
	transform[11] = geometry.world.translate.z;
	const auto [first, rangeEnd] = scene->inputs->casterSources.equal_range(live.geometry);
	for (auto it = first; it != rangeEnd; ++it) {
		const auto& shape = scene->inputs->geometry[it->second];
		if (DX12::SameCasterSource(shape->casterSource, live, shape->transform, transform))
			return true;
	}
	return false;
}

void DX12NativeScene::AuditCasterCoverage(RE::BSGeometry& geometry) const
{
	if (!coverageAudit.load(std::memory_order_relaxed) || !globals::state || !globals::state->IsDeveloperMode())
		return;
	(CasterInTlas(geometry) ? coveredCasterChecks : missingCasterChecks).fetch_add(1, std::memory_order_relaxed);
}

json DX12NativeScene::GetStatus() const
{
	json status = { { "active", globals::features::dx12Control.IsActive() },
		{ "shadowOffloadMode", globals::features::dx12Control.IsShadowOffloadMode() },
		{ "frameNativeMode", magic_enum::enum_name(GetFrameNativeMode()) },
		{ "perLightVisibility", false } };
	if (globals::features::dx12Control.UsesExclusiveMaterials()) {
		status["nativeTextureResidency"] = DX12Native::NativeMaterialEvaluation::SharedTextureStatus();
		status["nativeTextureSubstitution"] = NativePBR::NativeTextureSubstitutionStatus();
		const auto provenance = NativePBR::GetTextureProvenanceUsage();
		status["textureProvenance"] = {{"retainedReferences", provenance.retainedReferences},
			{"accountedBytes", provenance.accountedBytes}, {"retired", provenance.retired}};
		const auto acquired = acquisition->GetCounters();
		status["nativeAcquisition"] = { { "entries", acquired.entries }, { "admitted", acquired.admitted },
			{ "deduplicated", acquired.deduplicated }, { "suppressed", acquired.suppressed },
			{ "capacityRejected", acquired.capacityRejected }, { "retryPermissions", acquired.permissions },
			{ "boundedRetries", acquired.retries }, { "failures", acquired.failures },
			{ "armed", acquired.armed }, { "disarmed", acquired.disarmed },
			{ "drawAuthorizations", acquired.drawAuthorizations }, { "drawDenied", acquired.drawDenied },
			{ "outstandingDraws", acquired.outstandingDraws }, { "defaultGameplayDrawBudget", 0u },
			{ "pendingEvents", acquired.pendingEvents }, { "activeRequests", acquired.activeRequests }, { "retainedResults", acquired.retainedResults },
			{ "maxPendingAgeMs", acquired.maxPendingAgeMs }, { "retired", acquired.retired },
			{ "stalePublications", acquired.stalePublications }, { "coordinatorExecutedDraws", 0u }, { "defaultLoadingDrawBudget", 0u },
			{ "contendedLocks", acquired.contendedLocks }, { "lockWaitNs", acquired.lockWaitNs }, { "abandonedDraws", acquired.abandonedDraws } };
		const auto world = worldFrame.load(std::memory_order_acquire);
		status["worldCamera"] = { { "engineFrame", world ? world->engineFrame : 0u },
			{ "pluginFrame", world ? world->pluginFrame : 0u }, { "identity", world ? world->cameraIdentity : 0u },
			{ "width", world ? world->width : 0u }, { "height", world ? world->height : 0u },
			{ "jitterX", world ? world->jitter.x : 0.0f }, { "jitterY", world ? world->jitter.y : 0.0f },
			{ "rejectedUploads", rejectedWorldCameraUploads } };
	}
	if (const auto grid = globals::features::dx12Resources.GetGrid()) {
		json active = json::array();
		json predictive = json::object();
		for (const auto& tile : grid->resident) {
			if (!tile) {
				active.push_back(nullptr);
				continue;
			}
			json rejections = json::array();
			for (const auto& [reason, count] : tile->rejectionReasons)
				rejections.push_back({ { "reason", reason }, { "count", count } });
			active.push_back({ { "x", tile->key.x }, { "y", tile->key.y }, { "state", magic_enum::enum_name(tile->state) },
				{ "shapes", tile->shapes.size() }, { "lights", tile->lights.size() }, { "bytes", tile->bytes },
				{ "failure", tile->failureReason }, { "rejections", std::move(rejections) } });
		}
		for (const auto& tile : grid->predictiveResident) {
			const auto state = tile ? std::string(magic_enum::enum_name(tile->state)) : "Missing";
			predictive[state] = predictive.value(state, 0) + 1;
		}
		status["grid"] = { { "scope", grid->requested.front().scope }, { "size", grid->size },
			{ "revision", grid->geometryRevision }, { "runtimeShapes", grid->runtimeShapes.size() },
			{ "activeTiles", std::move(active) }, { "predictiveStates", std::move(predictive) } };
	}
	if (const auto scene = acceleration.GetScene(); scene && scene->acceleration && scene->inputs) {
		status["tlas"] = { { "published", true }, { "scope", scene->scope }, { "revision", scene->geometryRevision },
			{ "instances", scene->inputs->geometry.size() }, { "preparedShapes", scene->inputs->preparedShapes },
			{ "observedShapes", scene->inputs->observedShapes }, { "duplicateShapes", scene->inputs->duplicateShapes },
			{ "triangles", scene->inputs->triangles } };
	} else {
		status["tlas"] = { { "published", false } };
	}
	if (globals::features::dx12Control.WantsMaterialPreparation()) {
		const auto& draws = fullNativeRasterDraws;
		uint32_t validProjection = 0, conflictingProjection = 0;
		for (const auto& [ordinal, observation] : draws.projection) {
			validProjection += observation.ValidProjection() ? 1u : 0u;
			conflictingProjection += observation.conflicted ? 1u : 0u;
		}
		uint32_t selectedTextureInstances = 0, completeTextureViews = 0, conflictingTextures = 0, uniqueConstantSnapshots = 0;
		for (const auto& [ordinal, observation] : draws.projectionTextures) {
			const auto property = draws.projection.find(ordinal);
			if (property == draws.projection.end() || !property->second.ValidProjection())
				continue;
			if (observation.conflicted) ++conflictingTextures;
			else if (observation.observed) {
				++selectedTextureInstances;
				if (observation.constantSlot != UINT32_MAX && !observation.repeatedConstants) ++uniqueConstantSnapshots;
				if (std::ranges::all_of(observation.views, [](const auto& view) { return bool(view); }))
					++completeTextureViews;
			}
		}
		const auto projectionFrame = globals::features::nativePBR.GetProjection(draws.stamp);
		status["fullNativeProjectionInputs"] = { { "frame", draws.stamp.frame }, { "finalized", draws.finalized },
			{ "projectedDraws", draws.projectedDraws }, { "unmatchedDraws", draws.unmatchedProjectedDraws },
			{ "validPropertyInstances", validProjection }, { "conflictingInstances", conflictingProjection },
			{ "selectedTextureInstances", selectedTextureInstances }, { "completeTextureViews", completeTextureViews },
			{ "conflictingTextureInstances", conflictingTextures },
			{ "constantSnapshots", draws.constantSnapshots }, { "uniqueConstantSnapshots", uniqueConstantSnapshots },
			{ "constantSnapshotFailures", draws.constantSnapshotFailures },
			{ "projectorConstantsReady", projectionFrame != nullptr },
			{ "publishedRows", projectionFrame ? projectionFrame->rowCount : 0u },
			{ "residentProjectedTextures", projectionFrame ? projectionFrame->textures.size() : 0u },
			{ "missingProjectedTextures", projectionFrame ? projectionFrame->missingTextures : 0u },
			{ "projectionTransfers", projectionFrame ? projectionFrame->transferredTextures : 0u },
			{ "projectionNewTextures", projectionFrame ? projectionFrame->newTextures : 0u },
			{ "projectionCacheHits", projectionFrame ? projectionFrame->cacheHits : 0u },
			{ "projectionSuppressedTextures", projectionFrame ? projectionFrame->suppressedTextures : 0u },
			{ "projectionDeferredTextures", projectionFrame ? projectionFrame->deferredTextures : 0u },
			{ "projectionSlotBytes", projectionFrame ? projectionFrame->allocationBytes : 0ull },
			{ "projectionImmutableCacheBytes", projectionFrame ? projectionFrame->immutableCacheBytes : 0ull },
			{ "projectedTexturesReady", projectionFrame && !projectionFrame->missingTextures } };
		status["fullNativeRasterAdmission"] = { { "frame", draws.stamp.frame }, { "scope", draws.stamp.scope },
			{ "geometryRevision", draws.stamp.geometryRevision }, { "materialRevision", draws.stamp.materialRevision },
			{ "draws", draws.draws }, { "candidateDraws", draws.candidates }, { "uniqueInstances", draws.uniqueInstances },
			{ "ambiguousDraws", draws.ambiguous }, { "rejectedDraws", draws.rejected }, { "finalized", draws.finalized },
			{ "casterLookupHits", draws.matchHits }, { "casterLookupMisses", draws.matchMisses },
			{ "materialSnapshotHits", draws.materialSnapshotHits }, { "materialSnapshotMisses", draws.materialSnapshotMisses },
			{ "observedOriginalDrawCalls", draws.originalDrawCalls }, { "expensiveMaterialObservations", draws.expensiveMaterialObservations },
			{ "ownerQueries", draws.ownerQueries }, { "suppressedOwnerQueries", draws.ownerReuses },
			{ "iceClassificationPreparedHits", draws.iceClassificationHits }, { "iceClassificationMisses", draws.iceClassificationMisses },
			{ "ordinaryCacheCandidates", draws.ordinaryCacheCandidates }, { "ordinaryCacheHits", draws.ordinaryCacheHits },
			{ "ordinaryCacheMisses", draws.ordinaryCacheMisses }, { "ordinaryLiveWitnesses", draws.ordinaryLiveWitnesses },
			{ "ordinaryIndependentHits", draws.ordinaryIndependentHits }, { "ordinaryRejectedWitnesses", draws.ordinaryRejectedWitnesses },
			{ "ordinaryWitnessReuses", draws.ordinaryWitnessReuses },
			{ "authoredFlagReads", draws.authoredFlagReads }, { "nifParameterReads", draws.nifParameterReads },
			{ "textureSnapshotReads", draws.textureSnapshotReads }, { "materialUvReads", draws.materialUvReads },
			{ "grassSourceReads", draws.grassSourceReads },
			{ "staticOwnerBypasses", draws.staticOwnerBypasses },
			{ "integerIdentity", true }, { "rasterDrawRecords", draws.drawRecords.size() },
			{ "rawInputPublished", bool(rawInputCapture.GetForFrame(draws.stamp.frame)) },
			{ "rawInputFailure", rawInputCapture.Failure() },
			{ "knownVisibilityWriters", draws.knownWriters }, { "unknownVisibilityWriters", draws.unknownWriters },
			{ "exactPixelIdentity", rawInputCapture.GetForFrame(draws.stamp.frame) &&
				rawInputCapture.GetForFrame(draws.stamp.frame)->evidence->winnerCertified }, { "rasterReplacement", false } };
		const auto frame = globals::game::graphicsState ? globals::game::graphicsState->GetFrameCount() : UINT32_MAX;
		const auto characters = characterCasters ? characterCasters->Get(frame, draws.stamp.scope) : nullptr;
		const auto characterView = characters ? characters->Reflections() : DX12Native::CharacterCasterFrame::ReflectionView{};
		const auto* characterMaterials = characterView.evaluation;
		status["nativeFogRadiance"] = nativeFog.GetStatus();
		status["nativeWaterScene"] = nativeWater.Diagnostics();
		status["fullNativeCharacterCasters"] = { { "submitted", characters != nullptr },
			{ "reflectionMaterialsReady", characterMaterials != nullptr },
			{ "reflectionRigidInstances", characterView.moverCount },
			{ "materialGeneration", characterMaterials ? characterMaterials->revision : 0ull },
			{ "materialParts", characterMaterials ? characterMaterials->instanceCount : 0u },
			{ "residentRecipes", characterMaterials ? characterMaterials->residentRecipes : 0u },
			{ "featureLimitedParts", characterMaterials ? characterMaterials->baseOnlyBindings : 0u },
			{ "failedTextures", characterMaterials ? characterMaterials->failedTextures : 0u },
			{ "materialTextureBytes", characterMaterials ? characterMaterials->textureBytes : 0ull },
			{ "npcUpdateInterval", npcUpdateInterval }, { "playerUpdateInterval", playerUpdateInterval }, { "rigidInstances", characters ? characters->rigidInstances : 0u },
			{ "actorAge", characters && characters->Pose() ? frame - characters->Pose()->frame : UINT32_MAX },
			{ "actorPoseAvailable", characters && characters->Pose() },
			{ "actorPoseExact", characters && characters->ExactPose(frame) },
			{ "actorPoseFrame", characters && characters->Pose() ? characters->Pose()->frame : UINT32_MAX },
			{ "actorPoseSubmittedFrame", characters && characters->Pose() ? characters->Pose()->submittedFrame : UINT32_MAX },
			{ "actorPoseRevision", characters && characters->Pose() ? characters->Pose()->poseRevision : 0ull },
			{ "parts", characters ? characters->parts : 0u }, { "vertices", characters ? characters->vertices : 0u },
			{ "triangles", characters ? characters->triangles : 0u },
			{ "rejectedParts", characterCasters ? characterCasters->RejectedParts() : 0u },
			{ "asyncRigidPacks", characterCasters ? characterCasters->AsyncRigidPacks() : 0ull },
			{ "inlineRigidPacks", characterCasters ? characterCasters->InlineRigidPacks() : 0ull },
			{ "deferredRigidPacks", characterCasters ? characterCasters->DeferredRigidPacks() : 0ull },
			{ "asyncActorRecords", characterCasters ? characterCasters->AsyncActorRecords() : 0ull },
			{ "deferredActorRecords", characterCasters ? characterCasters->DeferredActorRecords() : 0ull },
			{ "staleActorRecords", characterCasters ? characterCasters->StaleActorRecords() : 0ull },
			{ "cancelledActorRecords", characterCasters ? characterCasters->CancelledActorRecords() : 0ull },
			{ "approximateActorRecords", characterCasters ? characterCasters->ApproximateActorRecords() : 0ull },
			{ "actorCaptureAdmissionSkips", characterCasters ? characterCasters->ActorCaptureAdmissionSkips() : 0ull },
			{ "rigidCaptureAdmissionSkips", characterCasters ? characterCasters->RigidCaptureAdmissionSkips() : 0ull },
			{ "actorCaptureMemorySkips", characterCasters ? characterCasters->ActorCaptureMemorySkips() : 0ull },
			{ "rigidMeshHits", characterCasters ? characterCasters->RigidMeshHits() : 0ull },
			{ "rigidMeshMisses", characterCasters ? characterCasters->RigidMeshMisses() : 0ull },
			{ "rigidBlasReuses", characterCasters ? characterCasters->RigidBlasReuses() : 0ull },
			{ "rigidBlasTransformReuses", characterCasters ? characterCasters->RigidBlasTransformReuses() : 0ull },
			{ "rigidRevisionInvalidations", characterCasters ? characterCasters->RigidRevisionInvalidations() : 0ull },
			{ "pendingActorGpuBytes", DX12Native::NativeCharacterCasters::PendingActorGpuBytes() },
			{ "recordedRigidGpuBytes", DX12Native::NativeCharacterCasters::RecordedRigidGpuBytes() },
			{ "residentRigidBlasBytes", characterCasters ? characterCasters->ResidentRigidBlasBytes() : 0ull },
			{ "publishedActorRecords", characterCasters ? characterCasters->PublishedActorRecords() : 0ull },
			{ "actorSnapshotBytes", characterCasters ? characterCasters->ActorSnapshotBytes() : 0ull },
			{ "pendingActorCpuBytes", DX12Native::NativeCharacterCasters::PendingActorBytes() },
			{ "pendingRigidCpuBytes", DX12Native::NativeCharacterCasters::PendingRigidBytes() },
			{ "residentActorGpuBytes", characterCasters ? characterCasters->ResidentActorBytes() : 0ull },
			{ "residentRigidShadingCpuBytes", characterCasters ? characterCasters->ResidentRigidShadingBytes() : 0ull },
			{ "failure", characterCasters ? characterCasters->Failure() : "" } };
		const auto finalColor = globals::features::upscaling.nativeComposite.GetFullNativeFinalColor(frame);
		status["fullNativeComposite"] = { { "finalColorPublished", finalColor != nullptr } };
	}
	status["ownership"] = { { "granted", ownershipGranted.load(std::memory_order_relaxed) },
		{ "coveredCasterChecks", coveredCasterChecks.load(std::memory_order_relaxed) },
		{ "missingCasterChecks", missingCasterChecks.load(std::memory_order_relaxed) } };
	status["trace"] = { { "lastOutcome", magic_enum::enum_name(shadows.LastOutcome()) }, { "lights", shadows.LastLightCount() },
		{ "movingOrigins", movingOriginCount.load(std::memory_order_relaxed) },
		{ "producedVisibilitySlices", shadows.LastVisibilityCount() } };
	status["composite"] = { { "lastShadowResult", magic_enum::enum_name(DX12Native::lastCompositeShadowResult.load(std::memory_order_relaxed)) } };
	return status;
}

void DX12NativeScene::RegisterUxActions()
{
	FEATURE_COMMAND("setMaskDebugView", "Developer-only native visibility preview. Params: enabled (bool).",
		[](Feature*, const json& args) {
			if (globals::state && globals::state->IsDeveloperMode())
				DX12Native::compositeShadowDebugView.store(args.value("enabled", false), std::memory_order_relaxed);
		});
	FEATURE_RENDER_QUERY("status", "Native shadow pipeline readiness, grid and published TLAS counts. Params: none.",
		[](const Feature* self, const json&) -> json { return static_cast<const DX12NativeScene*>(self)->GetStatus(); });
}
