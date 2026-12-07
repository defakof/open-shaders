#include "DX12Control.h"
#include "DX12NativeScene.h"
#include "DX12Resources.h"
#include "DX12TaskScheduler.h"
#include "../NativeLLF/NativeLLF.h"
#include "Globals.h"
#include "State.h"
#include "Utils/UI.h"

void DX12Control::DrawModeSelector()
{
	const char* modes[] = {
		T("menu.dx12.mode.off", "Off"),
		T("menu.dx12.mode.rt_shadows", "RT Shadows"),
		T("menu.dx12.mode.full_native", "Full Native")
	};
	if (ImGui::BeginCombo(T("menu.dx12.mode.selector", "Mode (restart required)"), modes[settings.Mode])) {
		for (int i = 0; i < IM_ARRAYSIZE(modes); ++i) {
			const bool selected = settings.Mode == i;
			if (ImGui::Selectable(modes[i], selected))
				settings.Mode = i;
			if (i == static_cast<int>(RendererMode::RTShadows) && ImGui::IsItemHovered())
				ImGui::SetTooltip("%s", T("menu.dx12.master.enable", "Enable native DX12 features (restart required)"));
			if (selected)
				ImGui::SetItemDefaultFocus();
		}
		ImGui::EndCombo();
	}
	if (HasAnyPendingRestart())
		ImGui::TextDisabled("%s", T("menu.dx12.master.restart_boot_state", "A game restart is required; DX12 Resources retains its boot state until then."));
	ImGui::Separator();
}

void DX12Control::DrawSimpleSettings()
{
	if (!IsActive())
		return;

	ImGui::SeparatorText(T("menu.dx12.tab.native_scene", "Native Scene"));
	globals::features::dx12NativeScene.DrawSettings();
}

void DX12Control::DrawSettings()
{
	DrawModeSelector();
	const bool developerMode = globals::state && globals::state->IsDeveloperMode();
	if (!Util::BeginPillTabBar("##DX12Tabs"))
		return;
	if (Util::BeginPillTabItem(T("menu.dx12.tab.stats", "Stats"))) {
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
		ImGui::SeparatorText(T("menu.dx12.tab.resources", "Resources"));
		globals::features::dx12Resources.DrawSettings();
		globals::features::dx12Resources.DrawDevResourceStatus();
		globals::features::dx12NativeScene.DrawDevSettings();
		Util::EndPillTabItem();
	}
	Util::EndPillTabBar();
}

void DX12Control::LoadSettings(json& input)
{
	const auto mode = input.find("Mode");
	if (mode != input.end() && mode->is_number_integer() && *mode >= static_cast<int>(RendererMode::Off) && *mode <= static_cast<int>(RendererMode::FullNative))
		settings.Mode = mode->get<int>();
	else
		settings.Mode = static_cast<int>(input.value("Enabled", true) ? RendererMode::RTShadows : RendererMode::Off);
	if (!bootCaptured) {
		const auto selected = static_cast<RendererMode>(settings.Mode);
		const bool enabled = selected != RendererMode::Off;
		bootMode.store(selected, std::memory_order_release);
		nativeLLFOwnership.store(enabled && !globals::game::isVR, std::memory_order_release);
		bootActive.store(enabled, std::memory_order_release);
		bootCaptured = true;
	}
}

void DX12Control::SaveSettings(json& output)
{
	output = { { "Mode", settings.Mode }, { "Enabled", settings.Mode != static_cast<int>(RendererMode::Off) } };
}

void DX12Control::RestoreDefaultSettings()
{
	json defaults = json::object();
	LoadSettings(defaults);
}

void DX12Control::OnRuntimeDisabled()
{
	if (!bootActive.exchange(false, std::memory_order_acq_rel))
		return;
	NativeLLF::Get().Reset();
	globals::features::dx12NativeScene.OnRuntimeDisabled();
	globals::features::dx12Resources.OnRuntimeDisabled();
	DX12::ShutdownTaskScheduler();
}
