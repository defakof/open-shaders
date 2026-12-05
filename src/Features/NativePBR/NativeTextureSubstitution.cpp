#include "NativeTextureSubstitution.h"
#include "NativeMaterialEvaluation.h"
#include "Features/DX12/DX12Control.h"
#include "Features/DX12/DX12TaskScheduler.h"
#include "Globals.h"
#include "Hooks.h"
#include "Util.h"
#include "Utils/D3D.h"

#include "RE/B/BSShaderManager.h"
#include "RE/B/BSLightingShaderProperty.h"
#include "RE/B/BSGrassShaderProperty.h"
#include "RE/N/NiIntegersExtraData.h"
#include "RE/N/NiStream.h"
#include "RE/B/BSTextureSet.h"
#include "RE/B/BSShaderTextureSet.h"
#include "RE/B/BGSTextureSet.h"
#include "RE/B/BSLightingShaderMaterial.h"
#include "RE/B/BSLightingShaderMaterialEnvmap.h"
#include "RE/B/BSLightingShaderMaterialEye.h"
#include "RE/B/BSLightingShaderMaterialGlowmap.h"
#include "RE/B/BSLightingShaderMaterialParallax.h"
#include "RE/B/BSLightingShaderMaterialParallaxOcc.h"
#include "RE/B/BSLightingShaderMaterialFacegen.h"
#include "RE/B/BSLightingShaderMaterialFacegenTint.h"
#include "RE/B/BSLightingShaderMaterialHairTint.h"
#include "RE/B/BSLightingShaderMaterialLandscape.h"
#include "RE/B/BSLightingShaderMaterialLODLandscape.h"
#include "RE/B/BSLightingShaderMaterialSnow.h"
#include "RE/B/BSLightingShaderMaterialMultiLayerParallax.h"
#include "RE/B/BSWaterShaderMaterial.h"
#include "RE/B/BSWaterShaderProperty.h"
#include "RE/T/TESWaterForm.h"
#include "RE/T/TESLandTexture.h"
#include "RE/B/BSTSmartPointer.h"

#include <atomic>
#include <array>
#include <vector>
#include <chrono>
#include <deque>
#include <mutex>
#include <type_traits>
#include <unordered_map>
#include <unordered_set>

namespace NativePBR
{
    namespace
    {
        using namespace DummyTextures;
        using Feature=RE::BSShaderMaterial::Feature;
        using Clock=std::chrono::steady_clock;
        using Material=RE::BSLightingShaderMaterialBase;
        using Pointer=RE::NiSourceTexturePtr;
        using Eval=DX12Native::NativeMaterialEvaluation;

        // Read the pinned CommonLib intrusive counter without modifying ownership.
        struct MaterialRefCountAccess : RE::BSIntrusiveRefCounted {
            static uint32_t Read(RE::BSIntrusiveRefCounted& material) noexcept
            {
                constexpr auto member=&MaterialRefCountAccess::_refCount;
                SKSE::stl::atomic_ref count{material.*member};
                return count.load(std::memory_order_acquire);
            }
        };

        constexpr size_t kMaxAliasMaterials=32768, kMaxPendingAssets=32768;
        struct Alias { std::string path; const RE::NiSourceTexture* dummy=nullptr; };
        struct MaterialAliases {
            RE::BSTSmartPointer<RE::BSShaderMaterial> owner;
            std::unordered_map<uintptr_t,Alias> fields;
            Clock::time_point touched=Clock::now();
            bool protectedConsumer=false;
        };
        struct PendingAsset { std::string path; bool cube=false; };
        struct Registry {
            std::mutex mutex, dummyMutex;
            std::array<Pointer,4> dummies;
            std::unordered_map<const Material*,MaterialAliases> aliases;
            std::deque<PendingAsset> pending;
            std::unordered_set<std::string> pendingKeys, admittedKeys;
            Clock::time_point lastTrim{};
            std::atomic<bool> pumpScheduled{false};
            std::atomic<uint64_t> preLoad{0},lateSwap{0},water{0},protectedRequests{0},dummyFailures{0},
                unresolved{0},queued{0},deferred{0},nativeAdmitted{0},protectedMaterials{0},protectedRestored{0},protectedRestoreFailures{0};
        };
        // Engine-owned smart pointers must not be destroyed by DLL static
        // teardown after the game memory manager has stopped.
        Registry& State() { static auto* registry=new Registry; return *registry; }

        thread_local uint32_t protectedLoadDepth=0;
        constexpr const char* kProtectedProperty="OS.NativePBR.ProtectedTextureConsumer.v1";

        bool Active()
        {
            return !globals::game::isVR && globals::features::dx12Control.WantsMaterialPreparation();
        }

