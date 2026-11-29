#pragma once

#include "Materials/PBRRecordData.h"

namespace NativePBR
{
	struct MaterialCatalogSnapshot
	{
		std::unordered_map<std::string, PBRRecords::TextureSetData> textureSets;
		std::unordered_map<std::string, PBRRecords::MaterialObjectData> materialObjects;
		struct IceMapping
		{
			uint32_t profile = 0;
			bool retireOpaqueAppearance = false;
			bool operator==(const IceMapping&) const = default;
		};
		std::unordered_map<std::string, IceMapping> iceProfiles;
		size_t rejectedTextureSets = 0;
		size_t rejectedMaterialObjects = 0;

		/** @brief Return a recipe while the caller retains this immutable snapshot. */
		const PBRRecords::TextureSetData* FindTextureSet(std::string_view a_editorId) const;
		/** @brief Resolve a Skyrim texture set using the shared form editor-ID hooks. */
		const PBRRecords::TextureSetData* FindTextureSet(const RE::TESForm* a_form) const;
		/** @brief Explicit native-only classification, 0 when no exact TXST mapping exists. */
		uint32_t FindIceProfile(std::string_view a_editorId) const;
		bool RetiresOpaqueIceAppearance(std::string_view a_editorId) const;
		/** @brief Return a MATO recipe while the caller retains this immutable snapshot. */
		const PBRRecords::MaterialObjectData* FindMaterialObject(std::string_view a_editorId) const;
		/** @brief Resolve a Skyrim MATO using the shared form editor-ID hooks. */
		const PBRRecords::MaterialObjectData* FindMaterialObject(const RE::TESForm* a_form) const;
	};

	class MaterialCatalog
	{
	public:
		/** @brief Read legacy-compatible PBR asset configs into NativePBR-owned storage. */
		void Load(bool a_verbose = false);
		/** @brief Session-wide NativePBR catalog shared by native consumers. */
		static MaterialCatalog& Shared();
		/** @brief Obtain the current immutable material-source catalog. */
		std::shared_ptr<const MaterialCatalogSnapshot> GetSnapshot() const;

	private:
		std::atomic<std::shared_ptr<const MaterialCatalogSnapshot>> published;
	};
}
