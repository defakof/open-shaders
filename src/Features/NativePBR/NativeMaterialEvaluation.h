#pragma once

#include "Features/DX12/DX12MaterialFrameContract.h"

#include "Features/DX12/DX12PreparedMaterialFrame.h"
#include "Features/DX12/DX12NativeSceneInputs.h"
#include "Features/NativePBR/MaterialCatalog.h"
#include "Features/NativePBR/MaterialInterpretation.h"
#include "RE/B/BSShaderProperty.h"
#include "Features/DX12/VideoMemoryBudget.h"
#include "Features/DX12/SystemMemoryBudget.h"
#include <DirectXTex.h>
#include "RE/B/BSResourceNiBinaryStream.h"
#include <directx/d3dx12.h>
#include <atomic>
#include <cstring>
#include <filesystem>
#include <limits>
#include <map>
#include <mutex>
#include <span>

namespace DX12Native
{
	// Generation-owned immutable resources. No source DDS is persisted.
	// Texture residency only; screen evaluation belongs to a separate early dispatch.
	struct NativeMaterialEvaluation
	{
		struct Texture
		{
			winrt::com_ptr<ID3D12Resource> resource;
			DXGI_FORMAT format = DXGI_FORMAT_UNKNOWN;
			uint32_t mips = 0, arraySize = 1;
			uint64_t bytes = 0;
			uintmax_t fileBytes = 0;
			bool archiveBacked = false;
			std::filesystem::file_time_type fileStamp{};
		};
		struct Upload
		{
			std::shared_ptr<void> stagingMemory;
			std::shared_ptr<const Texture> texture;
			winrt::com_ptr<ID3D12Resource> staging;
			std::vector<D3D12_PLACED_SUBRESOURCE_FOOTPRINT> footprints;
		};
		using TextureCache = std::unordered_map<std::string, std::shared_ptr<const Texture>>;
		static std::shared_ptr<const Texture> AcquireSharedTexture(ID3D12Device* device, const std::string& path, bool cube, bool request, std::string& reason);
		static uint64_t TexturePublicationGeneration();
		static void ResetSharedTextures();
		static json SharedTextureStatus();
		uint64_t texturePublicationGeneration = 0;
		bool textureRequestsPending = false;

		struct RasterRecipeSource
		{
			std::shared_ptr<const DX12::PreparedMaterialSource> source;
			uint64_t identity = 0;
			std::vector<std::optional<NativePBR::Recipe>> recipes;
		};
		std::shared_ptr<const NativePBR::MaterialCatalogSnapshot> rasterRecipeCatalog;
		std::vector<std::shared_ptr<const RasterRecipeSource>> rasterRecipes;
		uint32_t compiledRasterSources = 0, reusedRasterSources = 0;

		std::shared_ptr<void> preparationMemory;
		TextureCache textures;
		std::vector<std::shared_ptr<const Texture>> poolTextures;
		winrt::com_ptr<ID3D12Resource> records, bindings, rasterLandscapeRows;
		uint32_t rasterSourceCount = 0;
		bool hasRasterLandscape=false;
		bool hasMeshVariation=false;
		bool hasAuthoredEnvironment=false;
		std::vector<std::array<uint32_t,12>> rasterLandscapeBindingRows;
		winrt::com_ptr<ID3D12DescriptorHeap> descriptors; // Immutable CPU-only source for consumer heaps.
		uint64_t revision = 0, textureBytes = 0;
		uint32_t recordCount = 0;
		uint32_t instanceCount = 0, residentRecipes = 0, failedTextures = 0, reusedTextures = 0, archiveTextures = 0;
		uint32_t baseOnlyBindings = 0;
		uint32_t opaqueIceRecipes = 0, opaqueIceOmittedRoleReferences = 0;
		// CPU admission mirror, immutable with the uploaded draw-binding table.
		std::vector<uint8_t> exactBaseCandidates;
		std::vector<uint32_t> rasterMaterialIndices;
		// CPU-only mirrors of actual recipe/binding publication; no GPU ABI change.
		std::vector<uint32_t> bindingResidentRoles;
		std::vector<uint8_t> bindingNeedsTextureRetry;
		NativePBR::ScreenSurfaceTally surfaceCapabilities;
		uint32_t specializedRequested = 0, specializedResident = 0, sharedTextureReferences = 0;
		uint32_t specializedBlockedByBase = 0;
		std::array<uint32_t, static_cast<size_t>(NativePBR::TextureRole::Count)> specializedRoleRequested{}, specializedRoleResident{};
		std::map<std::string, uint32_t> failureReasons;
		std::vector<std::pair<std::string, std::string>> failedExamples;

		// All native material consumers share the immutable texture-view ABI.
		static void WriteTextureView(ID3D12Device* device, const Texture* texture, bool srgb, D3D12_CPU_DESCRIPTOR_HANDLE handle)
		{
			if (texture && srgb && DirectX::MakeSRGB(texture->format) == texture->format) texture = nullptr;
			D3D12_SHADER_RESOURCE_VIEW_DESC view{};
			view.Format = texture ? (srgb ? DirectX::MakeSRGB(texture->format) : texture->format) : DXGI_FORMAT_R8G8B8A8_UNORM;
			view.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2DARRAY;
			view.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
			view.Texture2DArray.MipLevels = texture ? texture->mips : 1;
			view.Texture2DArray.ArraySize = texture ? texture->arraySize : 1;
			device->CreateShaderResourceView(texture ? texture->resource.get() : nullptr, &view, handle);
		}

		void WriteTextureViews(ID3D12Device* device, D3D12_CPU_DESCRIPTOR_HANDLE start) const
		{
			if (descriptors) {
				device->CopyDescriptorsSimple(NativePBR::kGpuTextureDescriptorCapacity, start,
					descriptors->GetCPUDescriptorHandleForHeapStart(), D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
				return;
			}
			const auto step = device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
			for (uint32_t i = 0; i < NativePBR::kGpuTextureDescriptorCapacity; ++i) {
				const auto pool = i % NativePBR::kGpuTexturePoolCapacity;
				const auto* texture = pool < poolTextures.size() ? poolTextures[pool].get() : nullptr;
				WriteTextureView(device, texture, i >= NativePBR::kGpuTexturePoolCapacity, { start.ptr + SIZE_T(i) * step });
			}
		}

		static void Check(HRESULT hr)
		{
			DX::ThrowIfFailed(hr);
		}

		static winrt::com_ptr<ID3D12Resource> Buffer(ID3D12Device* device, uint64_t bytes,
			D3D12_HEAP_TYPE type, D3D12_RESOURCE_STATES state, D3D12_RESOURCE_FLAGS flags = D3D12_RESOURCE_FLAG_NONE)
		{
			const auto heap = CD3DX12_HEAP_PROPERTIES(type);
			const auto desc = CD3DX12_RESOURCE_DESC::Buffer(bytes, flags);
			winrt::com_ptr<ID3D12Resource> result;
			Check(device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &desc, state, nullptr, IID_PPV_ARGS(result.put())));
			return result;
		}

