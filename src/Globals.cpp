#include "Globals.h"

#include "Utils/D3D.h"

#include "Deferred.h"
#include "Feature.h"
#include "Features/CSEditor.h"
#include "Features/CSUtility.h"
#include "Features/CloudRelight.h"
#include "Features/CloudShadows.h"
#include "Features/DX12/DX12Control.h"
#include "Features/DX12/DX12NativeScene.h"
#include "Features/DX12/DX12TaskScheduler.h"
#include "Features/DX12/DX12TextureRevision.h"
#include <d3d11_1.h>
#include "Features/NativeLLF/NativeLLF.h"
#include "Features/NativeCubemaps/NativeCubemaps.h"
#include "Features/NativeIBL/NativeIBL.h"
#include "Features/NativePBR/NativePBRFrameProducer.h"
#include "Features/DX12/DX12Resources.h"
#include "Features/DetailMaps.h"
#include "Features/DeveloperTools.h"
#include "Features/DynamicCubemaps.h"
#include "Features/Effects11.h"
#include "Features/ExponentialHeightFog.h"
#include "Features/ExtendedMaterials.h"
#include "Features/ExtendedTranslucency.h"
#include "Features/FoliageLighting.h"
#include "Features/FurShells.h"
#include "Features/GrassCollision.h"
#include "Features/GrassLighting.h"
#include "Features/GrassOptimizations.h"
#include "Features/HDRDisplay.h"
#include "Features/HairSpecular.h"
#include "Features/HorizonFix.h"
#include "Features/IBL.h"
#include "Features/InteriorSun.h"
#include "Features/LODBlending.h"
#include "Features/LODShadows.h"
#include "Features/LightLimitFix.h"
#include "Features/LinearLighting.h"
#include "Features/PerformanceOverlay.h"
#include "Features/PostProcessing.h"
#include "Features/ProceduralAurora.h"
#include "Features/ProceduralSun.h"
#include "Features/RainRefraction.h"
#include "Features/RemoteControl.h"
#include "Features/RenderDoc.h"
#include "Features/ReverseZ.h"
#include "Features/SceneManager.h"
#include "Features/SceneSelector.h"
#include "Features/ScreenSpaceGI.h"
#include "Features/ScreenSpaceShadows.h"
#include "Features/ScreenshotFeature.h"
#include "Features/Skin.h"
#include "Features/SkySync.h"
#include "Features/Skylighting.h"
#include "Features/SnowCover.h"
#include "Features/SnowDeformation.h"
#include "Features/SubsurfaceScattering.h"
#include "Features/TerrainBlending.h"
#include "Features/TerrainHelper.h"
#include "Features/TerrainShadows.h"
#include "Features/TerrainVariation.h"
#include "Features/TreeWind.h"
#include "Features/UnderwaterDepthOfField.h"
#include "Features/UnifiedWater.h"
#include "Features/Upscaling.h"
#include "Features/VR.h"
#include "Features/VanillaFresnel.h"
#include "Features/VolumetricLighting.h"
#include "Features/VolumetricShadows.h"
#include "Features/WaterEffects.h"
#include "Features/WetnessEffects.h"
#include "Features/Wind/Wind.h"
#include "HiZPyramid.h"
#include "Menu.h"
#include "ShaderCache.h"
#include "State.h"
#include "TruePBR.h"
#include "Utils/Game.h"

namespace globals
{
	namespace d3d
	{
		ID3D11Device* device = nullptr;
		ID3D11DeviceContext* context = nullptr;
		IDXGISwapChain* swapChain = nullptr;
	}

	namespace features
	{
		CloudShadows cloudShadows{};
		CloudRelight cloudRelight{};
		ProceduralSun proceduralSun{};
		DynamicCubemaps dynamicCubemaps{};
		VolumetricShadows volumetricShadows{};
		LODShadows lodShadows{};
		ExtendedMaterials extendedMaterials{};
		GrassCollision grassCollision{};
		GrassLighting grassLighting{};
		FoliageLighting foliageLighting{};
		GrassOptimizations grassOptimizations{};
		IBL ibl{};
		LightLimitFix lightLimitFix{};
		LinearLighting linearLighting{};
		LODBlending lodBlending{};
		HairSpecular hairSpecular{};
		HorizonFix horizonFix{};
		InteriorSun interiorSun{};
		FurShells furShells{};
		DetailMaps detailMaps{};
		RainRefraction rainRefraction{};
		ScreenSpaceGI screenSpaceGI{};
		ScreenSpaceShadows screenSpaceShadows{};
		Skylighting skylighting{};
		TerrainVariation terrainVariation{};
		SkySync skySync{};
		SubsurfaceScattering subsurfaceScattering{};
		TerrainBlending terrainBlending{};
		TerrainHelper terrainHelper{};
		TerrainShadows terrainShadows{};
		TreeWind treeWind{};
		UnifiedWater unifiedWater{};
		VanillaFresnel vanillaFresnel{};
		VolumetricLighting volumetricLighting{};
		VR vr{};
		WaterEffects waterEffects{};
		SceneSelector sceneSelector{};
		PerformanceOverlay performanceOverlay{};
		WetnessEffects wetnessEffects{};
		ExtendedTranslucency extendedTranslucency{};
		Upscaling upscaling{};
		HDRDisplay hdrDisplay{};
#if defined(ENABLE_EFFECTS11)
		Effects11 effects11{};
#endif
		DeveloperTools developerTools{};
		RenderDoc renderDoc{};
		RemoteControl remoteControl{};
		ScreenshotFeature screenshotFeature{};
		CSEditor csEditor{};
		CSUtility csUtility{};
		Wind wind{};
		ExponentialHeightFog exponentialHeightFog{};
		TruePBR truePBR{};
		SnowCover snowCover{};
		SnowDeformation snowDeformation{};
		Skin skin{};
		ReverseZ reverseZ{};
		PostProcessing postProcessing{};
		SceneManager sceneManager{};
		ProceduralAurora proceduralAurora{};
		DX12Control dx12Control{};
		DX12Resources dx12Resources{};
		DX12NativeScene dx12NativeScene{};
		NativeLLF::Producer nativeLLF{};
		NativeCubemaps::Producer nativeCubemaps{};
		NativeIBL::Producer nativeIBL{};
		NativePBR::FrameProducer nativePBR{};