        bool ValidSet(RE::BSTextureSet* set)
        {
            const auto* expected=REL::Relocation<const RE::NiRTTI*>{RE::BSTextureSet::Ni_RTTI}.get();
            return set && expected && set->GetRTTI() && set->GetRTTI()->IsKindOf(expected);
        }

        std::string Authored(RE::BSTextureSet* set,uint32_t slot)
        {
            if(slot>=8 || !ValidSet(set)) return {};
            const auto* path=set->GetTexturePath(static_cast<RE::BSTextureSet::Texture>(slot));
            return path?Canonical(path):std::string{};
        }

        bool CubeSlot(Feature feature,uint32_t slot)
        {
            return slot==5 && (feature==Feature::kEnvironmentMap || feature==Feature::kEye ||
                feature==Feature::kMultilayerParallax);
        }

        bool LooksCube(std::string_view path)
        {
            return path.find("/cubemaps/")!=std::string_view::npos ||
                path.find("/cubemap/")!=std::string_view::npos;
        }

        // All fields here come from declared CommonLib types, never guessed
        // offsets. Offsets in aliases are derived from these actual members.
        template<class M,class F>
        void VisitFields(M& material,F&& visit)
        {
            visit(material.diffuseTexture,0u,false);
            visit(material.normalTexture,1u,false);
            visit(material.rimSoftLightingTexture,2u,false);
            visit(material.specularBackLightingTexture,7u,false);
            switch(material.GetFeature()) {
            case Feature::kEnvironmentMap: {
                auto& m=static_cast<RE::BSLightingShaderMaterialEnvmap&>(material);
                visit(m.envTexture,5u,true); visit(m.envMaskTexture,2u,false); break;
            }
            case Feature::kEye: {
                auto& m=static_cast<RE::BSLightingShaderMaterialEye&>(material);
                visit(m.envTexture,5u,true); visit(m.envMaskTexture,2u,false); break;
            }
            case Feature::kGlowMap:
                visit(static_cast<RE::BSLightingShaderMaterialGlowmap&>(material).glowTexture,3u,false); break;
            case Feature::kParallax:
                visit(static_cast<RE::BSLightingShaderMaterialParallax&>(material).heightTexture,4u,false); break;
            case Feature::kParallaxOcc:
                visit(static_cast<RE::BSLightingShaderMaterialParallaxOcc&>(material).heightTexture,4u,false); break;
            case Feature::kMultilayerParallax: {
                auto& m=static_cast<RE::BSLightingShaderMaterialMultiLayerParallax&>(material);
                visit(m.layerTexture,6u,false); visit(m.envTexture,5u,true); visit(m.envMaskTexture,2u,false); break;
            }
            case Feature::kFaceGen: {
                auto& m=static_cast<RE::BSLightingShaderMaterialFacegen&>(material);
                visit(m.tintTexture,kNoSlot,false); visit(m.detailTexture,kNoSlot,false);
                visit(m.subsurfaceTexture,kNoSlot,false); break;
            }
            case Feature::kMultiTexLand:
            case Feature::kMultiTexLandLODBlend: {
                auto& m=static_cast<RE::BSLightingShaderMaterialLandscape&>(material);
                for(auto& field:m.landscapeDiffuseTexture) visit(field,kNoSlot,false);
                for(auto& field:m.landscapeNormalTexture) visit(field,kUnmappedNormalSlot,false);
                visit(m.terrainOverlayTexture,kNoSlot,false); visit(m.terrainNoiseTexture,kNoSlot,false); break;
            }
            case Feature::kLODLand:
            case Feature::kLODLandNoise: {
                auto& m=static_cast<RE::BSLightingShaderMaterialLODLandscape&>(material);
                visit(m.parentDiffuseTexture,kNoSlot,false); visit(m.parentNormalTexture,kUnmappedNormalSlot,false);
                visit(m.landscapeNoiseTexture,kNoSlot,false); break;
            }
            default: break;
            }
        }

        uintptr_t FieldOffset(const Material& material,const void* field)
        {
            return reinterpret_cast<uintptr_t>(field)-reinterpret_cast<uintptr_t>(&material);
        }

        bool IsProtectedMaterial(const Material& material)
        {
            auto& registry=State();
            std::scoped_lock lock(registry.mutex);
            const auto found=registry.aliases.find(&material);
            return found!=registry.aliases.end() && found->second.protectedConsumer;
        }

        bool MarkMaterialProtected(Material& material,bool allowUnattached=false)
        {
            if(!allowUnattached && !MaterialRefCountAccess::Read(material)) return false;
            auto& registry=State();
            std::scoped_lock lock(registry.mutex);
            auto it=registry.aliases.find(&material);
            if(it==registry.aliases.end()) {
                if(registry.aliases.size()>=kMaxAliasMaterials) return false;
                MaterialAliases item;
                item.owner=RE::BSTSmartPointer<RE::BSShaderMaterial>(&material);
                it=registry.aliases.emplace(&material,std::move(item)).first;
            }
            if(!it->second.protectedConsumer) {
                it->second.protectedConsumer=true;
                ++registry.protectedMaterials;
            }
            it->second.touched=Clock::now();
            return true;
        }

