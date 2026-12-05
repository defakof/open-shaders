#pragma once

#include "DX12NativeMaterialEvaluation.h"
#include "DX12GpuRetirement.h"
#include "Features/NativePBR/MaterialCatalog.h"
#include "Features/NativePBR/NativeMaterialMetadata.h"
#include "Features/NativePBR/NativeLegacyMaterialCapture.h"
#include "Features/TerrainVariation.h"
#include "GraphicsBackend.h"
#include "Utils/TracyZones.h"
#include "Globals.h"
#include "DX12TaskScheduler.h"
#include "RE/B/BSLightingShaderProperty.h"
#include "RE/B/BSTextureSet.h"

#include <algorithm>
#include <cmath>
#include <mutex>
#include <memory>
#include <vector>

namespace DX12Native
{
    // Engine-pointer-free material metadata, one row per admitted actor part.
    // The worker never reads a live shader property, texture set or geometry.
    inline std::shared_ptr<const DX12::PreparedMaterialSource> CaptureCharacterMaterial(RE::BSGeometry& geometry, bool hasColor)
    {
        CS_DRAW_ZONE("DX12::Characters::MaterialSnapshot");
        DX12::PreparedMaterialSource source;
        const auto& runtime = geometry.GetGeometryRuntimeData();
        const auto* baseProperty = runtime.shaderProperty.get();
        if (!baseProperty || baseProperty->GetRTTI() != globals::rtti::BSLightingShaderPropertyRTTI.get() || runtime.alphaProperty)
            return {};
        const auto* property = static_cast<const RE::BSLightingShaderProperty*>(baseProperty);
        if (!property->material || property->material->GetType() != RE::BSShaderMaterial::Type::kLighting)
            return {};
        source.authoredShaderFlags = NativePBR::ReadAuthoredFlags(*property);
        constexpr uint64_t kLegacyEnvironmentOrParallax = (1ull<<7u)|(1ull<<11u);
        if (property->material->GetFeature() != RE::BSShaderMaterial::Feature::kDefault &&
            (!source.authoredShaderFlags || !(*source.authoredShaderFlags & kLegacyEnvironmentOrParallax))) return {};
        if (!source.authoredShaderFlags || (!hasColor && (*source.authoredShaderFlags & (uint64_t(1) << 37)))) return {};
        const auto* material = static_cast<const RE::BSLightingShaderMaterialBase*>(property->material);
        auto* textures = material->textureSet.get();
        const auto* expected = REL::Relocation<const RE::NiRTTI*>{ RE::BSTextureSet::Ni_RTTI }.get();
        if (!textures || !expected || !textures->GetRTTI() || !textures->GetRTTI()->IsKindOf(expected)) return {};
        source.observedShaderFlags = static_cast<uint64_t>(property->flags.underlying());
        source.nativeMeshVariationEligible = globals::features::terrainVariation.IsMeshVariationEligible(geometry);
        const auto textureSnapshot = NativePBR::CaptureTextureSetSnapshot(textures);
        if (!textureSnapshot || textureSnapshot->oversized) return {};
        NativePBR::ReadNifParameters(*property, source.nifThinSurface, source.nifFuzz);
        source.legacy = NativePBR::CaptureLegacyMaterial(*material,source.authoredShaderFlags.value_or(source.observedShaderFlags));
        source.alpha = material->materialAlpha;
        source.clampMode = material->textureClampMode;
        source.uvTransform = { material->texCoordOffset[0].x, material->texCoordOffset[0].y,
            material->texCoordScale[0].x, material->texCoordScale[0].y };
        if (!std::ranges::all_of(source.uvTransform, [](float v) { return std::isfinite(v); }) ||
            !std::isfinite(source.alpha)) return {};
        source.colorOffset = hasColor ? 0u : UINT32_MAX;
        struct Entry
        {
            uintptr_t property = 0, material = 0;
            DX12::PreparedMaterialSource scalars;
            std::shared_ptr<const NativePBR::TextureSetSnapshot> texture;
            std::shared_ptr<const DX12::PreparedMaterialSource> value;
        };
        // Owned immutable metadata only; no cached live-object dereferences.
        // Allocate the fixed-capacity cache at runtime rather than emitting 1024
        // nontrivial TLS element initializers in every consuming translation unit.
        static thread_local std::vector<Entry> cache(1024);
        const auto propertyId = reinterpret_cast<uintptr_t>(property);
        const auto materialId = reinterpret_cast<uintptr_t>(material);
        auto& entry = cache[(propertyId >> 4u) % cache.size()];
        if (entry.value && entry.property == propertyId && entry.material == materialId &&
            entry.texture == textureSnapshot && entry.scalars == source)
            return entry.value;
        auto value = std::make_shared<DX12::PreparedMaterialSource>(source);
        value->textureSetEditorId = textureSnapshot->editorId;
        value->texturePaths = textureSnapshot->paths;
        value->textureSourceIdentity = textureSnapshot->provenanceIdentity;
        value->textureSourceRevision = textureSnapshot->provenanceRevision;
        value->textureMetadataRevision = textureSnapshot->metadataRevision;
        entry = { propertyId, materialId, std::move(source), textureSnapshot, value };
        return value;
    }