		namespace llf
		{
			void** normalDepthBuffer = nullptr;
			void** readOnlyDepthBuffer = nullptr;
		}
	}

	namespace game
	{
		RE::BSGraphics::RendererShadowState* shadowState = nullptr;
		RE::BSGraphics::State* graphicsState = nullptr;
		RE::BSGraphics::Renderer* renderer = nullptr;
		RE::BSShaderManager::State* smState = nullptr;
		RE::TES* tes = nullptr;
		bool isVR = false;
		RE::MemoryManager* memoryManager = nullptr;
		RE::INISettingCollection* iniSettingCollection = nullptr;
		RE::INIPrefSettingCollection* iniPrefSettingCollection = nullptr;
		RE::GameSettingCollection* gameSettingCollection = nullptr;
		float* cameraNear = nullptr;
		float* cameraFar = nullptr;
		float* deltaTime = nullptr;
		RE::BSUtilityShader* utilityShader = nullptr;
		RE::PlayerCharacter* player = nullptr;
		RE::PlayerCamera* playerCamera = nullptr;
		RE::MenuTopicManager* menuTopicManager = nullptr;
		RE::Sky* sky = nullptr;
		RE::UI* ui = nullptr;
		RE::Calendar* calendar = nullptr;
		RE::ImageSpaceManager* imageSpaceManager = nullptr;
		bool* bEnableVolumetricLighting = nullptr;
		std::atomic<bool> quitGame{ false };

		RE::BSGraphics::PixelShader** currentPixelShader = nullptr;
		RE::BSGraphics::VertexShader** currentVertexShader = nullptr;
		REX::EnumSet<RE::BSGraphics::ShaderFlags, uint32_t>* stateUpdateFlags = nullptr;

		RE::Setting* bEnableLandFade = nullptr;
		RE::Setting* bShadowsOnGrass = nullptr;
		RE::Setting* shadowMaskQuarter = nullptr;

		REL::Relocation<ID3D11Buffer**> perFrame;
		REL::Relocation<RE::BSGraphics::BSShaderAccumulator**> currentAccumulator;

		D3D11_MAPPED_SUBRESOURCE* mappedFrameBuffer = nullptr;
		FrameBufferCache frameBufferCached{};

		int32_t* frameCounter = nullptr;
		int* viewWidth = nullptr;
		int* viewHeight = nullptr;
		bool* drawStereo = nullptr;
	}

	static void RefreshTES()
	{
		if (auto tes = RE::TES::GetSingleton())
			game::tes = tes;
	}

	namespace rtti
	{
		REL::Relocation<const RE::NiRTTI*> NiIntegerExtraDataRTTI;
		REL::Relocation<const RE::NiRTTI*> BSLightingShaderPropertyRTTI;
		REL::Relocation<const RE::NiRTTI*> BSEffectShaderPropertyRTTI;
		REL::Relocation<const RE::NiRTTI*> BSWaterShaderPropertyRTTI;
		REL::Relocation<const RE::NiRTTI*> NiParticleSystemRTTI;
		REL::Relocation<const RE::NiRTTI*> NiBillboardNodeRTTI;
		REL::Relocation<const RE::NiRTTI*> NiAlphaPropertyRTTI;
		REL::Relocation<const RE::NiRTTI*> NiSourceTextureRTTI;
		REL::Relocation<const RE::NiRTTI*> BSGrassShaderPropertyRTTI;
		REL::Relocation<const RE::NiRTTI*> BSMultiStreamInstanceTriShapeRTTI;
	}

	State* state = nullptr;
	Deferred* deferred = nullptr;
	Menu* menu = nullptr;
	SIE::ShaderCache* shaderCache = nullptr;
	SceneSettingsManager* sceneSettingsManager = nullptr;

	static Profiler profilerInstance;
	Profiler* profiler = &profilerInstance;
	static HiZPyramid hiZPyramidInstance;
	HiZPyramid* hiZPyramid = &hiZPyramidInstance;