        bool RememberAlias(Material& material,const void* field,std::string_view path,
            const RE::NiSourceTexture* dummy,bool allowUnattached=false)
        {
            // No raw-address-only identity: retain the actual material until
            // all live engine references are gone, then trim on the owner thread.
            if(!allowUnattached && !MaterialRefCountAccess::Read(material)) return false;
            auto& registry=State();
            std::scoped_lock lock(registry.mutex);
            auto it=registry.aliases.find(&material);
            if(it==registry.aliases.end()) {
                if(registry.aliases.size()>=kMaxAliasMaterials) return false;
                MaterialAliases item;
                item.owner=RE::BSTSmartPointer<RE::BSShaderMaterial>(&material);
                it=registry.aliases.emplace(&material,std::move(item)).first;
            }
            it->second.touched=Clock::now();
            it->second.fields.insert_or_assign(FieldOffset(material,field),Alias{std::string(path),dummy});
            return true;
        }

        void ForgetAlias(Material& material,const void* field)
        {
            auto& registry=State();
            std::scoped_lock lock(registry.mutex);
            if(auto item=registry.aliases.find(&material);item!=registry.aliases.end()) {
                item->second.fields.erase(FieldOffset(material,field));
                item->second.touched=Clock::now();
            }
        }

        bool RecordDestination(Material* material,const void* destination,std::string_view path,
            const RE::NiSourceTexture* dummy,uint32_t authoredSlot)
        {
            if(!material) return true;
            bool matched=false, safe=true;
            VisitFields(*material,[&](auto& field,uint32_t expected,bool) {
                if(static_cast<const void*>(&field)!=destination) return;
                matched=true;
                // The normal case is recoverable from the unchanged TXST.
                // Do not retain a material (and change its refcount) merely
                // to remember an identity the engine already owns.
                if(expected==authoredSlot && expected<8) ForgetAlias(*material,destination);
                else safe=RememberAlias(*material,destination,path,dummy);
            });
            // The engine may first load into a local smart pointer. Only a
            // verified TXST path is eligible for that case.
            return matched?safe:authoredSlot<8;
        }

        void CopyAliases(Material& destination,const Material& source)
        {
            if(&destination==&source || destination.GetFeature()!=source.GetFeature()) return;
            std::unordered_map<uintptr_t,Alias> copied;
            bool protectedSource=false;
            {
                auto& registry=State();
                std::scoped_lock lock(registry.mutex);
                if(auto found=registry.aliases.find(&source);found!=registry.aliases.end()) {
                    copied=found->second.fields;
                    protectedSource=found->second.protectedConsumer;
                }
                if(auto old=registry.aliases.find(&destination);old!=registry.aliases.end()) {
                    old->second.fields.clear();
                    old->second.touched=Clock::now();
                }
            }
            if(protectedSource) (void)MarkMaterialProtected(destination,true);
            VisitFields(destination,[&](auto& field,uint32_t,bool) {
                const auto found=copied.find(FieldOffset(destination,&field));
                if(found!=copied.end() && field.get()==found->second.dummy)
                    (void)RememberAlias(destination,&field,found->second.path,found->second.dummy,true);
            });
        }

        void QueueOriginal(Use use,Kind kind,const std::string& path)
        {
            if(!RequestOriginal(use,kind)) return;
            auto& registry=State();
            const auto key=path+(kind==Kind::Cube?"|cube":"|2d");
            std::scoped_lock lock(registry.mutex);
            if(registry.pendingKeys.contains(key) || registry.admittedKeys.contains(key)) return;
            if(registry.pending.size()>=kMaxPendingAssets) {++registry.deferred;return;}
            registry.pendingKeys.insert(key);
            registry.pending.push_back({path,kind==Kind::Cube});
            ++registry.queued;
        }

        struct LoadContext
        {
            Use use=Use::Protected;
            Material* material=nullptr;
            RE::BSTextureSet* set=nullptr;
            RE::TESWaterForm* waterForm=nullptr;
        };
        thread_local const LoadContext* currentContext=nullptr;
        struct Scope {
            LoadContext context;
            const LoadContext* previous;
            explicit Scope(LoadContext value):context(value),previous(currentContext){currentContext=&context;}
            ~Scope(){currentContext=previous;}
        };

        struct NativeDummyTextureRequest {
            static void thunk(const char* path,bool demand,RE::NiPointer<RE::NiTexture>& out,bool isHeightMap);
            static inline REL::Relocation<decltype(thunk)> func;
        };