    struct CharacterMaterialPublication
    {
        std::shared_ptr<const NativeMaterialEvaluation> evaluation;
        winrt::com_ptr<ID3D12Fence> readyFence;
        uint64_t generation = 0;
        uint32_t scope = 0;
        bool Ready() const
        {
            if (!evaluation) return false;
            const uint64_t completed = readyFence ? readyFence->GetCompletedValue() : 1u;
            return completed != UINT64_MAX && completed >= 1u;
        }
    };

    /** @brief Latest-only residency coordinator using the shared runtime CPU task gate.
     * Requests and results are immutable, scoped and revision checked. No CPU GPU wait.
     */
    class CharacterMaterialWorker
    {
        using Eval = NativeMaterialEvaluation;
        using Source = DX12::PreparedMaterialSource;
    public:
        using Sources = std::vector<std::shared_ptr<const Source>>;
    private:
        static bool SameSources(const Sources& a, const Sources& b)
        {
            return std::ranges::equal(a, b, [](const auto& lhs, const auto& rhs) {
                return lhs == rhs || (lhs && rhs && *lhs == *rhs);
            });
        }
        struct State
        {
            std::mutex mutex;
            GraphicsBackend backend;
            std::shared_ptr<const Sources> sources;
            std::shared_ptr<const NativePBR::MaterialCatalogSnapshot> catalog;
            std::shared_ptr<const CharacterMaterialPublication> last;
            uint64_t generation = 0, attempted = 0;
            uint32_t scope = 0, retryFrame = 0;
            bool scheduled = false, closing = false;
        };
        struct UploadBatch
        {
            std::shared_ptr<const CharacterMaterialPublication> publication;
            std::vector<Eval::Upload> uploads;
            winrt::com_ptr<ID3D12CommandAllocator> allocator;
            winrt::com_ptr<ID3D12GraphicsCommandList> commands;
        };