		template <class T>
		static winrt::com_ptr<ID3D12Resource> Table(ID3D12Device* device, const std::vector<T>& values)
		{
			auto buffer = Buffer(device, uint64_t(values.size()) * sizeof(T), D3D12_HEAP_TYPE_UPLOAD, D3D12_RESOURCE_STATE_GENERIC_READ);
			void* mapped = nullptr;
			const D3D12_RANGE noRead{};
			Check(buffer->Map(0, &noRead, &mapped));
			std::memcpy(mapped, values.data(), values.size() * sizeof(T));
			buffer->Unmap(0, nullptr);
			return buffer;
		}

		static bool SupportedFormat(DXGI_FORMAT format)
		{
			switch (format) {
			case DXGI_FORMAT_BC1_UNORM: case DXGI_FORMAT_BC2_UNORM: case DXGI_FORMAT_BC3_UNORM:
			case DXGI_FORMAT_BC4_UNORM: case DXGI_FORMAT_BC5_UNORM: case DXGI_FORMAT_BC7_UNORM:
			case DXGI_FORMAT_R8G8B8A8_UNORM: case DXGI_FORMAT_B8G8R8A8_UNORM:
			case DXGI_FORMAT_B8G8R8X8_UNORM:
				return true;
			default: return false;
			}
		}

		static std::optional<Upload> LoadTexture(ID3D12Device* device, const std::string& canonical,
			uint64_t& remaining, std::string& reason, bool allowBc4, bool& incompatibleBc4, bool cube = false, bool copyQueue = false, std::mutex* allocationGate = nullptr)
		{
			const auto reject = [&](std::string why) -> std::optional<Upload> { reason = std::move(why); return {}; };
			if (canonical.empty() || !canonical.starts_with("textures/")) return reject("invalid canonical path");
			const auto path = Util::JoinRelativePath("Data", std::filesystem::path(canonical));
			std::error_code ec;
			const bool loose = std::filesystem::is_regular_file(path, ec);
			if (ec && ec != std::errc::no_such_file_or_directory) return reject("file access");
			uint64_t size = 0;
			std::filesystem::file_time_type stamp{};
			std::shared_ptr<void> sourceMemory;
			std::vector<uint8_t> archiveBytes;
			constexpr uint64_t maxSource = 128ull * 1024 * 1024;
			if (loose) {
				size = std::filesystem::file_size(path, ec);
				if (ec || !size) return reject("empty or unreadable loose file");
				if (size > remaining || size > maxSource) return reject("source budget");
				sourceMemory = DX12::TextureSystemMemoryBudget::TryAcquire(size);
				if (!sourceMemory) return reject("system texture memory budget");
				stamp = std::filesystem::last_write_time(path, ec);
				if (ec) return reject("file timestamp");
			} else {
				// Use the engine's effective archive order; no extraction to disk.
				// Each worker request owns its own stream.
				auto asset = canonical;
				std::ranges::replace(asset, '/', '\\');
				RE::BSResourceNiBinaryStream stream(asset.c_str());
				if (!stream.good() || !stream.stream) return reject("missing loose/archive asset");
				size = stream.stream->totalSize;
				if (!size) return reject("empty archive asset");
				if (size > remaining || size > maxSource) return reject("source budget");
				sourceMemory = DX12::TextureSystemMemoryBudget::TryAcquire(size);
				if (!sourceMemory) return reject("system texture memory budget");
				archiveBytes.resize(size_t(size));
				if (!stream.read(archiveBytes.data(), uint32_t(size))) return reject("archive read");
			}
			// Inspect dimensions before decoding. Cube assets must be exactly six square faces.
			DirectX::TexMetadata meta{};
			const auto metadataResult = loose ?
				DirectX::GetMetadataFromDDSFile(path.c_str(), DirectX::DDS_FLAGS_NONE, meta) :
				DirectX::GetMetadataFromDDSMemory(archiveBytes.data(), archiveBytes.size(), DirectX::DDS_FLAGS_NONE, meta);
			if (FAILED(metadataResult)) return reject("invalid DDS metadata");
			if (
				meta.dimension != DirectX::TEX_DIMENSION_TEXTURE2D || meta.arraySize != (cube ? 6u : 1u) ||
				meta.IsCubemap() != cube || (cube && meta.width != meta.height) || !meta.width || !meta.height || meta.width > 16384 || meta.height > 16384 ||
				!meta.mipLevels || meta.mipLevels > 15)
				return reject("unsupported DDS dimensions");
			const auto format = DirectX::MakeLinear(meta.format);
			if (!SupportedFormat(format)) return reject("unsupported DXGI format " + std::to_string(unsigned(format)));
			if (format == DXGI_FORMAT_BC4_UNORM && !allowBc4) {
				incompatibleBc4 = true;
				return reject("BC4 lacks required material channels");
			}
			const auto desc = CD3DX12_RESOURCE_DESC::Tex2D(DirectX::MakeTypeless(format), meta.width,
				uint32_t(meta.height), uint16_t(meta.arraySize), uint16_t(meta.mipLevels));
			const auto allocation = device->GetResourceAllocationInfo(0, 1, &desc).SizeInBytes;
			Upload upload;
			const auto subresources=uint32_t(meta.mipLevels*meta.arraySize);
			upload.footprints.resize(subresources);
			std::vector<UINT> rows(subresources);
			std::vector<UINT64> rowBytes(subresources);
			uint64_t stagingBytes = 0;
			device->GetCopyableFootprints(&desc, 0, subresources, 0, upload.footprints.data(),
				rows.data(), rowBytes.data(), &stagingBytes);
			if (allocation == UINT64_MAX || !stagingBytes || allocation > remaining)
				return reject("DXGI upload budget");
			const auto stagingDesc = CD3DX12_RESOURCE_DESC::Buffer(stagingBytes);
			const auto stagingAllocation = device->GetResourceAllocationInfo(0, 1, &stagingDesc).SizeInBytes;
			if (stagingAllocation == UINT64_MAX || stagingAllocation > remaining - allocation)
				return reject("DXGI upload budget");
			// Padded D3D12 footprints conservatively bound supported DDS decoded rows.
			auto decodeMemory = DX12::TextureSystemMemoryBudget::TryAcquire(stagingBytes);
			if (!decodeMemory) return reject("system texture memory budget");
			upload.stagingMemory = DX12::TextureSystemMemoryBudget::TryAcquire(stagingAllocation);
			if (!upload.stagingMemory) return reject("system texture memory budget");
			DirectX::ScratchImage image;
			const auto decode = loose ? DirectX::LoadFromDDSFile(path.c_str(), DirectX::DDS_FLAGS_NO_LEGACY_EXPANSION, nullptr, image) :
				DirectX::LoadFromDDSMemory(archiveBytes.data(), archiveBytes.size(), DirectX::DDS_FLAGS_NO_LEGACY_EXPANSION, nullptr, image);
			if (FAILED(decode))
				return reject("DDS decode");
			const auto& loaded = image.GetMetadata();
			if (loaded.width != meta.width || loaded.height != meta.height || loaded.format != meta.format ||
				loaded.mipLevels != meta.mipLevels || loaded.arraySize != meta.arraySize || loaded.IsCubemap()!=cube) return reject("DDS changed during read");
			if (loose) {
				const auto currentSize = std::filesystem::file_size(path, ec);
				if (ec || currentSize != size) return reject("DDS changed during read");
				const auto currentStamp = std::filesystem::last_write_time(path, ec);
				if (ec || currentStamp != stamp) return reject("DDS changed during read");
			}
			for (uint32_t index=0; index<subresources; ++index) {
				const auto* sub = image.GetImage(index%meta.mipLevels, index/meta.mipLevels, 0);
				if (!sub || sub->rowPitch < rowBytes[index] || sub->slicePitch < sub->rowPitch * rows[index])
					return reject("invalid DDS row layout");
			}
			// Parallel source reads/decodes can observe the same initial DXGI
			// headroom. Serialize only final texture/staging allocation and
			// recheck budget; copying decoded rows does not hold this gate.
			std::unique_lock<std::mutex> allocationLock;
			if (allocationGate) {
				allocationLock = std::unique_lock<std::mutex>(*allocationGate);
				VideoMemoryBudget freshBudget;
				remaining = std::min(remaining, freshBudget.Query(device, 0).effectiveBytes);
				if (allocation > remaining || stagingAllocation > remaining - allocation)
					return reject("DXGI upload budget");
			}
			auto texture = std::make_shared<Texture>();
			texture->format = format;
			texture->mips = uint32_t(meta.mipLevels);
			texture->arraySize = uint32_t(meta.arraySize);
			texture->bytes = allocation;
			texture->fileBytes = size;
			texture->archiveBacked = !loose;
			texture->fileStamp = stamp;
			const auto heap = CD3DX12_HEAP_PROPERTIES(D3D12_HEAP_TYPE_DEFAULT);
			Check(device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &desc, copyQueue ? D3D12_RESOURCE_STATE_COMMON : D3D12_RESOURCE_STATE_COPY_DEST,
				nullptr, IID_PPV_ARGS(texture->resource.put())));
			upload.staging = Buffer(device, stagingBytes, D3D12_HEAP_TYPE_UPLOAD, D3D12_RESOURCE_STATE_GENERIC_READ);
			if (allocationLock.owns_lock()) allocationLock.unlock();
			void* mapped = nullptr;
			const D3D12_RANGE noRead{};
			Check(upload.staging->Map(0, &noRead, &mapped));
			for (uint32_t index=0; index<subresources; ++index) {
				const auto* sub = image.GetImage(index%texture->mips,index/texture->mips,0);
				const auto& footprint = upload.footprints[index];
				for (uint32_t row = 0; row < rows[index]; ++row)
					std::memcpy(static_cast<uint8_t*>(mapped) + size_t(footprint.Offset) + size_t(row) * footprint.Footprint.RowPitch,
						sub->pixels + size_t(row) * sub->rowPitch, size_t(rowBytes[index]));
			}
			upload.staging->Unmap(0, nullptr);
			upload.texture = std::move(texture);
			remaining -= allocation + stagingAllocation;
			return upload;
		}