        Pointer Dummy(Kind kind)
        {
            if(kind==Kind::None || !Asset(kind)) return {};
            auto& registry=State();
            const auto index=size_t(kind)-1;
            {
                std::scoped_lock lock(registry.dummyMutex);
                if(registry.dummies[index]) return registry.dummies[index];
            }
            RE::NiPointer<RE::NiTexture> texture;
            // Direct trampoline: never recursively redirect the dummy request.
            NativeDummyTextureRequest::func(Asset(kind),true,texture,false);
            auto* source=texture?netimmerse_cast<RE::NiSourceTexture*>(texture.get()):nullptr;
            if(!source || !source->name.c_str() || Canonical(source->name.c_str())!=Canonical(Asset(kind)) ||
                !source->rendererTexture || !source->rendererTexture->resourceView) {
                ++State().dummyFailures;return {};
            }
            auto* srv=Util::AsReal(source->rendererTexture->resourceView);
            D3D11_SHADER_RESOURCE_VIEW_DESC view{};
            srv->GetDesc(&view);
            const auto expected=kind==Kind::Cube?D3D11_SRV_DIMENSION_TEXTURECUBE:D3D11_SRV_DIMENSION_TEXTURE2D;
            winrt::com_ptr<ID3D11Resource> resource;
            srv->GetResource(resource.put());
            winrt::com_ptr<ID3D11Texture2D> texture2D;
            if(view.ViewDimension!=expected || !resource ||
                FAILED(resource->QueryInterface(IID_PPV_ARGS(texture2D.put())))) {++State().dummyFailures;return {};}
            D3D11_TEXTURE2D_DESC desc{};
            texture2D->GetDesc(&desc);
            if(desc.Width!=1 || desc.Height!=1 || desc.MipLevels!=1 ||
                desc.ArraySize!=(kind==Kind::Cube?6u:1u)) {++State().dummyFailures;return {};}
            {
                std::scoped_lock lock(registry.dummyMutex);
                if(!registry.dummies[index]) registry.dummies[index]=Pointer(source);
                return registry.dummies[index];
            }
        }

        void CommittedSwap(Use use,Kind kind,const std::string& path,bool late)
        {
            if(late) ++State().lateSwap; else ++State().preLoad;
            if(use==Use::Water) ++State().water;
            // The dummy has already replaced the engine reference. Native
            // original loading is admitted only afterwards from this hook.
            try {QueueOriginal(use,kind,path);} catch (...) {++State().deferred;}
        }

        bool ReplaceTextureSet(RE::BSTextureSet* set,uint32_t slot,Pointer& out,Material* material)
        {
            const auto path=Authored(set,slot);
            const auto feature=material?material->GetFeature():Feature::kDefault;
            const auto kind=Select(Use::Lighting,path,slot,CubeSlot(feature,slot)||LooksCube(path));
            if(kind==Kind::None) {if(!path.empty())++State().protectedRequests;return false;}
            auto dummy=Dummy(kind);
            if(!dummy) return false;
            if(!RecordDestination(material,&out,path,dummy.get(),slot)) {++State().unresolved;return false;}
            out=std::move(dummy);
            CommittedSwap(Use::Lighting,kind,path,false);
            return true;
        }

        template<class T>
        struct SetTexture {
            static void thunk(RE::BSTextureSet* set,RE::BSTextureSet::Texture slot,Pointer& out)
            {
                try {
                    const auto* context=currentContext;
                    if(Active() && !protectedLoadDepth && context && context->use==Use::Lighting &&
                        (set==context->set || (context->material && set==context->material->textureSet.get())) &&
                        ReplaceTextureSet(set,uint32_t(slot),out,context->material)) return;
                } catch (...) {++State().dummyFailures;}
                func(set,slot,out);
            }
            static inline REL::Relocation<decltype(thunk)> func;
        };

        void NativeDummyTextureRequest::thunk(const char* path,bool demand,RE::NiPointer<RE::NiTexture>& out,bool isHeightMap)
        {
            try {
                const auto* context=currentContext;
                if(Active() && !protectedLoadDepth && context && context->use!=Use::Protected && path) {
                    const auto canonical=Canonical(path);
                    uint32_t slot=kNoSlot;
                    bool allowed=context->use==Use::Water;
                    bool cube=LooksCube(canonical);
                    if(context->use==Use::Lighting) {
                        for(uint32_t i=0;i<8;++i) {
                            if(!canonical.empty() && Authored(context->set,i)==canonical) {
                                slot=i;allowed=true;
                                cube|=context->material && CubeSlot(context->material->GetFeature(),i);
                                break;
                            }
                        }
                    } else if(context->waterForm) {
                        // Only the form's declared noise inputs, not nested
                        // unrelated texture requests during form initialization.
                        allowed=false;
                        for(const auto& noise:context->waterForm->noiseTextures)
                            if(!canonical.empty() && noise.textureName.c_str() &&
                                Canonical(noise.textureName.c_str())==canonical) {allowed=true;break;}
                    }
                    // Water form requests have an explicit authored witness;
                    // a property post-link can contain nested unrelated loads.
                    if(context->use==Use::Water && !context->waterForm && ProtectedPath(canonical))
                        allowed=false;
                    const auto kind=allowed?Select(context->use,canonical,slot,cube,isHeightMap):Kind::None;
                    if(kind!=Kind::None) {
                        auto dummy=Dummy(kind);
                        if(dummy && RecordDestination(context->material,&out,canonical,dummy.get(),slot)) {
                            out=dummy;
                            CommittedSwap(context->use,kind,canonical,false);
                            return;
                        }
                    } else if(allowed) ++State().protectedRequests;
                }
            } catch (...) {++State().dummyFailures;}
            func(path,demand,out,isHeightMap);
        }

