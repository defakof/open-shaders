#pragma once

#include "NativeTextureSubstitutionPolicy.h"
#include "RE/N/NiSourceTexture.h"

struct ID3D12Device;

namespace RE { class BSShaderMaterial; class BSLightingShaderMaterialBase; class BSTextureSet; class BSShaderProperty; }

namespace NativePBR
{
    // Full Native session hooks only. The original source cache is never
    // relabeled: dummy objects use separate engine cache keys.
    void InstallNativeTextureSubstitution();
    bool IsProtectedTextureProperty(RE::BSShaderProperty& property);
    void MarkProtectedTextureProperty(RE::BSShaderProperty& property);
    void PreserveProtectedMaterialTextures(RE::BSShaderMaterial& material);
    class ProtectedTextureLoadScope
    {
        bool enabled;
    public:
        explicit ProtectedTextureLoadScope(bool protect) noexcept;
        ~ProtectedTextureLoadScope();
        ProtectedTextureLoadScope(const ProtectedTextureLoadScope&)=delete;
        ProtectedTextureLoadScope& operator=(const ProtectedTextureLoadScope&)=delete;
    };
    void SubstituteLoadedMaterial(RE::BSShaderMaterial& material);
    bool SubstituteTerrainTexture(RE::BSTextureSet* set,uint32_t slot,RE::NiSourceTexturePtr& out);
    std::string OriginalMaterialTexturePath(const RE::BSLightingShaderMaterialBase& material,
        const RE::NiSourceTexturePtr& field,uint32_t authoredSlot=DummyTextures::kNoSlot);
    void PumpNativeTextureSubstitution(ID3D12Device* device);
    json NativeTextureSubstitutionStatus();
}