	void OnInit()
	{
		shaderCache = &SIE::ShaderCache::Instance();
		state = State::GetSingleton();
		menu = Menu::GetSingleton();
		deferred = Deferred::GetSingleton();
		sceneSettingsManager = SceneSettingsManager::GetSingleton();
	}

	void ReInit()
	{
		{
			using namespace game;

			shadowState = RE::BSGraphics::RendererShadowState::GetSingleton();
			graphicsState = RE::BSGraphics::State::GetSingleton();
			renderer = RE::BSGraphics::Renderer::GetSingleton();
			smState = &RE::BSShaderManager::State::GetSingleton();
			isVR = REL::Module::IsVR();  // Init source of truth for globals::game::isVR
			iniSettingCollection = RE::INISettingCollection::GetSingleton();
			iniPrefSettingCollection = RE::INIPrefSettingCollection::GetSingleton();
			gameSettingCollection = RE::GameSettingCollection::GetSingleton();
			RefreshTES();
			cameraNear = (float*)(REL::RelocationID(517032, 403540).address() + 0x40);
			cameraFar = (float*)(REL::RelocationID(517032, 403540).address() + 0x44);
			deltaTime = (float*)REL::RelocationID(523660, 410199).address();

			currentPixelShader = GET_INSTANCE_MEMBER_PTR(currentPixelShader, shadowState);
			currentVertexShader = GET_INSTANCE_MEMBER_PTR(currentVertexShader, shadowState);
			stateUpdateFlags = GET_INSTANCE_MEMBER_PTR(stateUpdateFlags, shadowState);

			ui = RE::UI::GetSingleton();
			calendar = RE::Calendar::GetSingleton();
			perFrame = { REL::RelocationID(524768, 411384) };

			currentAccumulator = { REL::RelocationID(527650, 414600) };

			frameCounter = reinterpret_cast<int32_t*>(REL::RelocationID(525008, 411489).address());
			viewWidth = reinterpret_cast<int*>(REL::RelocationID(524978, 411459).address());
			viewHeight = reinterpret_cast<int*>(REL::RelocationID(524979, 411460).address());
			if (globals::game::isVR)
				drawStereo = &RE::BSGraphics::Renderer::GetDrawStereo();
		}

		{
			using namespace rtti;
			NiIntegerExtraDataRTTI = { RE::NiIntegerExtraData::Ni_RTTI };
			BSLightingShaderPropertyRTTI = { RE::BSLightingShaderProperty::Ni_RTTI };
			BSEffectShaderPropertyRTTI = { RE::BSEffectShaderProperty::Ni_RTTI };
			BSWaterShaderPropertyRTTI = { RE::BSWaterShaderProperty::Ni_RTTI };
			NiParticleSystemRTTI = { RE::NiParticleSystem::Ni_RTTI };
			NiBillboardNodeRTTI = { RE::NiBillboardNode::Ni_RTTI };
			NiAlphaPropertyRTTI = { RE::NiAlphaProperty::Ni_RTTI };
			NiSourceTextureRTTI = { RE::NiSourceTexture::Ni_RTTI };
			BSGrassShaderPropertyRTTI = { RE::BSGrassShaderProperty::Ni_RTTI };
			BSMultiStreamInstanceTriShapeRTTI = { RE::BSMultiStreamInstanceTriShape::Ni_RTTI };
		}

		d3d::device = Util::AsReal(game::renderer->GetRuntimeData().forwarder);
		d3d::context = Util::AsReal(game::renderer->GetRuntimeData().context);
		d3d::swapChain = Util::AsReal(game::renderer->GetRuntimeData().renderWindows->swapChain);
	}

	void OnDataLoaded()
	{
		using namespace game;
		RefreshTES();
		player = RE::PlayerCharacter::GetSingleton();
		playerCamera = RE::PlayerCamera::GetSingleton();
		menuTopicManager = RE::MenuTopicManager::GetSingleton();
		sky = RE::Sky::GetSingleton();
		calendar = RE::Calendar::GetSingleton();
		utilityShader = RE::BSUtilityShader::GetSingleton();
		imageSpaceManager = RE::ImageSpaceManager::GetSingleton();
		bEnableVolumetricLighting = &RE::BSGraphics::Renderer::GetVolumetricLightingEnabled();

		bEnableLandFade = iniSettingCollection->GetSetting("bEnableLandFade:Display");

		bShadowsOnGrass = RE::GetINISetting("bShadowsOnGrass:Display");
		shadowMaskQuarter = RE::GetINISetting("iShadowMaskQuarter:Display");
		Util::SceneTravel::CacheLocationDestinations();
	}

	void OnGameWindowClose()
	{
		game::quitGame = true;
		if (shaderCache)
			shaderCache->StopCompilation();
		DX12::ShutdownTaskScheduler();
	}

	namespace
	{
		template <typename T>
		void CopyMappedFrameBuffer(T& destination, const T& source)
		{
			static_assert(sizeof(T) % sizeof(__m128i) == 0);
			const auto* input = reinterpret_cast<const __m128i*>(&source);
			auto* output = reinterpret_cast<__m128i*>(&destination);
			if (reinterpret_cast<std::uintptr_t>(input) % alignof(__m128i) == 0) {
				for (size_t i = 0; i < sizeof(T) / sizeof(__m128i); ++i)
					_mm_storeu_si128(output + i, _mm_stream_load_si128(input + i));
			} else
				destination = source;
		}
	}