		/** @brief Value-only shading facts aligned to the producer's binding ordinals.
		 * Static and posed geometry retain separate publications and can use the same residency path.
		 */
		struct BindingSource
		{
			uint64_t authoredFlags = 0, observedFlags = 0;
			bool valid = false, hasVertexColor = false, hasMaterialObject = false, rasterTechniqueLimited = false;
		};

		static std::shared_ptr<NativeMaterialEvaluation> Prepare(ID3D12Device* device,
			const PreparedMaterialFrame& prepared, const SceneInputs& scene, const TextureCache& previous,
			std::vector<Upload>& uploads)
		{
			if (prepared.bindings.size() != scene.geometry.size()) return {};
			std::vector<BindingSource> sources(scene.geometry.size());
			for (size_t i = 0; i < scene.geometry.size(); ++i) {
				const auto& geometry = scene.geometry[i];
				if (!geometry || i>=scene.materialSources.size() || !scene.materialSources[i]) continue;
				const auto& source = *scene.materialSources[i];
				if(i>=prepared.candidateIndices.size() || prepared.candidateIndices[i]>=prepared.recipes.size()) continue;
				sources[i] = { source.authoredShaderFlags.value_or(source.observedShaderFlags), source.observedShaderFlags, true,
					source.colorOffset != UINT32_MAX, !geometry->materialObjectEditorId.empty() };
			}
			return PrepareForBindings(device, prepared, sources, previous, uploads);
		}