        template<class T>
        struct LoadMaterial {
            static void thunk(Material* material,uint64_t arg,RE::BSTextureSet* set)
            {
                if(!Active() || !material) {func(material,arg,set);return;}
                if(protectedLoadDepth || IsProtectedMaterial(*material)) {
                    ProtectedTextureLoadScope protect(true);
                    func(material,arg,set);
                    return;
                }
                auto* source=ValidSet(set)?set:material->textureSet.get();
                Scope scope({Use::Lighting,material,source,nullptr});
                func(material,arg,set);
            }
            static inline REL::Relocation<decltype(thunk)> func;
        };

        template<class T>
        struct CopyMaterial {
            static void thunk(Material* destination,RE::BSShaderMaterial* source)
            {
                func(destination,source);
                if(Active() && destination && source && source->GetType()==RE::BSShaderMaterial::Type::kLighting) {
                    try {CopyAliases(*destination,*static_cast<Material*>(source));} catch (...) {++State().unresolved;}
                }
            }
            static inline REL::Relocation<decltype(thunk)> func;
        };

        template<class T> void InstallMaterial()
        {
            stl::write_vfunc<0x08,LoadMaterial<T>>(T::VTABLE[0]);
            stl::write_vfunc<0x02,CopyMaterial<T>>(T::VTABLE[0]);
        }

        // NIF paths are available before the lighting material has been
        // assigned to a geometry. Guard binary/link phases as well as PostLink.
        template<class Property,uint32_t Slot>
        struct ProtectedNifPhase {
            static void thunk(Property* property,RE::NiStream& stream)
            {
                const bool protect=Active() && (ProtectedModelPath(stream.inputFilePath) ||
                    (property && Slot!=0x18 && IsProtectedTextureProperty(*property)));
                ProtectedTextureLoadScope scope(protect);
                func(property,stream);
            }
            static inline REL::Relocation<decltype(thunk)> func;
        };

        struct LandInit {
            static void thunk(RE::TESLandTexture* land)
            {
                if(!Active() || !land) {func(land);return;}
                Scope scope({Use::Lighting,nullptr,land->textureSet,nullptr});
                func(land);
            }
            static inline REL::Relocation<decltype(thunk)> func;
        };

        // Existing resources are replaced by reference, not by modifying a
        // globally shared NiSourceTexture or releasing another consumer's COM refs.
        bool TextureShape(const RE::NiSourceTexture& texture,bool& cube)
        {
            if(!texture.rendererTexture || !texture.rendererTexture->resourceView) return false;
            D3D11_SHADER_RESOURCE_VIEW_DESC desc{};
            Util::AsReal(texture.rendererTexture->resourceView)->GetDesc(&desc);
            cube=desc.ViewDimension==D3D11_SRV_DIMENSION_TEXTURECUBE;
            return cube || desc.ViewDimension==D3D11_SRV_DIMENSION_TEXTURE2D;
        }

        void ReplaceLighting(Material& material,Pointer& field,uint32_t slot,bool expectedCube)
        {
            if(!field || !field->name.c_str()) return;
            if(IsDummy(field->name.c_str())) return;
            const auto path=Canonical(field->name.c_str());
            if(path.empty()) return;
            bool cube=false;
            if(!TextureShape(*field,cube)) return;
            if(cube!=expectedCube && expectedCube) return;
            const auto kind=Select(Use::Lighting,path,slot,cube);
            if(kind==Kind::None) return;
            auto dummy=Dummy(kind);
            if(!dummy) return;
            const bool authored=slot<8 && Authored(material.textureSet.get(),slot)==path;
            if(authored) ForgetAlias(material,&field);
            else if(!RememberAlias(material,&field,path,dummy.get())) {++State().unresolved;return;}
            field=std::move(dummy);
            CommittedSwap(Use::Lighting,kind,path,true);
        }