	/**
 * @brief Caches the current frame buffer data and clears the mapped pointer.
 *
 * Copies the contents of the mapped frame buffer into an internal cache and resets the mapped frame buffer pointer.
 */
	void CacheFramebuffer()
	{
		using namespace game;
		// Fix up the mapping itself: it is what the GPU reads, so a fixup applied only to the copy
		// below would never reach the shaders.
		const auto& fixupFeatures = Feature::GetFrameBufferFixupFeatures();
		if (globals::game::isVR) {
			auto& frameBufferVR = *reinterpret_cast<FrameBufferVR*>(mappedFrameBuffer->pData);
			for (auto* feature : fixupFeatures)
				feature->FixupMappedFrameBufferVR(frameBufferVR);
			CopyMappedFrameBuffer(frameBufferCached.vr, frameBufferVR);
		} else {
			auto& frameBuffer = *reinterpret_cast<FrameBuffer*>(mappedFrameBuffer->pData);
			for (auto* feature : fixupFeatures)
				feature->FixupMappedFrameBuffer(frameBuffer);
			CopyMappedFrameBuffer(frameBufferCached.nonVR, frameBuffer);
			if (globals::features::dx12Control.UsesExclusiveMaterials())
				globals::features::dx12NativeScene.ObserveWorldCamera(frameBufferCached.nonVR);
		}
		mappedFrameBuffer = nullptr;
	}

	/**
 * @brief Hooks the ID3D11DeviceContext::Map method to track mapping of the per-frame resource.
 *
 * Calls the original Map function and, if the mapped resource matches the current per-frame buffer, stores the mapped subresource pointer for later use.
 *
 * @return HRESULT Result of the original Map call.
 */
	struct ID3D11DeviceContext_Map
	{
		static HRESULT thunk(ID3D11DeviceContext* This, ID3D11Resource* pResource, UINT Subresource, D3D11_MAP MapType, UINT MapFlags, D3D11_MAPPED_SUBRESOURCE* pMappedResource)
		{
			HRESULT hr = func(This, pResource, Subresource, MapType, MapFlags, pMappedResource);
			if (hr == S_OK) {
				if (MapType!=D3D11_MAP_READ) DX12Native::TextureRevision::MarkWrite(pResource);
				if (*globals::game::perFrame.get() == pResource)
					globals::game::mappedFrameBuffer = pMappedResource;
			}
			return hr;
		}
		static inline REL::Relocation<decltype(thunk)> func;
	};

	/**
 * @brief Hooked implementation of ID3D11DeviceContext::Unmap that caches the frame buffer if applicable.
 *
 * If the resource being unmapped matches the current per-frame buffer and a mapped frame buffer is present, caches the frame buffer data before calling the original Unmap function.
 */
	struct ID3D11DeviceContext_Unmap
	{
		static void thunk(ID3D11DeviceContext* This, ID3D11Resource* pResource, UINT Subresource)
		{
			if (*globals::game::perFrame.get() == pResource && globals::game::mappedFrameBuffer) {
				CacheFramebuffer();
			}
			func(This, pResource, Subresource);
			DX12Native::TextureRevision::MarkWrite(pResource);
		}
		static inline REL::Relocation<decltype(thunk)> func;
	};

	/**
	 * @brief Hooked OMSetDepthStencilState — replaces DSS with stencil-enforcing version when VR stereo opt is active.
	 *
	 * vtable index 36 for ID3D11DeviceContext::OMSetDepthStencilState.
	 * When VRStereoOptimizations has written stencil marks, this hook transparently swaps
	 * the game's DSS for a modified version that adds a stencil NOT_EQUAL test, causing
	 * marked Eye 1 pixels to be skipped during normal rendering.
	 */
	struct ID3D11DeviceContext_OMSetDepthStencilState
	{
		static void thunk(ID3D11DeviceContext* This, ID3D11DepthStencilState* pDepthStencilState, UINT StencilRef)
		{
			if (globals::game::isVR) {
				auto& stereoOpt = globals::features::vr.stereoOpt;
				if (stereoOpt.loaded && stereoOpt.IsStencilActive()) {
					pDepthStencilState = stereoOpt.GetOrCreateModifiedDSS(pDepthStencilState);
					stereoOpt.NoteStencilSwap();
					StencilRef = 1;  // Must match the ref written by our stencil pass
				}
			}
			func(This, pDepthStencilState, StencilRef);
		}
		static inline REL::Relocation<decltype(thunk)> func;
	};