		static std::shared_ptr<NativeMaterialEvaluation> PrepareForBindings(ID3D12Device* device,
			const PreparedMaterialFrame& prepared, std::span<const BindingSource> sources, const TextureCache& previous,
			[[maybe_unused]] std::vector<Upload>& uploads, const NativeMaterialEvaluation* seed = nullptr, bool allowEmptyRecipes = false, bool rasterLocal = false)
		{
			if ((!allowEmptyRecipes && prepared.recipes.empty()) || prepared.bindings.empty() ||
				prepared.bindings.size() != sources.size() || prepared.bindings.size() > 65535u * 64u) return {};
			VideoMemoryBudget budget;
			auto available = budget.Query(device, 0);
			if (!available.localBudget) return {};
			const uint64_t tableBytes = uint64_t(prepared.recipes.size()) * sizeof(NativePBR::GpuMaterialRecord) +
				uint64_t(prepared.bindings.size()) * sizeof(NativePBR::GpuDrawBinding);
			// Reserve aligned allocations for tables and descriptor metadata.
			const uint64_t overhead = tableBytes + 3ull * 65536;
			if (overhead >= available.effectiveBytes) return {};
			auto result = std::make_shared<NativeMaterialEvaluation>();
			result->texturePublicationGeneration = TexturePublicationGeneration();
			result->revision = prepared.materialRevision?prepared.materialRevision:prepared.geometryRevision;
			result->instanceCount = uint32_t(prepared.bindings.size());
			const D3D12_DESCRIPTOR_HEAP_DESC heap{ D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV,
				NativePBR::kGpuTextureDescriptorCapacity, D3D12_DESCRIPTOR_HEAP_FLAG_NONE, 0 };
			Check(device->CreateDescriptorHeap(&heap, IID_PPV_ARGS(result->descriptors.put())));
			const auto start = result->descriptors->GetCPUDescriptorHandleForHeapStart();
			const auto step = device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
			const auto write = [&](uint32_t index, const Texture* texture, bool srgb) {
				WriteTextureView(device, texture, srgb, { start.ptr + SIZE_T(index) * step });
			};
			for (uint32_t i = 0; i < NativePBR::kGpuTextureDescriptorCapacity; ++i) write(i, nullptr, false);
			std::unordered_map<std::string, uint32_t> indices;
			// Extend the scene descriptor namespace, retaining the same physical pages
			// and indices for secondary hits.
			if (seed) {
				result->textures = seed->textures;
				result->poolTextures = seed->poolTextures;
				result->textureBytes = seed->textureBytes;
				for (uint32_t i = 0; i < result->poolTextures.size(); ++i) {
					const auto* texture = result->poolTextures[i].get();
					write(i, texture, false);
					write(i + NativePBR::kGpuTexturePoolCapacity, texture, true);
				}
				for (const auto& [path, texture] : result->textures) {
					const auto it = std::find(result->poolTextures.begin(), result->poolTextures.end(), texture);
					if (it == result->poolTextures.end()) return {};
					indices.emplace(path, uint32_t(it - result->poolTextures.begin()));
				}
				if (indices.size() != result->poolTextures.size()) return {};
			}
			std::unordered_set<std::string> failed, invalidSrgb, invalidBc4;
			std::unordered_map<uint64_t, uint32_t> ready;
			std::unordered_set<uint64_t> missingBaseTextures;
			std::vector<NativePBR::GpuMaterialRecord> recordTable;
			recordTable.reserve(prepared.recipes.size());
			auto bindingTable = prepared.bindings;
			std::vector<NativePBR::GpuTextureLocations> recipeLocations(prepared.recipes.size());
			std::vector<NativePBR::GpuTextureLocation> cubeLocations(prepared.recipes.size(),{NativePBR::kGpuMissingTexture,0u});
			for (auto& locations : recipeLocations)
				for (auto& location : locations) location = { NativePBR::kGpuMissingTexture, 0 };
			// Retain valid previously acquired roles before new allocations consume the pool.
			for (uint32_t pass=0; pass<4u; ++pass) {
				const bool specialized=(pass&1u)!=0u, reuseOnly=pass<2u;
				for (size_t recipeIndex = 0; recipeIndex < prepared.recipes.size(); ++recipeIndex) {
					const auto& recipe = prepared.recipes[recipeIndex];
					auto& locations = recipeLocations[recipeIndex];
					const auto base = NativePBR::GpuBaseRequestedTextureRoles(recipe);
					if (recipe.issues & (NativePBR::InvalidSnapshot | NativePBR::InvalidTexturePath | NativePBR::MissingRequiredTextures)) continue;
					const auto requested = specialized ? (NativePBR::GpuIndependentSpecializedTextureRoles(recipe)|NativePBR::GpuLegacyCubeRequested(recipe)) : base;
					if (specialized) {
						bool baseReady = true;
						for (size_t i = 0; i < locations.size(); ++i)
							if ((base & (1u << i)) && locations[i][0] == NativePBR::kGpuMissingTexture) baseReady = false;
						if (!baseReady) {
							for (size_t i = 0; i < locations.size(); ++i)
								if (!reuseOnly && (requested & (1u << i))) ++result->specializedBlockedByBase;
							continue;
						}
					}
					for (size_t role = 0; role <= locations.size(); ++role) {
						if (!(requested & (1u << role))) continue;
						const bool cube=role==locations.size();
						auto& location=cube?cubeLocations[recipeIndex]:locations[role];
						if (specialized && !reuseOnly) {
							++result->specializedRequested;
							if (!cube) ++result->specializedRoleRequested[role];
						}
						if (location[0]!=NativePBR::kGpuMissingTexture) {
							if (specialized && !reuseOnly) { ++result->specializedResident; if (!cube) ++result->specializedRoleResident[role]; }
							continue;
						}
						const auto& path = cube?recipe.legacyCubeCanonicalPath:recipe.textures[role].canonicalPath;
						const auto interpretation=cube?NativePBR::TextureInterpretation::DataLinear:recipe.textures[role].interpretation;
						const bool allowBc4 = !cube && NativePBR::GpuIndependentAcceptsRedOnlyTexture(recipe, static_cast<NativePBR::TextureRole>(role)) &&
							interpretation == NativePBR::TextureInterpretation::DataLinear;
						const auto failureKey=path+(cube?"|cube":"|2d");
						if (path.empty() || failed.contains(failureKey) || (!allowBc4 && invalidBc4.contains(path))) continue;
						const auto rejectBc4 = [&] {
							if (invalidBc4.insert(path).second) {
								const char* reason = interpretation == NativePBR::TextureInterpretation::ColorSrgb ?
									"no compatible sRGB view" : "BC4 lacks required material channels";
								++result->failedTextures;
								++result->failureReasons[reason];
								if (result->failedExamples.size() < 32) result->failedExamples.emplace_back(path, reason);
							}
						};
						auto found = indices.find(path);
						if (found == indices.end()) {
							if (indices.size() >= NativePBR::kGpuTexturePoolCapacity) {
								failed.insert(failureKey); ++result->failedTextures; ++result->failureReasons["descriptor capacity"];
								if (result->failedExamples.size() < 32) result->failedExamples.emplace_back(path, "descriptor capacity");
								continue;
							}
							std::shared_ptr<const Texture> texture;
							if (const auto old = previous.find(path); old != previous.end() && old->second && old->second->resource && old->second->arraySize==(cube?6u:1u)) {
								winrt::com_ptr<ID3D12Device> textureDevice;
								if (SUCCEEDED(old->second->resource->GetDevice(IID_PPV_ARGS(textureDevice.put()))) && textureDevice.get() == device) {
									std::error_code ec;
									const auto filename = Util::JoinRelativePath("Data", std::filesystem::path(path));
									const auto size = std::filesystem::file_size(filename, ec);
									if (old->second->archiveBacked && ec == std::errc::no_such_file_or_directory) {
										// Archive load order is immutable during the running game session.
										texture = old->second;
										++result->reusedTextures;
									} else if (!old->second->archiveBacked && !ec && size == old->second->fileBytes) {
										const auto stamp = std::filesystem::last_write_time(filename, ec);
										if (!ec && stamp == old->second->fileStamp) {
											texture = old->second;
											++result->reusedTextures;
										}
									}
								}
							}
							if (texture && texture->format == DXGI_FORMAT_BC4_UNORM && !allowBc4) {
								rejectBc4();
								continue;
							}
							std::string reason;
							bool incompatibleBc4 = false;
							if (!texture) {
								texture = AcquireSharedTexture(device, path, cube, !reuseOnly, reason);
								if (texture) ++result->reusedTextures;
							}
							if (reuseOnly && !texture) continue;
							if (texture && texture->format == DXGI_FORMAT_BC4_UNORM && !allowBc4) {
								rejectBc4();
								continue;
							}
							if (reason == "native texture pending" || reason == "native texture admission deferred" ||
									reason == "DXGI upload budget" || reason == "source budget" || reason == "system texture memory budget" || reason == "GPU allocation/upload setup")
								result->textureRequestsPending = true;
							if (!texture) {
								if (incompatibleBc4) {
									rejectBc4();
									continue;
								}
								failed.insert(failureKey);
								++result->failedTextures;
								if (reason.empty()) reason = "unknown texture failure";
								++result->failureReasons[reason];
								if (result->failedExamples.size() < 32) result->failedExamples.emplace_back(path, reason);
								continue;
							}
							const uint32_t pool = uint32_t(indices.size());
							write(pool, texture.get(), false);
							if (DirectX::MakeSRGB(texture->format) != texture->format)
								write(pool + NativePBR::kGpuTexturePoolCapacity, texture.get(), true);
							result->textureBytes += texture->bytes;
							if (texture->archiveBacked) ++result->archiveTextures;
							result->poolTextures.push_back(texture);
							result->textures.emplace(path, std::move(texture));
							found = indices.emplace(path, pool).first;
						} else {
							++result->sharedTextureReferences;
						}
						const auto& resident=result->poolTextures[found->second];
						if (resident->arraySize!=(cube?6u:1u)) {
							if(failed.insert(failureKey).second) { ++result->failedTextures; ++result->failureReasons["texture dimension mismatch"]; }
							continue;
						}
						const auto format = resident->format;
						if (format == DXGI_FORMAT_BC4_UNORM && !allowBc4) {
							rejectBc4();
							continue;
						}
						if (interpretation == NativePBR::TextureInterpretation::ColorSrgb && DirectX::MakeSRGB(format) == format) {
							if (invalidSrgb.insert(path).second) {
								++result->failedTextures;
								++result->failureReasons["no compatible sRGB view"];
								if (result->failedExamples.size() < 32) result->failedExamples.emplace_back(path, "no compatible sRGB view");
							}
							continue;
						}
						location = { NativePBR::GpuTextureDescriptorIndex(found->second, interpretation), 0 };
						if (specialized && !reuseOnly) {
							++result->specializedResident;
							if (!cube) ++result->specializedRoleResident[role];
						}
					}
				}
			}
			for (size_t recipeIndex = 0; recipeIndex < prepared.recipes.size(); ++recipeIndex) {
				const auto& recipe = prepared.recipes[recipeIndex];
				auto record = NativePBR::PackGpuMaterialRecord(recipe, recipeLocations[recipeIndex], cubeLocations[recipeIndex][0]);
				const uint32_t index = uint32_t(recordTable.size());
				recordTable.push_back(record);
				result->hasMeshVariation |= (record.controls[1] & NativePBR::kGpuMeshVariationEligible) != 0u;
				result->hasAuthoredEnvironment |= (record.controls[1] & NativePBR::kGpuLegacyEnvironmentDeclared) != 0u;
				const uint32_t required = NativePBR::GpuBaseRequestedTextureRoles(recipe);
				if ((record.controls[0] & required) == required &&
					!(recipe.issues & (NativePBR::InvalidSnapshot | NativePBR::InvalidTexturePath | NativePBR::MissingRequiredTextures))) {
					ready.emplace(recipe.identity, index);
					++result->residentRecipes;
					if (recipe.parameters.nativeOpaqueIceReplacement) {
						++result->opaqueIceRecipes;
						for (const auto& texture : recipe.textures)
							if (!texture.canonicalPath.empty()) ++result->opaqueIceOmittedRoleReferences;
					}
				} else if (!(recipe.issues & (NativePBR::InvalidSnapshot | NativePBR::InvalidTexturePath))) {
					missingBaseTextures.insert(recipe.identity);
				}
			}
			for (size_t i = 0; i < bindingTable.size(); ++i) {
				auto& binding = bindingTable[i];
				const uint64_t identity = uint64_t(binding.identity[0]) | (uint64_t(binding.identity[1]) << 32);
				const auto it = ready.find(identity);
				if (it == ready.end()) {
					if (missingBaseTextures.contains(identity))
						binding.flags |= MaterialFrameContract::kMissingBaseTexturesBinding;
					continue;
				}
				const auto& source = sources[i];
				if (!source.valid) continue;
				const auto& recipe = prepared.recipes[it->second];
				const uint64_t revision = uint64_t(binding.revision[0]) | (uint64_t(binding.revision[1]) << 32);
				if (recipe.revision != revision) continue;
				binding.materialIndex = it->second;
				using F = RE::BSShaderProperty::EShaderPropertyFlag;
				const auto flags = source.authoredFlags;
				binding.flags = source.hasVertexColor && (flags & (uint64_t(1) << 37)) ? NativePBR::kGpuDrawUsesVertexColor : 0;
				const bool authoredProjectedUv = (flags & static_cast<uint64_t>(F::kProjectedUV)) != 0;
				const bool projectedUv = authoredProjectedUv || (source.observedFlags & static_cast<uint64_t>(F::kProjectedUV)) != 0;
				const bool projectionKnown = projectedUv || !source.hasMaterialObject;
				if (recipe.parameters.nativeOpaqueIceReplacement) {
					// CPU and shader consume the same immutable recipe policy.
					// Scene bindings are admitted only by independent scene evidence;
					// raster-only replacements are never copied into scene tables.
					NativePBR::ScreenSurfaceCapability capability{};
					result->surfaceCapabilities.Observe(recipe, capability, false);
					continue;
				}
				auto capability = NativePBR::ClassifyScreenSurface(recipe, projectedUv, true, projectionKnown);
				if (source.rasterTechniqueLimited) capability.issues |= NativePBR::ScreenUnknownMetadata;
				constexpr uint32_t coat = uint32_t(PBRFlags::TwoLayer);
				constexpr uint32_t interlayer = uint32_t(PBRFlags::InterlayerParallax);
				// Coat admission is independent of unrelated authored lobes.
				const auto authoredMap = [&](NativePBR::TextureRole role) {
					return !recipe.textures[static_cast<size_t>(role)].canonicalPath.empty();
				};
				const auto residentMap = [&](NativePBR::TextureRole role) {
					return (recordTable[it->second].controls[0] & NativePBR::TextureRoleBit(role)) != 0;
				};
				// Native displacement is evaluated before shading. Admit only resident tangent-space height fields.
				const bool layeredHeight = (recipe.parameters.pbrFlags & interlayer) &&
					recipe.parameters.kind == NativePBR::MaterialKind::Mesh && recipe.parameters.displacementScale > 0.0f;
				// Original raster projection and displacement can coexist. Keep the
				// secondary route conservative until its projection parity is verified.
				const bool displacementAllowed = !projectedUv || rasterLocal;
				if (displacementAllowed && NativePBR::SupportsOpaqueParallax(recipe) && residentMap(NativePBR::TextureRole::Displacement))
					binding.flags |= MaterialFrameContract::kParallaxReadyBinding;
				// Fuzz may coexist with thin or non-thin subsurface scattering.
				// Foliage can evaluate diagnostic radiance, but retains the feature limitation until live deformation is available.
				constexpr uint32_t fuzz = uint32_t(PBRFlags::Fuzz);
				constexpr uint32_t subsurface = uint32_t(PBRFlags::Subsurface);
				constexpr uint32_t thin = uint32_t(PBRFlags::ThinSurface);
				constexpr uint32_t foliage = uint32_t(PBRFlags::Foliage);
				constexpr uint32_t supportedScattering = fuzz | subsurface | thin | foliage;
				const bool foliageActive = (capability.activeFlags & foliage) != 0;
				const bool scatterMapsReady = !(capability.activeFlags & (subsurface | thin | foliage)) ||
					!authoredMap(NativePBR::TextureRole::Features0) || residentMap(NativePBR::TextureRole::Features0);
				const bool fuzzReady = (capability.activeFlags & fuzz) && !(capability.activeFlags & ~supportedScattering) &&
					scatterMapsReady &&
					recipe.parameters.kind == NativePBR::MaterialKind::Mesh &&
					(!authoredMap(NativePBR::TextureRole::Features1) || residentMap(NativePBR::TextureRole::Features1)) &&
					(!recipe.parameters.fuzzRoughnessTexture || residentMap(NativePBR::TextureRole::Displacement));
				if (fuzzReady) {
					binding.flags |= MaterialFrameContract::kFuzzReadyBinding;
					if (!foliageActive) capability.issues &= ~(NativePBR::ScreenPbrFeatures | NativePBR::ScreenFeatureTextures);
					// A packed roughness-only map is not active displacement.
					if (recipe.parameters.fuzzRoughnessTexture && recipe.parameters.displacementScale == 0.0f)
						capability.issues &= ~NativePBR::ScreenDisplacement;
				}
				const bool subsurfaceReady = (capability.activeFlags & subsurface) && !(capability.activeFlags & ~(subsurface | fuzz)) &&
					(!(capability.activeFlags & fuzz) || fuzzReady) &&
					(!authoredMap(NativePBR::TextureRole::Features0) || residentMap(NativePBR::TextureRole::Features0));
				if (subsurfaceReady) {
					binding.flags |= MaterialFrameContract::kSubsurfaceReadyBinding;
					capability.issues &= ~(NativePBR::ScreenPbrFeatures | NativePBR::ScreenFeatureTextures);
				}
				const bool thinReady = (capability.activeFlags & (thin | foliage)) && !(capability.activeFlags & ~supportedScattering) &&
					(!(capability.activeFlags & fuzz) || fuzzReady) &&
					(!authoredMap(NativePBR::TextureRole::Features0) || residentMap(NativePBR::TextureRole::Features0));
				if (thinReady) {
					binding.flags |= MaterialFrameContract::kThinSurfaceReadyBinding;
					if (foliageActive) {
						binding.flags |= MaterialFrameContract::kFoliageReadyBinding;
						capability.issues |= NativePBR::ScreenPbrFeatures;
					} else capability.issues &= ~(NativePBR::ScreenPbrFeatures | NativePBR::ScreenFeatureTextures);
				}
				const bool coatReady = (capability.activeFlags & coat) &&
					(!authoredMap(NativePBR::TextureRole::Features0) || residentMap(NativePBR::TextureRole::Features0)) &&
					(!authoredMap(NativePBR::TextureRole::Features1) || residentMap(NativePBR::TextureRole::Features1)) &&
					(!(capability.activeFlags & uint32_t(PBRFlags::CoatNormal)) || residentMap(NativePBR::TextureRole::Features1));
				if (coatReady) {
					binding.flags |= MaterialFrameContract::kCoatReadyBinding;
					if (layeredHeight && displacementAllowed && residentMap(NativePBR::TextureRole::Displacement)) binding.flags |= MaterialFrameContract::kParallaxReadyBinding;
					// Only clear the legacy aggregate limitation for a coat-only recipe.
					if (!(capability.activeFlags & ~(coat | uint32_t(PBRFlags::ColoredCoat) | uint32_t(PBRFlags::CoatNormal) | interlayer)))
						capability.issues &= ~(NativePBR::ScreenPbrFeatures | NativePBR::ScreenFeatureTextures);
				}
				if (capability.issues == NativePBR::ScreenProjection && !(flags & (uint64_t(1) << 12)))
					binding.flags |= MaterialFrameContract::kSecondaryProjectionBinding;
				if ((binding.flags & MaterialFrameContract::kParallaxReadyBinding) && !(flags & (uint64_t(1) << 12))) {
					capability.issues &= ~NativePBR::ScreenDisplacement;
					if (!projectedUv && !(capability.issues & ~(NativePBR::ScreenDisplacement))) binding.flags |= MaterialFrameContract::kSecondaryParallaxBinding;
				}
				// A complete base recipe and separately acquired v2 property evidence
				// can shade a secondary hit even if one optional lobe is missing.
				// Do not reinterpret unknown metadata, unresolved projection, hair
				// or glint as supported ray material response.
				constexpr uint32_t independentFlags=uint32_t(PBRFlags::Subsurface)|uint32_t(PBRFlags::TwoLayer)|
					uint32_t(PBRFlags::ColoredCoat)|uint32_t(PBRFlags::InterlayerParallax)|uint32_t(PBRFlags::CoatNormal)|
					uint32_t(PBRFlags::Fuzz)|uint32_t(PBRFlags::ThinSurface);
				const uint32_t authored=recipe.parameters.pbrFlags;
				constexpr uint32_t independentIssues=NativePBR::ScreenPbrFeatures|NativePBR::ScreenFeatureTextures|NativePBR::ScreenDisplacement;
				if (!projectedUv && !(flags & (uint64_t(1)<<12)) && !source.rasterTechniqueLimited &&
					recipe.parameters.kind==NativePBR::MaterialKind::Mesh && recipe.parameters.textureSetParametersResolved &&
					(authored&independentFlags)!=0u && !(authored&~independentFlags) &&
					!recipe.parameters.glint.enabled && !recipe.parameters.projectedGlint.enabled &&
					!(capability.issues&~independentIssues))
					binding.flags |= MaterialFrameContract::kSecondaryV2Binding;
				result->surfaceCapabilities.Observe(recipe, capability, authoredProjectedUv);
				if (capability.issues) {
					binding.flags |= MaterialFrameContract::kBaseOnlyBinding;
					++result->baseOnlyBindings;
				}
				const auto& normalPath = prepared.recipes[it->second].textures[1].canonicalPath;
				if (const auto normal = result->textures.find(normalPath); normal != result->textures.end() &&
					normal->second->format == DXGI_FORMAT_BC5_UNORM) binding.flags |= 1u << 8;
				if (flags & (uint64_t(1) << 12)) binding.flags |= 1u << 9;
			}
			result->exactBaseCandidates.resize(bindingTable.size());
			result->rasterMaterialIndices.resize(bindingTable.size(), UINT32_MAX);
			result->bindingResidentRoles.resize(bindingTable.size(),0u);
			result->bindingNeedsTextureRetry.resize(bindingTable.size(),0u);
			for (size_t i = 0; i < bindingTable.size(); ++i) {
				const auto& binding = bindingTable[i];
				result->rasterMaterialIndices[i] = binding.materialIndex;
				if (binding.materialIndex<recordTable.size()) {
					const auto& recipe=prepared.recipes[binding.materialIndex];
					const uint32_t roles=recordTable[binding.materialIndex].controls[0];
					const uint32_t requested=NativePBR::GpuBaseRequestedTextureRoles(recipe) | NativePBR::GpuIndependentSpecializedTextureRoles(recipe) | NativePBR::GpuLegacyCubeRequested(recipe);
					result->bindingResidentRoles[i]=roles;
					result->bindingNeedsTextureRetry[i]=(roles&requested)!=requested;
				} else if (binding.flags & MaterialFrameContract::kMissingBaseTexturesBinding) {
					result->bindingNeedsTextureRetry[i]=1u;
				}
				result->exactBaseCandidates[i] = binding.materialIndex != UINT32_MAX &&
					!(binding.flags & (MaterialFrameContract::kBaseOnlyBinding | MaterialFrameContract::kMissingBaseTexturesBinding));
				// Complete scene bindings carry their own admission evidence. The
				// primary evaluator must not need a raster-owned material recipe.
				if (result->exactBaseCandidates[i] && !result->bindingNeedsTextureRetry[i] && binding.materialIndex<recordTable.size())
					bindingTable[i].flags |= MaterialFrameContract::kSceneMaterialCompleteBinding;
			}
			result->recordCount = uint32_t(recordTable.size());
			// A zero-recipe raster frame still publishes its invalid binding rows.
			// The backing dummy record is never addressable by a valid binding.
			if (recordTable.empty()) recordTable.emplace_back();
			result->records = Table(device, recordTable);
			result->bindings = Table(device, bindingTable);
			return result;
		}

