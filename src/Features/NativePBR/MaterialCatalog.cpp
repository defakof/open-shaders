#include "MaterialCatalog.h"

#include "Materials/PBRRecordConfig.h"
#include "Utils/StringUtils.h"

const PBRRecords::TextureSetData* NativePBR::MaterialCatalogSnapshot::FindTextureSet(std::string_view a_editorId) const
{
	auto it = textureSets.find(Util::ToLowerAscii(a_editorId));
	return it == textureSets.end() ? nullptr : &it->second;
}

const PBRRecords::TextureSetData* NativePBR::MaterialCatalogSnapshot::FindTextureSet(const RE::TESForm* a_form) const
{
	const char* editorId = a_form ? a_form->GetFormEditorID() : nullptr;
	return editorId ? FindTextureSet(editorId) : nullptr;
}

const PBRRecords::MaterialObjectData* NativePBR::MaterialCatalogSnapshot::FindMaterialObject(std::string_view a_editorId) const
{
	auto it = materialObjects.find(Util::ToLowerAscii(a_editorId));
	return it == materialObjects.end() ? nullptr : &it->second;
}

const PBRRecords::MaterialObjectData* NativePBR::MaterialCatalogSnapshot::FindMaterialObject(const RE::TESForm* a_form) const
{
	const char* editorId = a_form ? a_form->GetFormEditorID() : nullptr;
	return editorId ? FindMaterialObject(editorId) : nullptr;
}

uint32_t NativePBR::MaterialCatalogSnapshot::FindIceProfile(std::string_view a_editorId) const
{
	auto it = iceProfiles.find(Util::ToLowerAscii(a_editorId));
	return it == iceProfiles.end() ? 0u : it->second.profile;
}

bool NativePBR::MaterialCatalogSnapshot::RetiresOpaqueIceAppearance(std::string_view a_editorId) const
{
	auto it = iceProfiles.find(Util::ToLowerAscii(a_editorId));
	return it != iceProfiles.end() && it->second.profile >= 2u && it->second.retireOpaqueAppearance;
}

void NativePBR::MaterialCatalog::Load(bool a_verbose)
{
	auto catalog = std::make_shared<MaterialCatalogSnapshot>();
	PBRRecords::ReadConfigs("Data\\PBRTextureSets", [catalog](const std::string& a_editorId, const json& a_config) {
		try {
			catalog->textureSets.insert_or_assign(Util::ToLowerAscii(a_editorId), a_config.get<PBRRecords::TextureSetData>());
			return true;
		} catch (const std::exception& e) {
			++catalog->rejectedTextureSets;
			logger::warn("[NativePBR] texture set {} rejected: {}", a_editorId, e.what());
			return false;
		}
	}, a_verbose, "NativePBR");

	PBRRecords::ReadConfigs("Data\\PBRMaterialObjects", [catalog](const std::string& a_editorId, const json& a_config) {
		try {
			catalog->materialObjects.insert_or_assign(Util::ToLowerAscii(a_editorId), a_config.get<PBRRecords::MaterialObjectData>());
			return true;
		} catch (const std::exception& e) {
			++catalog->rejectedMaterialObjects;
			logger::warn("[NativePBR] material object {} rejected: {}", a_editorId, e.what());
			return false;
		}
	}, a_verbose, "NativePBR");

	// A native-only catalog: adding a classification must never turn a
	// vanilla texture set into a TruePBR recipe or alter DX12-off loading.
	PBRRecords::ReadConfigs("Data\\NativePBRIceMaterials", [catalog](const std::string& a_editorId, const json& a_config) {
		try {
			const auto profile = a_config.at("profile").get<std::string>();
			uint32_t value = 0;
			if (profile == "non-ice") value = 1u;
			else if (profile == "clear") value = 2u;
			else if (profile == "glacial") value = 3u;
			else if (profile == "frosted") value = 4u;
			else if (profile == "fractured") value = 5u;
			if (!value || a_editorId.empty()) {
				logger::warn("[NativePBR] invalid explicit ice classification {}", a_editorId);
				return false;
			}
			const MaterialCatalogSnapshot::IceMapping mapping{ value,
				value >= 2u && a_config.value("retireOpaqueAppearance", false) };
			const auto [it, inserted] = catalog->iceProfiles.try_emplace(Util::ToLowerAscii(a_editorId), mapping);
			// Conflicts are unknown, not last-writer wins.
			if (!inserted && it->second != mapping) {
				it->second = {};
				logger::warn("[NativePBR] conflicting ice classifications for {}", a_editorId);
				return false;
			}
			return true;
		} catch (const std::exception& e) {
			logger::warn("[NativePBR] ice classification {} rejected: {}", a_editorId, e.what());
			return false;
		}
	}, a_verbose, "NativePBR");

	published.store(std::move(catalog), std::memory_order_release);
}

std::shared_ptr<const NativePBR::MaterialCatalogSnapshot> NativePBR::MaterialCatalog::GetSnapshot() const
{
	return published.load(std::memory_order_acquire);
}

NativePBR::MaterialCatalog& NativePBR::MaterialCatalog::Shared()
{
	static MaterialCatalog catalog;
	return catalog;
}