	/**
	 * @brief Hooked ClearDepthStencilView — blocks stencil clears when VR stereo opt stencil is active.
	 *
	 * vtable index 53 for ID3D11DeviceContext::ClearDepthStencilView.
	 * Prevents the game from clearing our stencil marks between the stencil write and
	 * the stereo overwrite blend pass by stripping the D3D11_CLEAR_STENCIL flag.
	 */
	struct ID3D11DeviceContext_ClearDepthStencilView
	{
		static void thunk(ID3D11DeviceContext* This, ID3D11DepthStencilView* pDepthStencilView, UINT ClearFlags, FLOAT Depth, UINT8 Stencil)
		{
			if (globals::game::isVR) {
				auto& stereoOpt = globals::features::vr.stereoOpt;
				if (stereoOpt.loaded && stereoOpt.IsStencilActive()) {
					// Only protect the main scene DSV — allow other DSVs to clear normally
					auto renderer = globals::game::renderer;
					auto& mainDepth = renderer->GetDepthStencilData().depthStencils[RE::RENDER_TARGETS_DEPTHSTENCIL::kMAIN];
					if (mainDepth.views[0]) {
						// Compare the DSV being cleared against the main scene DSV
						ID3D11Resource* clearRes = nullptr;
						ID3D11Resource* mainRes = nullptr;
						pDepthStencilView->GetResource(&clearRes);
						mainDepth.views[0]->GetResource(Util::AsW32(&mainRes));
						bool isMainDSV = (clearRes == mainRes);
						if (clearRes)
							clearRes->Release();
						if (mainRes)
							mainRes->Release();
						if (isMainDSV) {
							ClearFlags &= ~D3D11_CLEAR_STENCIL;
							if (ClearFlags == 0)
								return;
						}
					}
				}
			}
			func(This, pDepthStencilView, ClearFlags, Depth, Stencil);
		}
		static inline REL::Relocation<decltype(thunk)> func;
	};

	/**
 * @brief Installs hooks on the Map and Unmap methods of the provided D3D11 device context.
 *
 * This enables interception of resource mapping and unmapping operations for frame buffer caching.
 */
	struct ID3D11DeviceContext_DrawIndexedNativeInput
	{
		static void thunk(ID3D11DeviceContext* context, UINT count, UINT start, INT base)
		{
			if (context == globals::d3d::context && globals::state && globals::deferred && globals::deferred->deferredPass) {
				try { globals::features::dx12NativeScene.StampFullNativeIndexedDraw(count, start, base); }
				catch (...) { globals::features::dx12NativeScene.InvalidateNativeInputVisibility(); }
			}
			DX12Native::NativeForward::DrawScope forward;
			if (context == globals::d3d::context)
				globals::features::upscaling.nativeComposite.forward.BeginDraw(forward, context);
			func(context, count, start, base);
		}
		static inline REL::Relocation<decltype(thunk)> func;
	};