		// One binding per raster material ordinal, independent of TLAS indexing.
		static std::shared_ptr<NativeMaterialEvaluation> PrepareRasterBindings(ID3D12Device* device,
			std::span<const std::shared_ptr<const DX12::PreparedMaterialSource>> materials, uint64_t revision,
			std::shared_ptr<const NativePBR::MaterialCatalogSnapshot> catalogOwner, const NativeMaterialEvaluation* seed,
			const TextureCache& previous, std::vector<Upload>& uploads, const NativeMaterialEvaluation* previousRaster = nullptr)
		{
			ZoneScopedN("NativePBR::CompileChangedRasterSources");
			const auto* catalog = catalogOwner.get();
			static std::atomic<uint64_t> nextIdentity{1};
			std::vector<std::shared_ptr<const RasterRecipeSource>> compiledRows(materials.size());
			std::unordered_map<const DX12::PreparedMaterialSource*, std::shared_ptr<const RasterRecipeSource>> retained;
			std::unordered_multimap<std::string_view, std::shared_ptr<const RasterRecipeSource>> byTexture;
			if (previousRaster && previousRaster->rasterRecipeCatalog == catalogOwner)
				for (const auto& row : previousRaster->rasterRecipes) if (row && row->source) {
					retained.emplace(row->source.get(), row);
					byTexture.emplace(row->source->texturePaths[0], row);
				}
			uint32_t reusedSources = 0;
			PreparedMaterialFrame prepared;
			prepared.geometryRevision = revision; // allocator generation for this independent table
			// Keep invalid backing storage for an empty source table; no source
			// ordinal can address it and the published source count remains zero.
			const auto backingRows = std::max<size_t>(materials.size(), 1u);
			prepared.bindings.resize(backingRows, NativePBR::PackGpuDrawBinding(0, 0, UINT32_MAX, 0));
			std::vector<BindingSource> sources(backingRows);
			// Eight layer binding indices, base layer count, three reserved words.
			// Ordinary rows have count zero. This private table is not raster ABI v6.
			std::vector<std::array<uint32_t, 12>> landscapeRows(backingRows);
			for (auto& row : landscapeRows) {
				row.fill(UINT32_MAX);
				row[8] = row[9] = row[10] = row[11] = 0u;
			}
			using F = RE::BSShaderProperty::EShaderPropertyFlag;
			for (size_t i = 0; i < materials.size(); ++i) {
				if (!materials[i]) continue;
				const auto& source = *materials[i];
				std::shared_ptr<const RasterRecipeSource> cached;
				if (const auto found = retained.find(materials[i].get()); found != retained.end()) cached = found->second;
				if (!cached) {
					const auto range = byTexture.equal_range(source.texturePaths[0]);
					for (auto row = range.first; row != range.second; ++row)
						if (*row->second->source == source) { cached = row->second; break; }
				}
				std::shared_ptr<RasterRecipeSource> changed;
				if (cached) { compiledRows[i] = cached; ++reusedSources; }
				else {
					changed = std::make_shared<RasterRecipeSource>();
					changed->source = materials[i];
					changed->recipes.resize(source.rasterLandscapeLayers == 6u ? 8u : 1u);
					changed->identity = nextIdentity.fetch_add(8, std::memory_order_relaxed);
					compiledRows[i] = changed;
				}
				const auto sourceIdentity = compiledRows[i]->identity;
				// Effect uses its draw-local typed transfer evaluator, not a Lighting recipe.
				if (source.rasterEffect) continue;
				if (source.rasterLandscapeLayers == 6u && source.clampMode >= 0 && source.clampMode <= 3) {
					auto& row = landscapeRows[i];
					row[8] = 6u;
					row[10] = source.rasterLandscapeDisableVertexColors ? 1u : 0u;
					row[11] = source.rasterLandscapeVariationFlags;
					for (uint32_t layer = 0; layer < 8u; ++layer) {
						if (std::isfinite(source.rasterLandscapeSnow[layer]) && source.rasterLandscapeSnow[layer] > 0.0f) row[9] |= 1u << layer;
						const auto& paths = source.rasterLandscapeTextures[layer];
						if (paths[0].empty() || paths[1].empty()) continue;
						if (!cached) {
							NativePBR::MaterialData material;
							material.nativeIceProfile = catalog && !source.rasterLandscapeEditorIds[layer].empty() ?
								catalog->FindIceProfile(source.rasterLandscapeEditorIds[layer]) : 0u;
							// Terrain coordinates are the fixed world landscape, not a mover.
							material.nativeStationaryIceCoordinates=material.nativeIceProfile>=2u;
							material.legacyMaterial = true;
							if (source.rasterLandscapeTerrainHelper)
								material.texturePaths[4] = source.rasterLandscapePbrPaths[layer][1];
							material.clampMode = uint32_t(source.clampMode);
							material.uvOffsetScale[0] = material.uvOffsetScale[1] = source.uvTransform;
							material.texturePaths[0] = paths[0];
							material.texturePaths[1] = paths[1];
							// Match the exact seasonal TXST, including borrowed seam layers.
							// A configured PBR layer must never silently become a legacy layer.
							const auto* config = catalog && !source.rasterLandscapeEditorIds[layer].empty() ?
								catalog->FindTextureSet(source.rasterLandscapeEditorIds[layer]) : nullptr;
							if (config) {
								material.legacyMaterial = false;
								material.texturePaths[2] = source.rasterLandscapePbrPaths[layer][0];
								material.texturePaths[4] = source.rasterLandscapePbrPaths[layer][1];
								material.roughnessScale = config->roughnessScale;
								material.displacementScale = config->displacementScale;
								material.specularLevel = config->specularLevel;
								material.textureSetParametersResolved = true;
								material.glint = NativePBR::InterpretGlint(config->glintParameters);
							}
							material.texturePathsComplete = true;
							const auto identity = (uint64_t(3) << 62) | (sourceIdentity + layer);
							changed->recipes[layer] = NativePBR::CompileRecipe({identity, 1u, std::move(material)});
						}
						const auto& recipe = compiledRows[i]->recipes[layer];
						if (!recipe) continue;
						const auto identity = recipe->identity;
						row[layer] = uint32_t(prepared.bindings.size());
						prepared.bindings.push_back(NativePBR::PackGpuDrawBinding(identity, recipe->revision, UINT32_MAX, 0));
						// Terrain uses the raw world-space tangent basis. Do
						// not interpret vanilla snow/specular markers as PBR lobes.
						sources.push_back({ 0u, 0u, true, false, false, true });
						prepared.recipes.push_back(*recipe);
					}
					continue;
				}
				if (!source.authoredShaderFlags &&
					(source.observedShaderFlags & static_cast<uint64_t>(F::kMenuScreen))) continue;
				const auto flags = source.authoredShaderFlags.value_or(source.observedShaderFlags);
				const auto has = [flags](F flag) { return (flags & static_cast<uint64_t>(flag)) != 0; };
				const auto identity = (uint64_t(1) << 63) | sourceIdentity;
				if (!cached) changed->recipes[0] = CompilePreparedMeshRecipe(source, identity, 1u, catalog, source.rasterMaterialObjectEditorId, nullptr, nullptr, true);
				const auto& recipe = compiledRows[i]->recipes[0];
				if (!recipe) continue;
				sources[i] = { flags, source.observedShaderFlags, true, source.colorOffset != UINT32_MAX, !source.rasterMaterialObjectEditorId.empty(),
					source.rasterPbrGrass || has(F::kFace) || has(F::kHairTint) || has(F::kTreeAnim) || has(F::kVertexAlpha) ||
					(!source.authoredShaderFlags && has(F::kGlowMap)) };
				prepared.bindings[i] = NativePBR::PackGpuDrawBinding(identity, recipe->revision, UINT32_MAX, 0);
				prepared.recipes.push_back(*recipe);
			}
			auto result = PrepareForBindings(device, prepared, sources, previous, uploads, seed, true, true);
			if (result) {
				result->rasterSourceCount = uint32_t(materials.size());
				result->rasterRecipeCatalog = std::move(catalogOwner);
				result->rasterRecipes = std::move(compiledRows);
				result->reusedRasterSources = reusedSources;
				result->compiledRasterSources = uint32_t(materials.size()) - reusedSources;
				TracyPlot("NativePBR::CompiledRasterSources", int64_t(result->compiledRasterSources));
				TracyPlot("NativePBR::ReusedRasterSources", int64_t(reusedSources));
				// The landscape parent is not a material record; propagate each real layer's retry demand.
				for (size_t i=0; i<landscapeRows.size(); ++i) {
					const auto& row=landscapeRows[i];
					if (row[8]!=6u) continue;
					result->hasRasterLandscape=true;
					for (uint32_t layer=0; layer<8u; ++layer) {
						const auto bi=row[layer];
						if (bi<result->bindingNeedsTextureRetry.size())
							result->bindingNeedsTextureRetry[i]|=result->bindingNeedsTextureRetry[bi];
					}
				}
				result->rasterLandscapeRows = Table(device, landscapeRows);
				result->rasterLandscapeBindingRows=std::move(landscapeRows);
			}
			return result;
		}

		static void RecordUploads(ID3D12GraphicsCommandList* commands, const std::vector<Upload>& uploads, bool copyQueue = false)
		{
			for (const auto& upload : uploads) {
				for (uint32_t index=0; index<upload.texture->mips*upload.texture->arraySize; ++index) {
					const CD3DX12_TEXTURE_COPY_LOCATION destination(upload.texture->resource.get(), index);
					const CD3DX12_TEXTURE_COPY_LOCATION source(upload.staging.get(), upload.footprints[index]);
					commands->CopyTextureRegion(&destination, 0, 0, 0, &source, nullptr);
				}
				// COPY queue resources start in COMMON, promote to COPY_DEST and
				// decay back to COMMON after execution. Consumer SRVs promote only
				// after the upload fence completes.
				if (!copyQueue) {
					const auto barrier = CD3DX12_RESOURCE_BARRIER::Transition(upload.texture->resource.get(),
						D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
					commands->ResourceBarrier(1, &barrier);
				}
			}
		}
	};
}
