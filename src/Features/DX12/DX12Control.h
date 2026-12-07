#pragma once

#include "Feature.h"

#include <atomic>

// Session-wide boot-selected DX12 rendering mode.
struct DX12Control final : Feature
{
	enum class RendererMode : int
	{
		Off = 0,
		RTShadows = 1,
		FullNative = 2
	};

	struct Settings
	{
		int Mode = static_cast<int>(RendererMode::RTShadows);
	};

	std::string GetName() override { return "DX12"; }
	std::string GetShortName() override { return "DX12"; }
	std::string_view GetCategory() const override { return FeatureCategories::kDX12; }
	bool IsCore() const override { return true; }
	// The boot-latched mode is the sole activation control.
	bool IsAlwaysEnabled() const override { return true; }
	bool SupportsVR() override { return false; }
	// Whether native work may be submitted this frame.
	bool IsActive() const { return loaded && bootActive.load(std::memory_order_acquire); }
	RendererMode GetBootMode() const { return bootMode.load(std::memory_order_acquire); }
	bool IsFullNative() const { return IsActive() && GetBootMode() == RendererMode::FullNative; }
	bool HasAnyPendingRestart() const override { return settings.Mode != static_cast<int>(GetBootMode()); }
	// Light producer ownership is latched at boot, including after a DX12 device failure.
	bool UsesNativeLLF() const { return nativeLLFOwnership.load(std::memory_order_acquire); }
	void DrawSettings() override;
	void LoadSettings(json& input) override;
	void SaveSettings(json& output) override;
	void RestoreDefaultSettings() override;
	void OnRuntimeDisabled() override;

private:
	std::atomic<RendererMode> bootMode{ RendererMode::Off };
	std::atomic<bool> bootActive{ false };
	bool bootCaptured = false;
	std::atomic<bool> nativeLLFOwnership{ false };
	void DrawModeSelector();
	void DrawSimpleSettings();
	Settings settings;
};
