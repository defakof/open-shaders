#pragma once

#include "NativeTextureSubstitutionPolicy.h"
#include "RE/N/NiSourceTexture.h"

namespace RE { class BSShaderMaterial; class BSLightingShaderMaterialBase; class BSTextureSet; }

namespace NativePBR
{
    // Full Native session hooks only. The original source cache is never
    // relabeled: dummy objects use separate engine cache keys.
    void InstallNativeTextureSubstitution();
    void SubstituteLoadedMaterial(RE::BSShaderMaterial& material);
    bool SubstituteTerrainTexture(RE::BSTextureSet* set,uint32_t slot,RE::NiSourceTexturePtr& out);
    std::string OriginalMaterialTexturePath(const RE::BSLightingShaderMaterialBase& material,
        const RE::NiSourceTexturePtr& field,uint32_t authoredSlot=DummyTextures::kNoSlot);
    void PumpNativeTextureSubstitution(ID3D12Device* device);
    json NativeTextureSubstitutionStatus();
}