	struct NativeInputPSResources
	{
		static void thunk(ID3D11DeviceContext* c, UINT start, UINT count, ID3D11ShaderResourceView* const* views)
		{
			func(c,start,count,views);
			if (c==globals::d3d::context) globals::features::dx12NativeScene.ObserveNativeInputSourceViews(start,count,views);
		}
		static inline REL::Relocation<decltype(thunk)> func;
	};
	struct NativeInputPSBind
	{
		static void thunk(ID3D11DeviceContext* c, ID3D11PixelShader* ps, ID3D11ClassInstance* const* classes, UINT n)
		{
			func(c, ps, classes, n);
			if (c == globals::d3d::context) globals::features::dx12NativeScene.ObserveNativeInputPS(ps);
		}
		static inline REL::Relocation<decltype(thunk)> func;
	};
	struct NativeInputOMBind
	{
		static void thunk(ID3D11DeviceContext* c, UINT n, ID3D11RenderTargetView* const* views, ID3D11DepthStencilView* depth)
		{
			func(c, n, views, depth);
			if (c == globals::d3d::context) {
				globals::features::dx12NativeScene.ObserveNativeInputTargets(n, views, depth);
				globals::features::upscaling.nativeComposite.forward.ObserveTargets(n, views);
			}
		}
		static inline REL::Relocation<decltype(thunk)> func;
	};
	struct NativeInputOMUAVBind
	{
		static void thunk(ID3D11DeviceContext* c, UINT n, ID3D11RenderTargetView* const* views, ID3D11DepthStencilView* depth,
			UINT start, UINT count, ID3D11UnorderedAccessView* const* uavs, const UINT* initial)
		{
			func(c, n, views, depth, start, count, uavs, initial);
			if (c == globals::d3d::context) {
				globals::features::dx12NativeScene.ObserveNativeInputTargets(n, views, depth);
				globals::features::upscaling.nativeComposite.forward.ObserveTargets(n, views);
				if (uavs && count != D3D11_KEEP_UNORDERED_ACCESS_VIEWS)
					for (UINT i=0;i<count;++i) if (uavs[i]) { globals::features::dx12NativeScene.InvalidateNativeInputVisibility(); break; }
			}
		}
		static inline REL::Relocation<decltype(thunk)> func;
	};
	struct NativeInputBlendBind
	{
		static void thunk(ID3D11DeviceContext* c, ID3D11BlendState* blendState, const FLOAT factors[4], UINT mask)
		{
			func(c, blendState, factors, mask);
			if (c == globals::d3d::context) globals::features::dx12NativeScene.ObserveNativeInputBlend(blendState, mask);
		}
		static inline REL::Relocation<decltype(thunk)> func;
	};
	struct NativeInputDepthBind
	{
		static void thunk(ID3D11DeviceContext* c, ID3D11DepthStencilState* depthState, UINT stencil)
		{
			func(c, depthState, stencil);
			if (c == globals::d3d::context) globals::features::dx12NativeScene.ObserveNativeInputDepth(depthState);
		}
		static inline REL::Relocation<decltype(thunk)> func;
	};
	struct NativeInputTopologyBind
	{
		static void thunk(ID3D11DeviceContext* c, D3D11_PRIMITIVE_TOPOLOGY topology)
		{
			func(c, topology);
			if (c == globals::d3d::context) globals::features::dx12NativeScene.ObserveNativeInputTopology(topology);
		}
		static inline REL::Relocation<decltype(thunk)> func;
	};
	struct NativeInputIndexBind
	{
		static void thunk(ID3D11DeviceContext* c, ID3D11Buffer* buffer, DXGI_FORMAT format, UINT offset)
		{
			func(c, buffer, format, offset);
			if (c == globals::d3d::context) globals::features::dx12NativeScene.ObserveNativeInputIndexOffset(format, offset);
		}
		static inline REL::Relocation<decltype(thunk)> func;
	};
	struct NativeInputDraw
	{
		static void thunk(ID3D11DeviceContext* c, UINT count, UINT start)
		{
			if (c == globals::d3d::context) {
				try { globals::features::dx12NativeScene.StampFullNativeIndexedDraw(count, start, 0, false); }
				catch (...) { globals::features::dx12NativeScene.InvalidateNativeInputVisibility(); }
			}
			DX12Native::NativeForward::DrawScope forward;
			if (c == globals::d3d::context)
				globals::features::upscaling.nativeComposite.forward.BeginDraw(forward, c);
			func(c,count,start);
		}
		static inline REL::Relocation<decltype(thunk)> func;
	};
	struct NativeInputDrawIndexedInstanced
	{
		static void thunk(ID3D11DeviceContext* c, UINT count, UINT instances, UINT start, INT base, UINT first)
		{
			if (c == globals::d3d::context) {
				try { globals::features::dx12NativeScene.StampFullNativeIndexedDraw(count,start,base,true,instances,first); }
				catch (...) { globals::features::dx12NativeScene.InvalidateNativeInputVisibility(); }
			}
			DX12Native::NativeForward::DrawScope forward;
			if (c == globals::d3d::context)
				globals::features::upscaling.nativeComposite.forward.BeginDraw(forward, c);
			func(c,count,instances,start,base,first);
		}
		static inline REL::Relocation<decltype(thunk)> func;
	};
	struct NativeInputDrawInstanced
	{
		static void thunk(ID3D11DeviceContext* c, UINT count, UINT instances, UINT start, UINT first)
		{
			if (c == globals::d3d::context) {
				try { globals::features::dx12NativeScene.StampFullNativeIndexedDraw(count,start,0,false,instances,first); }
				catch (...) { globals::features::dx12NativeScene.InvalidateNativeInputVisibility(); }
			}
			DX12Native::NativeForward::DrawScope forward;
			if (c == globals::d3d::context)
				globals::features::upscaling.nativeComposite.forward.BeginDraw(forward, c);
			func(c,count,instances,start,first);
		}
		static inline REL::Relocation<decltype(thunk)> func;
	};
	struct NativeInputDrawAuto
	{
		static void thunk(ID3D11DeviceContext* c)
		{
			if (c == globals::d3d::context) {
				try { globals::features::dx12NativeScene.StampFullNativeIndexedDraw(0,0,0,false,1,0,true,true); }
				catch (...) { globals::features::dx12NativeScene.InvalidateNativeInputVisibility(); }
			}
			DX12Native::NativeForward::DrawScope forward;
			if (c == globals::d3d::context)
				globals::features::upscaling.nativeComposite.forward.BeginDraw(forward, c);
			func(c);
		}
		static inline REL::Relocation<decltype(thunk)> func;
	};
	struct NativeInputDrawIndexedIndirect
	{
		static void thunk(ID3D11DeviceContext* c, ID3D11Buffer* buffer, UINT offset)
		{
			if (c == globals::d3d::context) {
				try { globals::features::dx12NativeScene.StampFullNativeIndexedDraw(0,0,0,true,1,0,true); }
				catch (...) { globals::features::dx12NativeScene.InvalidateNativeInputVisibility(); }
			}
			DX12Native::NativeForward::DrawScope forward;
			if (c == globals::d3d::context)
				globals::features::upscaling.nativeComposite.forward.BeginDraw(forward, c);
			func(c,buffer,offset);
		}
		static inline REL::Relocation<decltype(thunk)> func;
	};
	struct NativeInputDrawIndirect
	{
		static void thunk(ID3D11DeviceContext* c, ID3D11Buffer* buffer, UINT offset)
		{
			if (c == globals::d3d::context) {
				try { globals::features::dx12NativeScene.StampFullNativeIndexedDraw(0,0,0,false,2,0,true); }
				catch (...) { globals::features::dx12NativeScene.InvalidateNativeInputVisibility(); }
			}
			DX12Native::NativeForward::DrawScope forward;
			if (c == globals::d3d::context)
				globals::features::upscaling.nativeComposite.forward.BeginDraw(forward, c);
			func(c,buffer,offset);
		}
		static inline REL::Relocation<decltype(thunk)> func;
	};
	struct NativeRevisionTextureCopyRegion
	{
		static void thunk(ID3D11DeviceContext* c, ID3D11Resource* dst, UINT sub, UINT x, UINT y, UINT z, ID3D11Resource* src, UINT ss, const D3D11_BOX* box)
		{
			DX12Native::TextureRevision::MarkWrite(dst);
			func(c,dst,sub,x,y,z,src,ss,box);
		}
		static inline REL::Relocation<decltype(thunk)> func;
	};
	struct NativeRevisionTextureCopy
	{
		static void thunk(ID3D11DeviceContext* c, ID3D11Resource* dst, ID3D11Resource* src)
		{
			DX12Native::TextureRevision::MarkWrite(dst);
			func(c,dst,src);
		}
		static inline REL::Relocation<decltype(thunk)> func;
	};
	struct NativeRevisionTextureUpdate
	{
		static void thunk(ID3D11DeviceContext* c, ID3D11Resource* dst, UINT sub, const D3D11_BOX* box, const void* data, UINT pitch, UINT depth)
		{
			DX12Native::TextureRevision::MarkWrite(dst);
			func(c,dst,sub,box,data,pitch,depth);
		}
		static inline REL::Relocation<decltype(thunk)> func;
	};
	struct NativeRevisionTextureResolve
	{
		static void thunk(ID3D11DeviceContext* c, ID3D11Resource* dst, UINT ds, ID3D11Resource* src, UINT ss, DXGI_FORMAT format)
		{
			DX12Native::TextureRevision::MarkWrite(dst);
			func(c,dst,ds,src,ss,format);
		}
		static inline REL::Relocation<decltype(thunk)> func;
	};
	struct NativeRevisionTextureCopyRegion1
	{
		static void thunk(ID3D11DeviceContext1* c, ID3D11Resource* dst, UINT sub, UINT x, UINT y, UINT z, ID3D11Resource* src, UINT ss, const D3D11_BOX* box, UINT flags)
		{
			DX12Native::TextureRevision::MarkWrite(dst);
			func(c,dst,sub,x,y,z,src,ss,box,flags);
		}
		static inline REL::Relocation<decltype(thunk)> func;
	};
	struct NativeRevisionTextureUpdate1
	{
		static void thunk(ID3D11DeviceContext1* c, ID3D11Resource* dst, UINT sub, const D3D11_BOX* box, const void* data, UINT pitch, UINT depth, UINT flags)
		{
			DX12Native::TextureRevision::MarkWrite(dst);
			func(c,dst,sub,box,data,pitch,depth,flags);
		}
		static inline REL::Relocation<decltype(thunk)> func;
	};
	struct NativeRevisionTextureDiscard
	{
		static void thunk(ID3D11DeviceContext1* c, ID3D11Resource* dst)
		{
			DX12Native::TextureRevision::MarkWrite(dst);
			func(c,dst);
		}
		static inline REL::Relocation<decltype(thunk)> func;
	};
	struct NativeRevisionTextureDiscardView
	{
		static void thunk(ID3D11DeviceContext1* c, ID3D11View* view)
		{
			DX12Native::TextureRevision::MarkView(view);
			func(c,view);
		}
		static inline REL::Relocation<decltype(thunk)> func;
	};
	struct NativeRevisionTextureClearView
	{
		static void thunk(ID3D11DeviceContext1* c, ID3D11View* view, const FLOAT color[4], const D3D11_RECT* rects, UINT count)
		{
			DX12Native::TextureRevision::MarkView(view);
			func(c,view,color,rects,count);
		}
		static inline REL::Relocation<decltype(thunk)> func;
	};
	struct NativeRevisionTextureDiscardView1
	{
		static void thunk(ID3D11DeviceContext1* c, ID3D11View* view, const D3D11_RECT* rects, UINT count)
		{
			DX12Native::TextureRevision::MarkView(view);
			func(c,view,rects,count);
		}
		static inline REL::Relocation<decltype(thunk)> func;
	};