        template<class P> void ReplaceWater(P& field)
        {
            if(!field) return;
            RE::NiSourceTexture* source=nullptr;
            if constexpr(std::is_convertible_v<decltype(field.get()),RE::NiSourceTexture*>)
                source=field.get();
            else
                source=netimmerse_cast<RE::NiSourceTexture*>(field.get());
            if(!source || !source->name.c_str()) return;
            if(IsDummy(source->name.c_str())) return;
            const auto path=Canonical(source->name.c_str());
            if(path.empty()) return;
            bool cube=false;
            if(!TextureShape(*source,cube)) return;
            const auto kind=Select(Use::Water,path,kNoSlot,cube);
            if(kind==Kind::None) return;
            auto dummy=Dummy(kind);
            if(!dummy) return;
            field=dummy;
            CommittedSwap(Use::Water,kind,path,true);
        }

        template<class Manager> void ReplaceWaterFlowMap()
        {
            // CommonLib revisions predating the typed flowmap accessor
            // still support the material's declared four normal fields.
            if constexpr(requires {Manager::GetWaterFlowMapSourceTexture();})
                ReplaceWater(Manager::GetWaterFlowMapSourceTexture());
        }

        void WaterMaterial(RE::BSWaterShaderMaterial& material)
        {
            ReplaceWater(material.staticReflectionTexture);
            ReplaceWater(material.normalTexture1); ReplaceWater(material.normalTexture2);
            ReplaceWater(material.normalTexture3); ReplaceWater(material.normalTexture4);
        }

        struct WaterInit {
            static void thunk(RE::TESWaterForm* water)
            {
                if(!Active() || !water) {func(water);return;}
                Scope scope({Use::Water,nullptr,nullptr,water});
                func(water);
                try {
                    for(auto& texture:water->noiseTextureData) ReplaceWater(texture);
                    if(water->waterShaderMaterial) WaterMaterial(*water->waterShaderMaterial);
                } catch (...) {++State().dummyFailures;}
            }
            static inline REL::Relocation<decltype(thunk)> func;
        };

        struct WaterPostLink {
            static void thunk(RE::BSWaterShaderProperty* property,RE::NiStream& stream)
            {
                if(!Active() || !property) {func(property,stream);return;}
                Scope scope({Use::Water,nullptr,nullptr,nullptr});
                func(property,stream);
                if(property->material && property->material->GetType()==RE::BSShaderMaterial::Type::kWater) {
                    try {WaterMaterial(*static_cast<RE::BSWaterShaderMaterial*>(property->material));}
                    catch (...) {++State().dummyFailures;}
                }
            }
            static inline REL::Relocation<decltype(thunk)> func;
        };
    }

    ProtectedTextureLoadScope::ProtectedTextureLoadScope(bool protect) noexcept : enabled(protect)
    {
        if(enabled) ++protectedLoadDepth;
    }

    ProtectedTextureLoadScope::~ProtectedTextureLoadScope()
    {
        if(enabled) --protectedLoadDepth;
    }

    bool IsProtectedTextureProperty(RE::BSShaderProperty& property)
    {
        using Flag=RE::BSShaderProperty::EShaderPropertyFlag;
        // The property type is valid before its material is linked.
        const auto type=property.GetMaterialType();
        if(type==RE::BSShaderMaterial::Type::kWater) return false;
        return type==RE::BSShaderMaterial::Type::kEffect ||
            property.flags.any(Flag::kDecal,Flag::kDynamicDecal,Flag::kRefraction,Flag::kTempRefraction,Flag::kGrayscaleToPaletteAlpha) ||
            property.HasExtraData(kProtectedProperty);
    }

    void MarkProtectedTextureProperty(RE::BSShaderProperty& property)
    {
        if(!property.HasExtraData(kProtectedProperty)) {
            const std::vector<int32_t> words{1};
            RE::NiPointer<RE::NiIntegersExtraData> data{RE::NiIntegersExtraData::Create(kProtectedProperty,words)};
            if(data) property.AddExtraData(data.get());
        }
        if(property.material && property.material->GetType()==RE::BSShaderMaterial::Type::kLighting)
            try {(void)MarkMaterialProtected(*static_cast<Material*>(property.material));}
            catch (...) {++State().protectedRestoreFailures;}
    }

