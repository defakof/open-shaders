#include "DX12Control.h"
#include "NativeMemoryDiagnostics.h"
#include "DX12NativeScene.h"
#include "Features/NativeLLF/NativeLLF.h"
#include "Features/NativeCubemaps/NativeCubemaps.h"
#include "Features/NativeIBL/NativeIBL.h"
#include "Features/NativePBR/NativePBRFrameProducer.h"
#include "Features/ExtendedMaterials.h"
#include "DX12Resources.h"
#include "Features/NativePBR/NativeMaterialMetadata.h"
#include "Features/NativePBR/NativeTextureSubstitution.h"
#include "TruePBR.h"
#include "Features/LightLimitFix.h"
#include "Features/DynamicCubemaps.h"
#include "Features/IBL.h"
#include "Features/ScreenSpaceGI.h"
#include "Features/ScreenSpaceShadows.h"
#include "Features/SubsurfaceScattering.h"
#include "Globals.h"
#include "State.h"
#include "Utils/UI.h"

#include <algorithm>
#include <cmath>

std::array<Feature*, 4> DX12Control::NativeCounterparts()
{
	return { &globals::features::nativeLLF, &globals::features::nativeCubemaps,
		&globals::features::nativeIBL, &globals::features::nativePBR };
}

bool DX12Control::IsNativeCounterpart(const Feature* feature)
{
	const auto counterparts = NativeCounterparts();
	return std::ranges::find(counterparts, feature) != counterparts.end();
}

DX12::CounterpartKind DX12Control::ClassifyCounterpart(const Feature* feature)
{
	using Kind = DX12::CounterpartKind;
	if (IsNativeCounterpart(feature))
		return Kind::NativeProducer;
	if (feature == &globals::features::truePBR || feature == &globals::features::extendedMaterials)
		return Kind::LegacyMaterial;
	if (feature == &globals::features::lightLimitFix || feature == &globals::features::dynamicCubemaps ||
		feature == &globals::features::ibl || feature == &globals::features::screenSpaceGI ||
		feature == &globals::features::screenSpaceShadows || feature == &globals::features::subsurfaceScattering)
		return Kind::LegacyLighting;
	return Kind::Shared;
}

DX12::ExecutionRole DX12Control::GetExecutionRole(const Feature* feature) const
{
	return DX12::SelectExecutionRole(GetFeatureBackend(), ClassifyCounterpart(feature));
}

ID3D11ShaderResourceView* DX12Control::GetFallbackSkyRadiance(ID3D11ShaderResourceView* legacyView) const
{
	if (UsesLegacyReflectionCapture())
		return legacyView;
	return WantsMaterialPreparation() ? globals::features::nativeCubemaps.GetRasterSkyView() : nullptr;
}

json DX12Control::GetDiagnostics()
{
	using Role = DX12::ExecutionRole;
	const auto name = [](Role role) {
		switch (role) {
		case Role::NativeAuthority: return "native-authority";
		case Role::RasterFallback: return "raster-fallback";
		case Role::Dormant: return "dormant";
		default: return "baseline";
		}
	};
	json roles = json::object();
	for (auto* feature : NativeCounterparts()) {
		auto entry = json{ { "role", name(GetExecutionRole(feature)) }, { "loaded", feature->loaded } };
		if (feature->loaded && UsesExclusiveMaterials()) entry["producer"] = feature->GetDiagnostics();
		roles[feature->GetShortName()] = std::move(entry);
	}
	for (Feature* feature : std::array<Feature*, 8>{ &globals::features::extendedMaterials, &globals::features::lightLimitFix,
		&globals::features::dynamicCubemaps, &globals::features::ibl, &globals::features::truePBR,
		&globals::features::screenSpaceGI, &globals::features::screenSpaceShadows, &globals::features::subsurfaceScattering })
		roles[feature->GetShortName()] = { { "role", name(GetExecutionRole(feature)) }, { "loaded", feature->loaded } };
	for (const auto& [key, kind] : std::array{ std::pair{ "DeferredComposite", DX12::CounterpartKind::DeferredComposite },
		std::pair{ "NativeComposite", DX12::CounterpartKind::NativeComposite }, std::pair{ "RuntimeUpscaler", DX12::CounterpartKind::RuntimeUpscaler } })
		roles[key] = { { "role", name(DX12::SelectExecutionRole(GetFeatureBackend(), kind)) } };
	return { { "fullNativeSession", UsesExclusiveMaterials() }, { "active", IsActive() }, { "deviceLost", GraphicsBackend::NativeDeviceLost() },
		{ "backendInitializationFailed", backendInitializationFailed.load(std::memory_order_acquire) }, { "featureRoles", std::move(roles) } };
}