        static void Run(const std::shared_ptr<State>& state, uint32_t frame)
        {
            std::shared_ptr<const Sources> sources;
            std::shared_ptr<const NativePBR::MaterialCatalogSnapshot> catalog;
            std::shared_ptr<const CharacterMaterialPublication> previous;
            GraphicsBackend backend;
            uint64_t generation = 0;
            uint32_t scope = 0;
            {
                std::scoped_lock lock(state->mutex);
                if (GraphicsBackend::NativeDeviceLost() || state->closing || !state->sources) { state->scheduled = false; return; }
                sources = state->sources; catalog = state->catalog; previous = state->last;
                backend = state->backend; generation = state->generation; scope = state->scope;
            }
            std::shared_ptr<CharacterMaterialPublication> result;
            bool retry = false;
            try {
                PreparedMaterialFrame prepared;
                prepared.geometryRevision = generation; prepared.scope = scope;
                prepared.bindings.resize(sources->size());
                std::vector<Eval::BindingSource> bindings(sources->size());
                for (size_t i = 0; i < sources->size(); ++i) {
                    if (!(*sources)[i]) continue;
                    const auto& source = *(*sources)[i];
                    // Ordinal identities are local to this independent material generation.
                    auto recipe = CompilePreparedMeshRecipe(source, i + 1u, generation, catalog.get());
                    if (!recipe) continue;
                    bindings[i] = { *source.authoredShaderFlags, source.observedShaderFlags, true,
                        source.colorOffset != UINT32_MAX, false };
                    prepared.bindings[i] = NativePBR::PackGpuDrawBinding(recipe->identity, recipe->revision, UINT32_MAX, 0);
                    prepared.recipes.push_back(std::move(*recipe));
                }
                if (!prepared.recipes.empty()) {
                    auto batch = std::make_shared<UploadBatch>();
                    const Eval::TextureCache empty;
                    const auto& cache = previous && previous->scope == scope && previous->Ready() ? previous->evaluation->textures : empty;
                    auto evaluation = Eval::PrepareForBindings(backend.d3d12Device.get(), prepared, bindings, cache, batch->uploads);
                    if (!evaluation) retry = true;
                    else {
                        result = std::make_shared<CharacterMaterialPublication>();
                        // Retry transient budget/allocation deferrals without discarding a usable partial publication.
                        retry = evaluation->failureReasons.contains("DXGI upload budget") ||
                            evaluation->failureReasons.contains("source budget") ||
                            evaluation->failureReasons.contains("GPU allocation/upload setup") || evaluation->textureRequestsPending;
                        result->generation = generation; result->scope = scope; result->evaluation = std::move(evaluation);
                        if (!batch->uploads.empty()) {
                            auto* device = backend.d3d12Device.get();
                            Eval::Check(device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(result->readyFence.put())));
                            Eval::Check(device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(batch->allocator.put())));
                            Eval::Check(device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, batch->allocator.get(), nullptr, IID_PPV_ARGS(batch->commands.put())));
                            Eval::RecordUploads(batch->commands.get(), batch->uploads);
                            Eval::Check(batch->commands->Close());
                            batch->publication = result;
                            if (!GraphicsBackend::CheckNativeDeviceHealth(device, backend.d3d11Device.get()))
                                throw std::runtime_error("Native device lost");
                            ID3D12CommandList* lists[]{ batch->commands.get() };
                            backend.commandQueue->ExecuteCommandLists(1, lists);
                            const auto signal = backend.commandQueue->Signal(result->readyFence.get(), 1u);
                            RetireAfterFences(std::move(batch), backend.d3d12Device,
                                { FencePoint(result->readyFence.get(), SUCCEEDED(signal) ? 1u : UINT64_MAX) });
                            Eval::Check(signal);
                        }
                    }
                }
            } catch (const std::exception& error) {
                result.reset(); retry = true;
                logger::warn("[DX12] Character material residency: {}", error.what());
            } catch (...) {
                result.reset(); retry = true;
                logger::warn("[DX12] Character material residency failed");
            }
            std::scoped_lock lock(state->mutex);
            state->scheduled = false;
            if (!state->closing && state->generation == generation) {
                state->attempted = generation;
                state->retryFrame = retry ? frame + 120u : 0u;
                if (result) state->last = std::move(result);
                else if (!retry) state->last.reset();
            }
        }

    public:
        ~CharacterMaterialWorker()
        {
            if (!state) return;
            std::scoped_lock lock(state->mutex);
            state->closing = true; state->sources.reset(); state->last.reset(); ++state->generation;
        }
        void Reset()
        {
            if (!state) return;
            std::scoped_lock lock(state->mutex);
            state->sources.reset(); state->last.reset(); state->catalog.reset();
            state->scope = 0; state->retryFrame = 0; ++state->generation;
        }
        // Alias the original immutable value rows without copying path strings.
        static void AppendRows(Sources& dest, const std::shared_ptr<const std::vector<Source>>& source)
        {
            if (!source) return;
            dest.reserve(dest.size() + source->size());
            for (const auto& row : *source) dest.emplace_back(source, &row);
        }
        std::shared_ptr<const CharacterMaterialPublication> Update(const GraphicsBackend& backend,
            uint32_t frame, uint32_t scope, std::shared_ptr<const std::vector<Source>> sources)
        {
            if (!sources) return nullptr;
            auto rows = std::make_shared<Sources>();
            AppendRows(*rows, sources);
            return Update(backend, frame, scope, std::shared_ptr<const Sources>(std::move(rows)));
        }
        std::shared_ptr<const CharacterMaterialPublication> Update(const GraphicsBackend& backend,
            uint32_t frame, uint32_t scope, std::shared_ptr<const Sources> sources)
        {
            if (GraphicsBackend::NativeDeviceLost() || !sources) return nullptr;
            if (!state) state = std::make_shared<State>();
            const auto catalog = NativePBR::MaterialCatalog::Shared().GetSnapshot();
            std::scoped_lock lock(state->mutex);
            if (state->scope != scope || state->backend.d3d12Device.get() != backend.d3d12Device.get() ||
                state->backend.commandQueue.get() != backend.commandQueue.get()) {
                state->last.reset();
                state->sources.reset();
            }
            if (!state->sources || (state->sources != sources && !SameSources(*state->sources, *sources)) ||
                state->catalog != catalog || state->scope != scope) {
                state->sources = std::move(sources);
                state->catalog = catalog; state->scope = scope; state->backend = backend;
                ++state->generation; state->retryFrame = 0;
            }
            const bool retry = (state->retryFrame && int32_t(frame - state->retryFrame) >= 0) ||
                (state->last && state->last->evaluation && state->last->evaluation->textureRequestsPending &&
                    state->last->evaluation->texturePublicationGeneration != Eval::TexturePublicationGeneration());
            const bool uploadPending = state->last && state->last->generation == state->generation && !state->last->Ready();
            if (!state->scheduled && !uploadPending && (state->attempted != state->generation || retry)) {
                if (const auto gate = DX12::GetTaskScheduler()) {
                    state->scheduled = true;
                    if (!gate->TrySubmit(DX12::TaskLane::ScenePrepare, [retained = state, frame] { Run(retained, frame); }))
                        state->scheduled = false;
                }
            }
            return state->last && state->last->generation == state->generation &&
                state->last->scope == scope && state->last->Ready() ? state->last : nullptr;
        }
    private:
        std::shared_ptr<State> state;
    };
}