    void InstallNativeTextureSubstitution()
    {
        static std::once_flag once;
        std::call_once(once,[] {
            stl::detour_thunk<NativeDummyTextureRequest>(REL::RelocationID(98986,105640));
            stl::write_vfunc<0x26,SetTexture<RE::BSShaderTextureSet>>(RE::BSShaderTextureSet::VTABLE[0]);
            stl::write_vfunc<0x26,SetTexture<RE::BGSTextureSet>>(RE::BGSTextureSet::VTABLE[1]);
            InstallMaterial<RE::BSLightingShaderMaterialBase>();
            InstallMaterial<RE::BSLightingShaderMaterial>();
            InstallMaterial<RE::BSLightingShaderMaterialEnvmap>();
            InstallMaterial<RE::BSLightingShaderMaterialEye>();
            InstallMaterial<RE::BSLightingShaderMaterialGlowmap>();
            InstallMaterial<RE::BSLightingShaderMaterialParallax>();
            InstallMaterial<RE::BSLightingShaderMaterialParallaxOcc>();
            InstallMaterial<RE::BSLightingShaderMaterialFacegen>();
            InstallMaterial<RE::BSLightingShaderMaterialFacegenTint>();
            InstallMaterial<RE::BSLightingShaderMaterialHairTint>();
            InstallMaterial<RE::BSLightingShaderMaterialLandscape>();
            InstallMaterial<RE::BSLightingShaderMaterialLODLandscape>();
            InstallMaterial<RE::BSLightingShaderMaterialSnow>();
            InstallMaterial<RE::BSLightingShaderMaterialMultiLayerParallax>();
            stl::write_vfunc<0x18,ProtectedNifPhase<RE::BSLightingShaderProperty,0x18>>(RE::BSLightingShaderProperty::VTABLE[0]);
            stl::write_vfunc<0x19,ProtectedNifPhase<RE::BSLightingShaderProperty,0x19>>(RE::BSLightingShaderProperty::VTABLE[0]);
            stl::write_vfunc<0x18,ProtectedNifPhase<RE::BSGrassShaderProperty,0x18>>(RE::BSGrassShaderProperty::VTABLE[0]);
            stl::write_vfunc<0x19,ProtectedNifPhase<RE::BSGrassShaderProperty,0x19>>(RE::BSGrassShaderProperty::VTABLE[0]);
            stl::write_vfunc<0x13,LandInit>(RE::TESLandTexture::VTABLE[0]);
            stl::write_vfunc<0x13,WaterInit>(RE::TESWaterForm::VTABLE[0]);
            stl::write_vfunc<0x1E,WaterPostLink>(RE::BSWaterShaderProperty::VTABLE[0]);
            logger::info("[NativePBR] Full Native material-scoped 1x1 texture substitution installed");
        });
    }

    std::string OriginalMaterialTexturePath(const Material& material,const Pointer& field,uint32_t authoredSlot)
    {
        if(!field || !field->name.c_str()) return {};
        const auto path=Canonical(field->name.c_str());
        if(!path.starts_with(kPrefix)) return path;
        auto& registry=State();
        {
            std::scoped_lock lock(registry.mutex);
            if(auto item=registry.aliases.find(&material);item!=registry.aliases.end()) {
                if(auto alias=item->second.fields.find(FieldOffset(material,&field));
                    alias!=item->second.fields.end() && alias->second.dummy==field.get()) {
                    item->second.touched=Clock::now();
                    return alias->second.path;
                }
            }
        }
        return Authored(material.textureSet.get(),authoredSlot);
    }

    bool SubstituteTerrainTexture(RE::BSTextureSet* set,uint32_t slot,Pointer& out)
    {
        try {return Active() && ReplaceTextureSet(set,slot,out,nullptr);}
        catch (...) {++State().dummyFailures;return false;}
    }

    void PreserveProtectedMaterialTextures(RE::BSShaderMaterial& material)
    {
        if(!Active() || material.GetType()!=RE::BSShaderMaterial::Type::kLighting) return;
        try {
            auto& lighting=static_cast<Material&>(material);
            (void)MarkMaterialProtected(lighting);
            auto* lock=reinterpret_cast<volatile long*>(&lighting.textureSetLock);
            if(_InterlockedCompareExchange(lock,1,0)!=0) return;
            const SKSE::stl::scope_exit unlock([&]() noexcept {_InterlockedExchange(lock,0);});
            ProtectedTextureLoadScope protect(true);
            // A protected property may share the same material object, not
            // merely the same texture asset. Restore real references in that
            // case and exclude this shared material from further substitution.
            VisitFields(lighting,[&](auto& field,uint32_t slot,bool) {
                if(!field || !field->name.c_str() || !IsDummy(field->name.c_str())) return;
                auto original=OriginalMaterialTexturePath(lighting,field,slot);
                if(original.empty()) {++State().protectedRestoreFailures;return;}
                std::replace(original.begin(),original.end(),'/','\\');
                RE::NiPointer<RE::NiTexture> restored;
                NativeDummyTextureRequest::func(original.c_str(),true,restored,slot==4);
                auto* source=restored?netimmerse_cast<RE::NiSourceTexture*>(restored.get()):nullptr;
                if(!source || !source->name.c_str() || Canonical(source->name.c_str())!=Canonical(original)) {
                    ++State().protectedRestoreFailures;
                    return;
                }
                field=Pointer(source);
                ForgetAlias(lighting,&field);
                ++State().protectedRestored;
            });
        } catch (...) {++State().protectedRestoreFailures;}
    }