void DX12Control::InitializeFeatureBackend()
{
	if (authorityCaptured)
		return;
	authorityCaptured = true;
	const auto backend = DX12::SelectFeatureBackend(IsActive(), DX12::kDefaultControlMode, globals::game::isVR);
	if (backend != DX12::FeatureBackend::FullNative)
		return;

	// Latch authority before producer registration. A failed producer must never
	// reactivate legacy rendering or silently change the requested mode.
	featureBackend.store(backend, std::memory_order_release);
	// These features have no independent settings; their GPU resources remain lazy.
	const auto counterparts = NativeCounterparts();
	json unused = json::object();
	bool ready = true;
	for (auto* feature : counterparts) {
		try {
			feature->Load(unused);
		} catch (...) {
			feature->loaded = false;
			logger::error("[DX12] Full Native producer registration threw: {}", feature->GetShortName());
		}
		feature->installed = feature->loaded;
		ready = ready && feature->loaded;
	}
	if (!ready) {
		for (auto* feature : counterparts)
			feature->loaded = false;
		backendInitializationFailed.store(true, std::memory_order_release);
		logger::error("[DX12] Full Native core registration failed; native submission disabled, Full Native ownership retained. Restart required.");
	}

	// Boot settings were read by State::Load, but no feature execution hooks
	// have been installed yet. Apply the session role to every registered counterpart.
	GraphicsBackend::EnableNativeDeviceDiagnostics();
	for (auto* feature : Feature::GetFeatureList()) {
		if (GetExecutionRole(feature) == DX12::ExecutionRole::Dormant) {
			feature->loaded = false;
			logger::info("[DX12] {} dormant for Full Native session", feature->GetShortName());
		}
	}
	logger::info("[DX12] Full Native session ownership latched; legacy lighting producers dormant (native registration ready: {}).", ready);
}

void DX12Control::InstallMaterialBackendHooks()
{
	if (UsesExclusiveMaterials()) {
		NativePBR::InstallExclusiveMetadataHooks();
		logger::info("[Vol2Isolation] D01 disableSubstitution={} D02 disableUpscaling={} D03 disableFrameGeneration={} asyncMemory={}",
			DX12::MemoryDiagnostics::DisableSubstitution(), DX12::MemoryDiagnostics::DisableUpscaling(),
			DX12::MemoryDiagnostics::DisableFrameGeneration(), DX12::MemoryDiagnostics::Enabled());
		if (!DX12::MemoryDiagnostics::DisableSubstitution()) NativePBR::InstallNativeTextureSubstitution();
	}
}

void DX12Control::DrawSimpleSettings()
{
	if (IsFullNativeMode() && backendInitializationFailed.load(std::memory_order_acquire))
		ImGui::TextDisabled("Full Native initialization failed. Check OpenShaders.log and restart.");
	ImGui::Checkbox(T("menu.dx12.master.enable", "Enable native DX12 features (restart required)"), &settings.Enabled);
	if (settings.Enabled != bootActive.load(std::memory_order_acquire))
		ImGui::TextDisabled(T("menu.dx12.master.restart_boot_state", "A game restart is required; DX12 Resources retains its boot state until then."));
	if (!IsActive())
		return;

	ImGui::SeparatorText(T("menu.dx12.tab.native_scene", "Native Scene"));
	globals::features::dx12NativeScene.DrawSettings();
	if (UsesExclusiveMaterials()) {
		globals::features::nativePBR.DrawExtendedMaterialSettings();
		if (ImGui::Checkbox(T("menu.dx12.native_reflections", "Native ray-traced reflections"), &settings.NativeScreenSpaceReflections))
			nativeSSR.store(settings.NativeScreenSpaceReflections, std::memory_order_relaxed);
		if (ImGui::SliderFloat(T("menu.dx12.water_reflection_radius", "Water reflection emitter radius"), &settings.NativeWaterReflectionRadius, 0.0f, 1.0f, "%.3f"))
			waterReflectionRadius.store(settings.NativeWaterReflectionRadius, std::memory_order_relaxed);
		if (ImGui::SliderInt(T("menu.dx12.cubemap_capture_interval", "Cubemap capture interval (frames)"), &settings.NativeCubemapCaptureInterval, 1, 60))
			captureInterval.store(uint32_t(settings.NativeCubemapCaptureInterval), std::memory_order_relaxed);
	}
	ImGui::SeparatorText(T("menu.dx12.tab.resources", "Resources"));
	globals::features::dx12Resources.DrawSettings();
}