	struct NativeInputExecuteList
	{
		static void thunk(ID3D11DeviceContext* c, ID3D11CommandList* list, BOOL restore)
		{
			if (c == globals::d3d::context) {
				globals::features::dx12NativeScene.ResetNativeInputBindingState();
				globals::features::upscaling.nativeComposite.forward.ResetBindings();
			}
			DX12Native::TextureRevision::InvalidateAll();
			func(c,list,restore);
		}
		static inline REL::Relocation<decltype(thunk)> func;
	};

	struct NativeInputClearRT
	{
		static void thunk(ID3D11DeviceContext* c, ID3D11RenderTargetView* view, const FLOAT color[4])
		{
			if (c == globals::d3d::context) globals::features::dx12NativeScene.ObserveNativeInputClear(view);
			func(c,view,color);
		}
		static inline REL::Relocation<decltype(thunk)> func;
	};
	struct NativeInputClearDepth
	{
		static void thunk(ID3D11DeviceContext* c, ID3D11DepthStencilView* view, UINT flags, FLOAT depth, UINT8 stencil)
		{
			if (c == globals::d3d::context && (flags & D3D11_CLEAR_DEPTH)) globals::features::dx12NativeScene.ObserveNativeInputClear(view);
			func(c,view,flags,depth,stencil);
		}
		static inline REL::Relocation<decltype(thunk)> func;
	};
	struct NativeInputClearState
	{
		static void thunk(ID3D11DeviceContext* c)
		{
			if (c == globals::d3d::context) {
				globals::features::dx12NativeScene.ResetNativeInputBindingState();
				globals::features::upscaling.nativeComposite.forward.ResetBindings();
			}
			func(c);
		}
		static inline REL::Relocation<decltype(thunk)> func;
	};

