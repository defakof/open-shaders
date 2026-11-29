#pragma once

#include <array>
#include <cstdint>
#include <optional>
#include <memory>
#include <string>

namespace NativePBR
{
	/** @brief Installs native-only metadata hooks before the engine loads forms/NIFs. */
	void InstallExclusiveMetadataHooks();
	/** @brief Preserve original NIF flags without altering legacy material rendering. */
	void PreserveAuthoredFlags(RE::BSLightingShaderProperty& property);
	std::optional<uint64_t> ReadAuthoredFlags(const RE::BSLightingShaderProperty& property);
	/** @brief Bounded TXST conversion provenance, verified against current texture paths. */
	void RememberTextureSet(RE::BGSTextureSet* record, RE::BSTextureSet* converted);
	std::string ResolveTextureSet(RE::BSTextureSet* textures);
	struct TextureProvenanceUsage
	{
		size_t retainedReferences = 0;
		uint64_t accountedBytes = 0, retired = 0;
	};
	/** @brief Reports owned metadata and retained conversion object storage. */
	TextureProvenanceUsage GetTextureProvenanceUsage();
	// Engine-thread acquisition; returned data is immutable and contains no
	// engine pointers. Exact live paths and TXST provenance revision are checked
	// before reuse, including in-place texture-set changes.
	struct TextureSetSnapshot
	{
		std::array<std::string, 8> paths;
		std::string editorId;
		uint32_t formID = 0, localFormID = 0;
		std::string plugin;
		uint64_t metadataRevision = 0;
		bool oversized = false;
		// Verified converted TXST provenance only; zero denotes unavailable.
		// Does not certify live paths, texture content or material properties.
		uint64_t provenanceIdentity = 0, provenanceRevision = 0;
	};
	std::shared_ptr<const TextureSetSnapshot> CaptureTextureSetSnapshot(RE::BSTextureSet* textures);
	struct GrassMaterialSource
	{
		uint64_t flags=0;
		TextureSetSnapshot textures;
		std::optional<std::array<float,4>> thin;
		std::optional<std::array<float,2>> fuzz;
	};
	void PreserveGrassMaterialSource(const RE::BSLightingShaderProperty* source, RE::BSLightingShaderProperty* grass);
	bool HasGrassMaterialSource(const RE::BSShaderProperty& property);
	std::optional<GrassMaterialSource> ReadGrassMaterialSource(const RE::BSShaderProperty& property);
	void ReadNifParameters(const RE::BSLightingShaderProperty& property,
		std::optional<std::array<float, 4>>& thin, std::optional<std::array<float, 2>>& fuzz);
}