    void SubstituteLoadedMaterial(RE::BSShaderMaterial& material)
    {
        if(!Active()) return;
        try {
            if(material.GetType()==RE::BSShaderMaterial::Type::kWater) {
                WaterMaterial(static_cast<RE::BSWaterShaderMaterial&>(material));
                ReplaceWaterFlowMap<RE::BSShaderManager>();
            } else if(material.GetType()==RE::BSShaderMaterial::Type::kLighting) {
                auto& lighting=static_cast<Material&>(material);
                if(IsProtectedMaterial(lighting)) return;
                // Do not race a loader modifying material slots.
                auto* lock=reinterpret_cast<volatile long*>(&lighting.textureSetLock);
                if(_InterlockedCompareExchange(lock,1,0)!=0) return;
                const SKSE::stl::scope_exit unlock([&]() noexcept {_InterlockedExchange(lock,0);});
                VisitFields(lighting,[&](auto& field,uint32_t slot,bool cube) {
                    ReplaceLighting(lighting,field,slot,cube);
                });
            }
        } catch (...) {++State().dummyFailures;}
    }

    void PumpNativeTextureSubstitution(ID3D12Device* device)
    {
        if(!Active() || !device) return;
        auto& registry=State();
        // Trim ownership on the game/render owner, not a DDS worker.
        std::vector<RE::BSTSmartPointer<RE::BSShaderMaterial>> retired;
        {
            std::scoped_lock lock(registry.mutex);
            const auto now=Clock::now();
            if(now-registry.lastTrim>=std::chrono::seconds(1)) {
                registry.lastTrim=now;
                for(auto it=registry.aliases.begin();it!=registry.aliases.end();) {
                    if(MaterialRefCountAccess::Read(*it->second.owner)==1 && now-it->second.touched>std::chrono::seconds(10)) {
                        retired.push_back(std::move(it->second.owner));
                        it=registry.aliases.erase(it);
                    } else ++it;
                }
            }
            if(registry.pending.empty()) return;
        }
        if(registry.pumpScheduled.exchange(true,std::memory_order_acq_rel)) return;
        const auto scheduler=DX12::GetTaskScheduler();
        if(scheduler) {
            try {
                winrt::com_ptr<ID3D12Device> retained; retained.copy_from(device);
                if(scheduler->TrySubmit(DX12::TaskLane::TextureResidency,[retained] {
                    auto& registry=State();
                    const SKSE::stl::scope_exit complete([&]() noexcept {registry.pumpScheduled.store(false,std::memory_order_release);});
                    for(uint32_t i=0;i<16;++i) {
                        PendingAsset asset;
                        {
                            std::scoped_lock lock(registry.mutex);
                            if(registry.pending.empty()) break;
                            asset=std::move(registry.pending.front());registry.pending.pop_front();
                            registry.pendingKeys.erase(asset.path+(asset.cube?"|cube":"|2d"));
                        }
                        std::string reason;
                        try {
                            const auto ready=Eval::AcquireSharedTexture(retained.get(),asset.path,asset.cube,true,reason);
                            if(ready || reason=="native texture pending") {
                                ++registry.nativeAdmitted;
                                std::scoped_lock lock(registry.mutex);
                                if(registry.admittedKeys.size()<kMaxPendingAssets)
                                    registry.admittedKeys.insert(asset.path+(asset.cube?"|cube":"|2d"));
                            }
                            else if(reason=="native texture admission deferred") {
                                QueueOriginal(Use::Lighting,asset.cube?Kind::Cube:Kind::White,asset.path);
                                break;
                            }
                        } catch (...) {++registry.deferred;}
                    }
                })) return;
            } catch (...) {}
        }
        registry.pumpScheduled.store(false,std::memory_order_release);
    }

    json NativeTextureSubstitutionStatus()
    {
        auto& registry=State();
        std::scoped_lock lock(registry.mutex);
        return {{"active",Active()},{"preLoadSwaps",registry.preLoad.load()},{"loadedReferenceSwaps",registry.lateSwap.load()},
            {"proceduralWaterSwaps",registry.water.load()},{"protectedRequests",registry.protectedRequests.load()},
            {"protectedMaterials",registry.protectedMaterials.load()},{"protectedRestored",registry.protectedRestored.load()},
            {"protectedRestoreFailures",registry.protectedRestoreFailures.load()},
            {"dummyLoadFailures",registry.dummyFailures.load()},{"unresolvedIdentity",registry.unresolved.load()},
            {"retainedAliasMaterials",registry.aliases.size()},{"pendingOriginalAssets",registry.pending.size()},
            {"queuedOriginalAssets",registry.queued.load()},{"nativeRequestsAdmitted",registry.nativeAdmitted.load()},
            {"prewarmedAssetKeys",registry.admittedKeys.size()},
            {"deferredRequests",registry.deferred.load()}};
    }
}