	void InstallD3DHooks(ID3D11DeviceContext* a_context)
	{
		stl::detour_vfunc<14, ID3D11DeviceContext_Map>(a_context);
		stl::detour_vfunc<15, ID3D11DeviceContext_Unmap>(a_context);
		if (globals::features::dx12Control.UsesExclusiveMaterials()) {
			stl::detour_vfunc<8, NativeInputPSResources>(a_context);
			stl::detour_vfunc<9, NativeInputPSBind>(a_context);
			stl::detour_vfunc<12, ID3D11DeviceContext_DrawIndexedNativeInput>(a_context);
			stl::detour_vfunc<13, NativeInputDraw>(a_context);
			stl::detour_vfunc<19, NativeInputIndexBind>(a_context);
			stl::detour_vfunc<20, NativeInputDrawIndexedInstanced>(a_context);
			stl::detour_vfunc<21, NativeInputDrawInstanced>(a_context);
			stl::detour_vfunc<24, NativeInputTopologyBind>(a_context);
			stl::detour_vfunc<33, NativeInputOMBind>(a_context);
			stl::detour_vfunc<34, NativeInputOMUAVBind>(a_context);
			stl::detour_vfunc<35, NativeInputBlendBind>(a_context);
			stl::detour_vfunc<36, NativeInputDepthBind>(a_context);
			stl::detour_vfunc<38, NativeInputDrawAuto>(a_context);
			stl::detour_vfunc<39, NativeInputDrawIndexedIndirect>(a_context);
			stl::detour_vfunc<40, NativeInputDrawIndirect>(a_context);
			stl::detour_vfunc<50, NativeInputClearRT>(a_context);
			stl::detour_vfunc<53, NativeInputClearDepth>(a_context);
			stl::detour_vfunc<58, NativeInputExecuteList>(a_context);
			stl::detour_vfunc<46, NativeRevisionTextureCopyRegion>(a_context);
			stl::detour_vfunc<47, NativeRevisionTextureCopy>(a_context);
			stl::detour_vfunc<48, NativeRevisionTextureUpdate>(a_context);
			stl::detour_vfunc<57, NativeRevisionTextureResolve>(a_context);
			winrt::com_ptr<ID3D11DeviceContext1> context1;
			if (SUCCEEDED(a_context->QueryInterface(IID_PPV_ARGS(context1.put())))) {
				stl::detour_vfunc<115, NativeRevisionTextureCopyRegion1>(context1.get());
				stl::detour_vfunc<116, NativeRevisionTextureUpdate1>(context1.get());
				stl::detour_vfunc<117, NativeRevisionTextureDiscard>(context1.get());
				stl::detour_vfunc<118, NativeRevisionTextureDiscardView>(context1.get());
				stl::detour_vfunc<132, NativeRevisionTextureClearView>(context1.get());
				stl::detour_vfunc<133, NativeRevisionTextureDiscardView1>(context1.get());
			}
			DX12Native::TextureRevision::InvalidateAll();
			DX12Native::TextureRevision::enabled.store(true,std::memory_order_release);
			stl::detour_vfunc<110, NativeInputClearState>(a_context);
		}

		// VR stereo optimization hooks: installed only when stereo reprojection is enabled at startup.
		// Changing stereoMode at runtime requires a restart; the UI communicates this to the user.
		if (globals::game::isVR && globals::features::vr.stereoOpt.settings.stereoMode != VRStereoOptimizations::StereoMode::Off) {
			// Do not re-add an OMSetRenderTargets (vfunc 33) UAV-inject hook: binding a UAV at
			// u7 alongside the 8 deferred MRTs disables early depth/stencil rejection (the perf
			// premise). Eye 1 is repaired by the depth-fill + G-buffer-fill passes instead.
			stl::detour_vfunc<36, ID3D11DeviceContext_OMSetDepthStencilState>(a_context);
			stl::detour_vfunc<53, ID3D11DeviceContext_ClearDepthStencilView>(a_context);
		}

		// Scene-fade overlay Draw(30) detour — skip the vtable patch unless PerfMode will actually
		// engage, to avoid a foreign-interop surface for other context-vfunc hookers. Same gate as the
		// size hook (ShouldEngagePerfMode), evaluated here at D3D init before IsHookActive() flips.
		if (globals::features::upscaling.ShouldEngagePerfMode())
			globals::features::upscaling.perfMode.InstallFadeOverlayHook(a_context);

		UnderwaterDepthOfField::InstallD3DHooks(a_context);
	}
}