void DX12Control::DrawSettings()
{
	const bool developerMode = globals::state && globals::state->IsDeveloperMode();
	if (!Util::BeginPillTabBar("##DX12Tabs"))
		return;
	if (Util::BeginPillTabItem(T("menu.dx12.tab.resources", "Resources"))) {
		if (IsActive())
			globals::features::dx12Resources.DrawResourceStatus();
		else
			ImGui::TextDisabled("%s", T("menu.dx12.resources.inactive", "DX12 Resources is inactive."));
		Util::EndPillTabItem();
	}
	if (Util::BeginPillTabItem(T("menu.dx12.tab.settings", "Settings"))) {
		DrawSimpleSettings();
		Util::EndPillTabItem();
	}
	if (IsActive() && developerMode && Util::BeginPillTabItem(T("menu.dx12.tab.dev", "Dev"))) {
		globals::features::dx12Resources.DrawDevResourceStatus();
		globals::features::dx12NativeScene.DrawDevSettings();
		Util::EndPillTabItem();
	}
	Util::EndPillTabBar();
}

void DX12Control::MigrateLegacySettings(json& root) const
{
	NativePBR::FrameProducer::MigrateExtendedMaterialSettings(root);
	// Copy the old preference only when no independent native preference exists.
	// Do not rewrite or remove the baseline feature's settings.
	const auto legacy = root.find("Dynamic Cubemaps");
	if (legacy == root.end() || !legacy->is_object()) return;
	const auto value = legacy->find("EnabledSSR");
	if (value == legacy->end()) return;
	if (!root.contains("DX12")) root["DX12"] = json::object();
	auto& native = root["DX12"];
	if (!native.is_object() || native.contains("NativeScreenSpaceReflections")) return;
	if (value->is_boolean()) native["NativeScreenSpaceReflections"] = value->get<bool>();
	else if (value->is_number_integer()) native["NativeScreenSpaceReflections"] = *value != 0;
}

void DX12Control::LoadSettings(json& input)
{
	globals::features::nativePBR.LoadExtendedMaterialSettings(input.value("NativeExtendedMaterials", json::object()));
	const Settings defaults{};
	settings.Enabled = input.value("Enabled", defaults.Enabled);
	settings.NativeScreenSpaceReflections = input.value("NativeScreenSpaceReflections", defaults.NativeScreenSpaceReflections);
	const float radius = input.value("NativeWaterReflectionRadius", defaults.NativeWaterReflectionRadius);
	settings.NativeWaterReflectionRadius = std::isfinite(radius) ? std::clamp(radius, 0.0f, 1.0f) : defaults.NativeWaterReflectionRadius;
	settings.NativeCubemapCaptureInterval = std::clamp(input.value("NativeCubemapCaptureInterval", defaults.NativeCubemapCaptureInterval), 1, 60);
	captureInterval.store(uint32_t(settings.NativeCubemapCaptureInterval), std::memory_order_relaxed);
	waterReflectionRadius.store(settings.NativeWaterReflectionRadius, std::memory_order_relaxed);
	nativeSSR.store(settings.NativeScreenSpaceReflections, std::memory_order_relaxed);
	if (!bootCaptured) {
		bootActive.store(settings.Enabled, std::memory_order_release);
		bootCaptured = true;
	}
}

void DX12Control::SaveSettings(json& output)
{
	output = { { "Enabled", settings.Enabled }, { "Mode", static_cast<int>(DX12::kDefaultControlMode) },
		{ "NativeScreenSpaceReflections", settings.NativeScreenSpaceReflections },
		{ "NativeWaterReflectionRadius", settings.NativeWaterReflectionRadius },
		{ "NativeCubemapCaptureInterval", settings.NativeCubemapCaptureInterval },
		{ "NativeExtendedMaterials", globals::features::nativePBR.SaveExtendedMaterialSettings() } };
}

void DX12Control::RestoreDefaultSettings()
{
	globals::features::nativePBR.LoadExtendedMaterialSettings(json::object());
	settings = {};
	captureInterval.store(uint32_t(settings.NativeCubemapCaptureInterval), std::memory_order_relaxed);
	waterReflectionRadius.store(settings.NativeWaterReflectionRadius, std::memory_order_relaxed);
	nativeSSR.store(settings.NativeScreenSpaceReflections, std::memory_order_relaxed);
	if (!bootCaptured) {
		bootActive.store(settings.Enabled, std::memory_order_release);
		bootCaptured = true;
	}
}

void DX12Control::OnRuntimeDisabled()
{
	if (!bootActive.exchange(false, std::memory_order_acq_rel))
		return;
	globals::features::dx12NativeScene.OnRuntimeDisabled();
	globals::features::dx12Resources.OnRuntimeDisabled();
	if (UsesExclusiveMaterials()) {
		for (auto* feature : NativeCounterparts())
			feature->loaded = false;
	}
}

