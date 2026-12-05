#include "NativeLLF.h"
#include "CSEditor/EditorWindow.h"

#include "Features/DX12/DX12Control.h"
#include "Features/DX12/DX12LightMath.h"
#include "Features/DX12/DX12LightSourceIdentity.h"
#include "Features/DX12/DX12Resources.h"
#include "Features/DX12/DX12NativeScene.h"
#include "Features/LightLimitFix.h"
#include "Features/LightLimitFix/Common.h"
#include "Features/LightLimitFix/RadiusMath.h"
#include "Features/LightLimitFix/ShadowCasterMath.h"
#include "Globals.h"
#include "RE/T/TESObjectLIGH.h"
#include "RE/T/TESObjectREFR.h"
#include "RE/T/TESWorldSpace.h"
#include "Utils/Game.h"
#include "State.h"
#include "ShaderCache.h"
#include "Features/DX12/DX12TaskScheduler.h"
#include "Util.h"
#include "Utils/PointLightFlags.h"

#include <Windows.h>

#include <algorithm>
#include <cmath>
#include <limits>
#include <ranges>
#include <numeric>
#include <tuple>
#include <utility>
#include "Utils/TracyZones.h"
#include <unordered_set>

namespace
{
	using NativeLLF::Policy::AuthoredLight;
	AuthoredLight ReadAuthoredLight(const RE::TESObjectLIGH& light)
	{
		auto result = NativeLLF::Policy::MakeAuthoredLight(light.formID,
			light.data.flags.any(static_cast<RE::TES_LIGHT_FLAGS>(LLFCommon::TES_LIGHT_FLAGS_EXT::kInverseSquare)),
			light.data.flags.any(RE::TES_LIGHT_FLAGS::kSpotlight, RE::TES_LIGHT_FLAGS::kSpotShadow),
			light.data.fallofExponent, light.data.fov,
			light.data.flags.any(static_cast<RE::TES_LIGHT_FLAGS>(LLFCommon::TES_LIGHT_FLAGS_EXT::kLinear)),
			light.data.flags.any(RE::TES_LIGHT_FLAGS::kSpotShadow, RE::TES_LIGHT_FLAGS::kHemiShadow, RE::TES_LIGHT_FLAGS::kOmniShadow));
		result.flickers = !light.GetNoFlicker();
		result.movementAmplitude = light.data.flickerMovementAmplitude;
		return result;
	}

	std::optional<AuthoredLight> ReadPlacedLight(uint32_t placed)
	{
		auto* reference = placed ? RE::TESForm::LookupByID<RE::TESObjectREFR>(placed) : nullptr;
		auto* base = reference ? reference->GetObjectReference() : nullptr;
		const auto* light = base ? base->As<RE::TESObjectLIGH>() : nullptr;
		return light ? std::optional{ReadAuthoredLight(*light)} : std::nullopt;
	}

	void ApplyInverseSquare(DX12Native::DirectPointLight& value, float fade, bool shadowCaster, float cutoff, float size)
	{
		value.inverseSquare = true;
		value.radius = ISLMath::CalculateRadius(fade * 4.0f, shadowCaster, cutoff, size);
		value.fadeZone = 1.0f / std::min(value.radius, ISLMath::FadeZoneBase);
		value.sourceRadius = std::sqrt(ISLMath::ScaledUnitsSq * 0.5f) * size;
		value.radiance *= 4.0f * ISLMath::ScaledUnitsSq;
	}
}

void NativeLLF::Producer::ObserveLightCreation(RE::NiLight* light, const RE::TESObjectLIGH& authored)
{
	if (!light || !globals::features::dx12Control.WantsMaterialPreparation())
		return;
	try {
		std::scoped_lock lock(metadataMutex);
		if (metadata.size() >= Policy::kMetadataCapacityMultiplier * DX12::kMaxPreparedLights && !metadata.contains(light)) {
			++metadataRejected;
			return;
		}
		metadata.insert_or_assign(light, MetadataEntry{RE::NiPointer<RE::NiLight>(light), ReadAuthoredLight(authored), metadataFrame});
	} catch (const std::exception& e) {
		logger::warn("[NativeLLF] Authored light observation failed: {}", e.what());
	}
}

void NativeLLF::Producer::BeginMetadataFrame()
{
	std::scoped_lock lock(metadataMutex);
	++metadataFrame;
	if (metadataFrame % Policy::kMetadataRetentionFrames == 0)
		std::erase_if(metadata, [&](const auto& entry) { return Policy::Expired(metadataFrame, entry.second.lastSeen); });
}

std::optional<NativeLLF::Policy::AuthoredLight> NativeLLF::Producer::FindMetadata(RE::NiLight* light, uint32_t placed)
{
	{
		std::scoped_lock lock(metadataMutex);
		if (auto it = metadata.find(light); it != metadata.end()) {
			it->second.lastSeen = metadataFrame;
			return it->second.authored;
		}
	}
	// Placed and attached sources can predate the creation hook. Retain the
	// successful authored snapshot with its live NiLight identity instead of
	// resolving the same TESForm and flags on every opaque dispatch.
	auto authored = ReadPlacedLight(placed);
	if (!authored && globals::features::lightLimitFix.loaded) {
		const auto id = PointLightFlags::GetRuntimeLightFormID(light);
		if (const auto* form = id ? RE::TESForm::LookupByID<RE::TESObjectLIGH>(id) : nullptr)
			authored = ReadAuthoredLight(*form);
	}
	if (!authored) return std::nullopt;
	std::scoped_lock lock(metadataMutex);
	if (auto it = metadata.find(light); it != metadata.end()) {
		it->second.lastSeen = metadataFrame;
		return it->second.authored;
	}
	if (metadata.size() < Policy::kMetadataCapacityMultiplier * DX12::kMaxPreparedLights)
		metadata.try_emplace(light, MetadataEntry{RE::NiPointer<RE::NiLight>(light), *authored, metadataFrame});
	return authored;
}

void NativeLLF::Producer::ResetSpatialInput()
{
    InvalidateInventory();
    preparedCache.store(nullptr, std::memory_order_release);
    directInputCacheHits.store(0, std::memory_order_relaxed);
    spatialInputCount = spatialOutputCount = 0;
    spatialPlanApplied = false;
}

std::shared_ptr<const NativeLLF::Producer::PreparedCache> NativeLLF::Producer::GetPreparedCache(std::shared_ptr<const DX12::Grid> grid)
{
	auto cached = preparedCache.load(std::memory_order_acquire);
	if (cached && (cached->grid == grid || (cached->grid && grid && cached->grid->resident == grid->resident &&
		cached->grid->predictiveResident == grid->predictiveResident)))
		return cached;
	auto next = std::make_shared<PreparedCache>();
	next->grid = std::move(grid);
	if (next->grid)
		next->lights = DX12Resources::CollectPreparedLights(*next->grid);
	next->authored.resize(next->lights.size());
	for (size_t i = 0; i < next->lights.size(); ++i) {
		const auto& light = next->lights[i];
		if (light.referenceID) next->authored[i] = ReadPlacedLight(light.referenceID);
	}
	preparedCache.store(next, std::memory_order_release);
	return next;
}

void NativeLLF::Producer::OnRuntimeDisabled()
{
	ResetSpatialInput();
	ResetParticleInput();
	std::scoped_lock lock(metadataMutex);
	metadata.clear();
	metadataFrame = 0;
	metadataRejected = 0;
	preparedInputCount = directInputCount = spotInputCount = particleInputCount = compatibilityMetadataCount = 0;
	shadowInputCount = nonShadowInputCount = 0;
}

void NativeLLF::Producer::PostPostLoad()
{
	// Inherit authored particle settings at boot; native acquisition owns its
	// own INI catalog, observation cache, cluster records and lifetime.
	particleSettings = globals::features::lightLimitFix.settings;
	configs.GetConfigs();
	LightLimitFix::InstallLightCreationHook(false);
}

void NativeLLF::Producer::Reset()
{
	// The hook observes effects throughout the frame, including after opaque
	// lighting. Publish copied values at the next frame boundary, never pointers.
	std::scoped_lock observationLock(observationMutex);
	current.swap(pending);
	pending.clear();
	particlePreparation.reset();
	// Copy engine-owned particle values on the observation thread, then cluster
	// only immutable numeric values on Worker 04's bounded light lane.
	if (!current.empty() && particleSettings.EnableParticleLightsOptimization) {
		const auto gate = DX12::GetTaskScheduler();
		if (gate) {
			auto job = std::make_shared<ParticlePreparation>();
			const float threshold = particleSettings.ParticleClusterThreshold;
			try {
				if (gate->TrySubmit(DX12::TaskLane::LightCollection, [job, input = current, threshold]() {
					auto output = std::make_shared<std::vector<ParticleEmitter>>();
					output->reserve(input.size());
					ParticleEmitter cluster{};
					uint32_t members = 0;
					const auto flush = [&] {
						if (!members) return;
						cluster.position = cluster.position / float(members);
						cluster.radius /= float(members);
						output->push_back(cluster);
						cluster = {};
						members = 0;
					};
					for (const auto& sample : input) {
						if (members) {
							const auto delta = sample.position - cluster.position / float(members);
							if (sample.emitterGroup != cluster.emitterGroup ||
								std::sqrt(delta.Dot(delta)) + std::abs(sample.radius - cluster.radius / float(members)) > threshold)
								flush();
						}
						cluster.emitterGroup = sample.emitterGroup;
						cluster.position += sample.position;
						cluster.color += sample.color;
						cluster.radius += sample.radius;
						++members;
					}
					flush();
					job->completed.store(std::move(output), std::memory_order_release);
				})) particlePreparation = std::move(job);
			} catch (...) {
				// Bounded admission or allocation failure: use current raw samples.
			}
		}
	}
	observed.clear();
	{
		std::scoped_lock lock(referenceMutex);
		references.clear();
	}
	// State::Reset increments the plugin frame after feature Reset callbacks.
	currentPluginFrame = globals::state ? globals::state->frameCount + 1u : UINT32_MAX;
}

void NativeLLF::Producer::ResetParticleInput()
{
	InvalidateInventory();
	std::scoped_lock observationLock(observationMutex);
	pending.clear();
	current.clear();
	particlePreparation.reset();
	observed.clear();
	{
		std::scoped_lock lock(referenceMutex);
		references.clear();
	}
	currentPluginFrame = UINT32_MAX;
}

std::optional<ParticleInput::Observation> NativeLLF::Producer::ObserveParticlePass(RE::BSRenderPass* pass)
{
	if (!loaded || !globals::features::dx12Control.WantsMaterialPreparation() ||
		!particleSettings.EnableParticleLights || !pass || !pass->geometry || !pass->shaderProperty ||
		!globals::shaderCache || !globals::shaderCache->IsEnabled() ||
		!globals::state || globals::state->isMapMenuOpen || globals::features::dx12Resources.IsLoading() || globals::state->nativeFirstPersonDepth ||
		(globals::state->permutationData.ExtraShaderDescriptor & static_cast<uint32_t>(State::ExtraShaderDescriptors::IsReflections)))
		return std::nullopt;
	if (pass->shaderProperty->GetRTTI() != globals::rtti::BSEffectShaderPropertyRTTI.get())
		return std::nullopt;
	std::scoped_lock observationLock(observationMutex);
	if (pending.size() >= DX12::kMaxPreparedLights || observed.size() >= 16u * DX12::kMaxPreparedLights)
		return std::nullopt;
	const bool firstObservation = observed.insert(pass->geometry).second;
	ParticleInput::Observation result;
	result.reference = ParticleInput::Recognize(pass, true, configs, references, referenceMutex);
	if (result.reference.valid)
		result.emitter = ParticleInput::ReadEmitter(pass, result.reference);
	if (firstObservation && result.emitter)
		CaptureEmitter(*result.emitter);
	return result;
}

void NativeLLF::Producer::CaptureEmitter(const LightLimitFix::ParticleLightInfo& emitter)
{
	if (!emitter.node)
		return;
	const auto finite = [](float3 v) { return std::isfinite(v.x) && std::isfinite(v.y) && std::isfinite(v.z); };
	const auto append = [&](float3 position, float3 color, float radius) {
		if (pending.size() >= DX12::kMaxPreparedLights || !finite(position) || !finite(color) ||
			!std::isfinite(radius) || radius <= 1e-4f || color.x + color.y + color.z <= 1e-4f)
			return;
		pending.push_back({ position, color, radius, observed.size() });
	};
	const auto tint = [&](float3 color) {
		color = LightLimitFix::Saturation(color, particleSettings.ParticleLightsSaturation);
		Feature::ApplyPointLightColorOverrides(color);
		return color;
	};
	const float3 base{ emitter.color.red, emitter.color.green, emitter.color.blue };
	if (emitter.billboard) {
		const auto& p = emitter.node->world.translate;
		append({ p.x, p.y, p.z }, tint(base) * emitter.color.alpha * particleSettings.BillboardBrightness,
			emitter.node->worldBound.radius * emitter.radiusMult * particleSettings.BillboardRadius * 0.5f);
		return;
	}

	auto* system = static_cast<RE::NiParticleSystem*>(emitter.node);
	const auto data = system->GetParticlesRuntimeData().particleData;
	if (!data)
		return;
	const auto& runtime = data->GetParticlesRuntimeData();
	if (!runtime.radii || !runtime.sizes || !runtime.positions || !runtime.maxNumVertices)
		return;
	auto count = std::min(uint32_t(data->GetActiveVertexCount()), uint32_t(runtime.maxNumVertices));
	if (runtime.numVertices)
		count = std::min(count, uint32_t(runtime.numVertices));
	count = std::min(count, uint32_t(std::max(1, particleSettings.MaxParticlesPerEmitter)));

	for (uint32_t index = 0; index < count && pending.size() < DX12::kMaxPreparedLights; ++index) {
		auto p = runtime.positions[index];
		if (!system->GetParticleSystemRuntimeData().isWorldspace) {
			const auto& origin = emitter.node->GetModelData().modelBound.radius * emitter.node->world.scale != emitter.node->worldBound.radius ?
				emitter.node->worldBound.center : emitter.node->world.translate;
			p = { p.x + origin.x, p.y + origin.y, p.z + origin.z };
		}
		const float3 position{ p.x, p.y, p.z };
		const float radius = runtime.radii[index] * runtime.sizes[index] * emitter.radiusMult * particleSettings.ParticleRadius;
		float alpha = emitter.color.alpha;
		auto color = base;
		if (runtime.color) {
			alpha *= runtime.color[index].alpha;
			color.x *= runtime.color[index].red;
			color.y *= runtime.color[index].green;
			color.z *= runtime.color[index].blue;
		}
		color = tint(color) * alpha * particleSettings.ParticleBrightness;
		if (!finite(position) || !finite(color) || !std::isfinite(radius) || radius <= 0.0f)
			continue;
		append(position, color, radius);
	}
}

namespace NativeLLF
{
    namespace
    {
        using Light=DX12Native::DirectPointLight;
        bool Finite(float3 v) { return std::isfinite(v.x)&&std::isfinite(v.y)&&std::isfinite(v.z); }
        bool SameLight(const Light& a,const Light& b)
        {
            return a.position==b.position&&a.radiance==b.radiance&&a.radius==b.radius&&a.sourceRadius==b.sourceRadius&&
                a.fadeZone==b.fadeZone&&a.inverseSquare==b.inverseSquare&&a.spot==b.spot&&
                a.worldToSpot==b.worldToSpot&&a.castsShadow==b.castsShadow;
        }
    }

    struct Producer::Observation
    {
        struct Live
        {
            uint64_t identity=0;
            uint32_t owner=0,placed=0;
            float3 rest{};
            Light value;
            float fade=1,lod=1,cutoff=1,size=1;
            bool valid=false,linear=false,inverse=false,flickers=false,carried=false;
            bool Same(const Live& b) const
            {
                return identity==b.identity&&owner==b.owner&&placed==b.placed&&rest==b.rest&&SameLight(value,b.value)&&
                    fade==b.fade&&lod==b.lod&&cutoff==b.cutoff&&size==b.size&&valid==b.valid&&linear==b.linear&&
                    inverse==b.inverse&&flickers==b.flickers&&carried==b.carried;
            }
        };
        uint32_t frame=0,pluginFrame=0,scope=0,cell=0,interval=1,compatibility=0;
        uintptr_t scene=0;
        uint64_t contextEpoch=0;
        std::vector<uint8_t> disabledPrepared;
        DX12Native::NativeLightSettings settings;
        std::shared_ptr<const PreparedCache> prepared;
        std::vector<Live> live;
        std::shared_ptr<const std::vector<ParticleEmitter>> particles;
        float3 eye{};
        float fadeStart=0,fadeEnd=0,maxDistance=0;
        winrt::com_ptr<ID3D12Device> device;
    };

    struct Producer::Inventory
    {
        uint32_t frame=0,pluginFrame=0,scope=0,cell=0,preparedCount=0,particleCount=0,rejected=0;
        uint32_t inputCount=0,groupedCount=0,reused=0,changed=0,compatibility=0,spotCount=0,shadowCount=0;
        uintptr_t scene=0;
        uint64_t contextEpoch=0;
        DX12Native::NativeLightSettings settings;
        std::shared_ptr<const PreparedCache> prepared;
        std::vector<Light> points;
        std::vector<DX12Native::DirectLightRecord> packed;
        std::shared_ptr<const DX12Native::PublishedDirectLights> packedUpload;
        std::shared_ptr<const DX12Native::WorldLightClusterFrame> clusters;
    };

    struct Producer::AsyncState : std::enable_shared_from_this<AsyncState>
    {
        struct Cached { Observation::Live raw; Light value; bool valid=false; uint32_t seen=0; };
        struct Held { Light value; uint32_t seen=0; };
        struct GroupHold { std::vector<uint64_t> members; Light value; };
        explicit AsyncState(std::shared_ptr<DX12::TaskScheduler> pool,uint32_t s,uintptr_t n):
            scheduler(std::move(pool)),scope(s),scene(n){}
        std::shared_ptr<DX12::TaskScheduler> scheduler;
        const uint32_t scope;
        const uintptr_t scene;
        std::atomic<uint32_t> currentCell{0};
        std::atomic<uint64_t> contextEpoch{1};
        uint64_t processedEpoch=0;
        std::mutex mutex;
        bool scheduled=false;
        std::atomic<bool> closing{false};
        std::shared_ptr<Observation> pending;
        std::atomic<std::shared_ptr<const Inventory>> ready;
        std::unordered_map<uint64_t,Cached> evaluated;
        std::unordered_map<uint64_t,Held> held;
        std::unordered_map<uint64_t,GroupHold> stationary;
        std::shared_ptr<const PreparedCache> indexedPrepared;
        std::unordered_map<uint32_t,std::vector<size_t>> byReference;
        std::vector<size_t> byX;
        std::vector<Light> preparedAnchors;
        std::shared_ptr<const SpatialPolicy::Publication> spatial;
        DX12Native::WorldLightClusterWorker clusterWorker;
        void TrySchedule();
        void Complete(std::shared_ptr<Inventory> result)
        {
            {
                std::scoped_lock lock(mutex);
                if(result&&!closing.load(std::memory_order_acquire)&&result->contextEpoch==contextEpoch.load(std::memory_order_acquire)){
                    ready.store(std::move(result),std::memory_order_release);
                    scheduler->RecordPublication(DX12::TaskLane::LightCollection);
                }
                scheduled=false;
            }
            TrySchedule();
        }
        void Close()
        {
            std::scoped_lock lock(mutex);
            closing.store(true,std::memory_order_release);
            pending.reset();ready.store(nullptr,std::memory_order_release);
        }
    };

    struct Producer::Work : std::enable_shared_from_this<Work>
    {
        using Lane=DX12::TaskLane;
        struct Value { Light light; bool valid=false,reused=false; };
        struct Member { Light light; SpatialPolicy::Source source; bool flickers=false; };
        std::shared_ptr<AsyncState> owner;
        std::shared_ptr<Observation> observation;
        std::shared_ptr<Inventory> result=std::make_shared<Inventory>();
        std::vector<Value> evaluated;
        std::vector<Member> prepared,runtime;
        std::unique_ptr<SpatialPolicy::ParallelGrouping> grouping;
        std::vector<std::optional<std::pair<uint64_t,AsyncState::GroupHold>>> groupHolds;
        std::vector<Light> reducedPrepared,reducedRuntime;
        std::vector<DX12Native::WorldClusters::Sphere> spheres;
        std::atomic<size_t> remaining{0};
        std::atomic<bool> failed{false};
        Work(std::shared_ptr<AsyncState> s,std::shared_ptr<Observation> o):owner(std::move(s)),observation(std::move(o)){}
        bool Canceled() const { return owner->closing.load(std::memory_order_acquire)||owner->contextEpoch.load(std::memory_order_acquire)!=observation->contextEpoch; }
        void Cancel() { owner->scheduler->RecordCancellation(Lane::LightCollection); owner->Complete(nullptr); }
        template<class Fn> bool Schedule(Lane lane,Fn fn)
        {
            try { return owner->scheduler->TrySubmit(lane,[self=shared_from_this(),fn]{
                if(self->Canceled()){self->Cancel();return;}
                try {fn(*self);} catch(...) {self->Cancel();}
            }); } catch(...) { return false; }
        }
        // Upstream fan-out/continuation contract: no worker waits for child tasks.
        template<class Fn,class Next> void Parallel(Lane lane,size_t count,size_t grain,Fn fn,Next next)
        {
            if(!count){if(!Schedule(lane,next))Cancel();return;}
            const size_t jobs=std::max<size_t>(1,std::min<size_t>(owner->scheduler->Capacity(),(count+grain-1)/grain));
            remaining.store(jobs+1,std::memory_order_relaxed);failed.store(false,std::memory_order_relaxed);
            const auto self=shared_from_this();
            const auto done=[self,lane,next]{
                if(self->remaining.fetch_sub(1,std::memory_order_acq_rel)!=1)return;
                if(self->Canceled()||self->failed.load(std::memory_order_relaxed)||!self->Schedule(lane,next))self->Cancel();
            };
            for(size_t j=0;j<jobs;++j){
                const size_t first=count*j/jobs,end=count*(j+1)/jobs;
                const auto task=[self,first,end,fn,done]{
                    try {if(!self->Canceled())fn(*self,first,end);} catch(...) {self->failed.store(true,std::memory_order_relaxed);}
                    done();
                };
                bool queued=false;
                try {queued=owner->scheduler->TrySubmit(lane,task);}catch(...){}
                if(!queued)task();
            }
            done();
        }
        void Begin()
        {
            ZoneScopedN("NativeLLF::Collection");
            auto& o=*observation;
            if(owner->processedEpoch!=o.contextEpoch){
                owner->held.clear();owner->stationary.clear();owner->spatial.reset();owner->processedEpoch=o.contextEpoch;
            }
            if(owner->spatial&&owner->spatial->signature.settings!=o.settings)owner->stationary.clear();
            result->frame=o.frame;result->pluginFrame=o.pluginFrame;result->scope=o.scope;
            result->cell=o.cell;result->scene=o.scene;result->contextEpoch=o.contextEpoch;
            result->settings=o.settings;result->prepared=o.prepared;
            result->compatibility=o.compatibility;
            std::ranges::sort(o.live,{},&Observation::Live::identity);
            evaluated.resize(o.live.size());
            Parallel(Lane::LightCollection,o.live.size(),64,
                [](Work& w,size_t a,size_t b){w.Evaluate(a,b);},
                [](Work& w){w.CommitCollection();});
        }
        void Evaluate(size_t first,size_t end)
        {
            ZoneScopedN("NativeLLF::EvaluateInputs");
            for(size_t i=first;i<end;++i){
                const auto& raw=observation->live[i];
                auto& out=evaluated[i];
                if(const auto prior=std::as_const(owner->evaluated).find(raw.identity);
                    prior!=owner->evaluated.end()&&prior->second.raw.Same(raw)){
                    out={prior->second.value,prior->second.valid,true};continue;
                }
                if(!raw.valid)continue;
                auto value=raw.value;
                using DX12Native::LightMath::ToLinear;
                value.radiance={ToLinear(value.radiance.x,raw.linear)*raw.fade,
                    ToLinear(value.radiance.y,raw.linear)*raw.fade,ToLinear(value.radiance.z,raw.linear)*raw.fade};
                if(raw.inverse)ApplyInverseSquare(value,raw.fade,value.castsShadow,raw.cutoff,raw.size);
                out={value,DX12Native::ValidDirectLight(value),false};
            }
        }
        static SpatialPolicy::Source Key(float3 position,uint32_t reference,uint64_t identity,bool spot=false,bool carried=false)
        {
            return {{position.x,position.y,position.z},reference,identity,spot,carried};
        }
        void CommitCollection()
        {
            ZoneScopedN("NativeLLF::InventoryCommit");
            const auto& o=*observation;
            const auto& cache=*o.prepared;
            using DX12Native::LightMath::ToLinear;
            if(owner->indexedPrepared!=o.prepared){
                owner->preparedAnchors.assign(cache.lights.size(),{});owner->byReference.clear();owner->byX.clear();
                for(size_t i=0;i<cache.lights.size();++i){
                const auto& l=cache.lights[i];
                const bool linear=(l.flags&static_cast<uint32_t>(LLFCommon::TES_LIGHT_FLAGS_EXT::kLinear))!=0;
                Light value{l.position,{ToLinear(l.color.x,linear)*l.fade,ToLinear(l.color.y,linear)*l.fade,ToLinear(l.color.z,linear)*l.fade},l.radius,l.emitterRadius,0.0f,false};
                constexpr uint32_t shadowTypes=static_cast<uint32_t>(RE::TES_LIGHT_FLAGS::kSpotShadow)|
                    static_cast<uint32_t>(RE::TES_LIGHT_FLAGS::kHemiShadow)|static_cast<uint32_t>(RE::TES_LIGHT_FLAGS::kOmniShadow);
                value.castsShadow=(l.flags&shadowTypes)!=0;
                if(l.flags&(static_cast<uint32_t>(RE::TES_LIGHT_FLAGS::kSpotlight)|static_cast<uint32_t>(RE::TES_LIGHT_FLAGS::kSpotShadow)))value.radius=0;
                else if(l.flags&static_cast<uint32_t>(LLFCommon::TES_LIGHT_FLAGS_EXT::kInverseSquare)){
                    if(cache.authored[i]&&cache.authored[i]->inverseSquare)ApplyInverseSquare(value,l.fade,value.castsShadow,cache.authored[i]->cutoff,cache.authored[i]->size);
                    else value.radius=0;
                }
                    owner->preparedAnchors[i]=value;
                    owner->byReference[l.referenceID].push_back(i);
                    if(std::isfinite(l.position.x))owner->byX.push_back(i);
                }
                std::ranges::sort(owner->byX,{},[&](size_t i){return cache.lights[i].position.x;});
                owner->indexedPrepared=o.prepared;
            }
            auto anchors=owner->preparedAnchors;
            std::vector<bool> matched(anchors.size(),false),anchorFlickers(anchors.size(),false),anchorCarried(anchors.size(),false);
            for(size_t i=0;i<anchors.size();++i){
                if(i<o.disabledPrepared.size()&&o.disabledPrepared[i])anchors[i].radius=0;
                anchorFlickers[i]=cache.authored[i]&&cache.authored[i]->flickers;
            }
            owner->evaluated.reserve(o.live.size());
            for(size_t i=0;i<o.live.size();++i){
                const auto& raw=o.live[i];auto& evaluatedValue=evaluated[i];
                if(evaluatedValue.reused){++result->reused;owner->evaluated.at(raw.identity).seen=o.frame;}
                else {++result->changed;owner->evaluated.insert_or_assign(raw.identity,AsyncState::Cached{raw,evaluatedValue.light,evaluatedValue.valid,o.frame});}
                size_t best=cache.lights.size();float distance=std::numeric_limits<float>::infinity();bool ambiguous=false;
                const auto consider=[&](size_t j){
                    const auto& l=cache.lights[j];
                    const float3 d=raw.rest-l.position;const float d2=d.Dot(d);
                    if(!DX12Native::LightMath::SameEmitterCandidate(l.referenceID,raw.placed,d2,l.radius))return;
                    if(d2<distance){best=j;distance=d2;ambiguous=false;}
                    else if(d2==distance)ambiguous=true;
                };
                if(raw.placed){
                    for(auto key:{raw.placed,0u})if(auto found=owner->byReference.find(key);found!=owner->byReference.end())
                        for(auto j:found->second)consider(j);
                }else if(std::isfinite(raw.rest.x)){
                    auto it=std::ranges::lower_bound(owner->byX,raw.rest.x-32.0f,{},[&](size_t j){return cache.lights[j].position.x;});
                    for(;it!=owner->byX.end()&&cache.lights[*it].position.x<=raw.rest.x+32.0f;++it)consider(*it);
                }
                if(!evaluatedValue.valid){
                    if(best<anchors.size()&&!ambiguous&&!matched[best])anchors[best].radius=0;
                    ++result->rejected;continue;
                }
                auto value=evaluatedValue.light;
                if(raw.flickers){
                    if(!value.spot&&Finite(raw.rest))value.position=raw.rest;
                    auto [it,inserted]=owner->held.try_emplace(raw.identity,AsyncState::Held{value,o.frame});
                    auto& held=it->second;
                    if(!inserted&&held.value.inverseSquare==value.inverseSquare&&held.value.spot==value.spot){
                        value.radiance=held.value.radiance;value.radius=held.value.radius;
                        value.sourceRadius=held.value.sourceRadius;value.fadeZone=held.value.fadeZone;
                    }else held.value=value;
                    held.seen=o.frame;
                }
                value.radiance*=std::max(raw.lod,0.0f);
                if(best<anchors.size()){
                    if(!ambiguous&&!matched[best]){anchors[best]=value;matched[best]=true;anchorFlickers[best]=raw.flickers;anchorCarried[best]=raw.carried;}
                    continue;
                }
                if(runtime.size()<size_t(DX12::kMaxPreparedLights)*2u)
                    runtime.push_back({value,Key(raw.flickers&&Finite(raw.rest)?raw.rest:value.position,raw.owner,raw.identity,value.spot,raw.carried),raw.flickers});
            }
            std::erase_if(owner->evaluated,[&](const auto& pair){return pair.second.seen!=o.frame;});
            std::erase_if(owner->held,[&](const auto& pair){return pair.second.seen!=o.frame;});
            for(size_t i=0;i<anchors.size();++i)if(DX12Native::ValidDirectLight(anchors[i]))
                prepared.push_back({anchors[i],Key(cache.lights[i].position,cache.lights[i].referenceID,i,anchors[i].spot,anchorCarried[i]),anchorFlickers[i]});
            if(o.particles)for(const auto& particle:*o.particles){
                if(runtime.size()>=size_t(DX12::kMaxPreparedLights)*3u)break;
                const float3 offset=particle.position-o.eye;const float d2=offset.Dot(offset);
                if(o.maxDistance>0&&d2>o.maxDistance*o.maxDistance)continue;
                float fade=1.0f;const float d=d2-particle.radius*particle.radius;
                if(o.fadeEnd>o.fadeStart&&o.fadeEnd!=0&&d>=o.fadeStart)
                    fade=std::clamp(1.0f-(d-o.fadeStart)/(o.fadeEnd-o.fadeStart),0.0f,1.0f);
                if(!std::isfinite(fade)||fade<=0)continue;
                Light value{particle.position,{ToLinear(particle.color.x,false)*fade,ToLinear(particle.color.y,false)*fade,ToLinear(particle.color.z,false)*fade},particle.radius,0,0,false};
                value.castsShadow=false;
                if(DX12Native::ValidDirectLight(value)){runtime.push_back({value,Key(value.position,0,0),false});++result->particleCount;}
            }
            result->inputCount=uint32_t(prepared.size()+runtime.size());
            if(!Schedule(Lane::Grouping,[](Work& w){w.BeginGrouping();}))Cancel();
        }
        void BeginGrouping()
        {
            ZoneScopedN("NativeLLF::BuildGrouping");
            SpatialPolicy::Signature signature;
            signature.scope=observation->scope;signature.revision=observation->scope;signature.frame=observation->frame;
            signature.settings=observation->settings;
            signature.prepared.reserve(prepared.size());signature.runtime.reserve(runtime.size());
            for(const auto& p:prepared)signature.prepared.push_back(p.source);
            for(const auto& p:runtime)signature.runtime.push_back(p.source);
            if(owner->spatial&&SpatialPolicy::CanReuseGrouping(owner->spatial->signature,signature,observation->interval)){
                ReduceGroups();return;
            }
            grouping=std::make_unique<SpatialPolicy::ParallelGrouping>(std::move(signature),
                std::min<size_t>(owner->scheduler->Capacity(),std::max<size_t>(1,(runtime.size()+63)/64)));
            Parallel(Lane::Grouping,2,1,[](Work& w,size_t a,size_t b){for(size_t i=a;i<b;++i)w.grouping->BuildIndex(i);},
                [](Work& w){w.FindAnchors();});
        }
        void FindAnchors()
        {
            Parallel(Lane::Grouping,runtime.size(),64,[](Work& w,size_t a,size_t b){w.grouping->FindAnchors(a,b);},
                [](Work& w){w.Discover();});
        }
        void Discover()
        {
            Parallel(Lane::Grouping,grouping->forests.size(),1,[](Work& w,size_t a,size_t b){for(size_t i=a;i<b;++i)w.grouping->Discover(i);},
                [](Work& w){w.grouping->Finish();w.owner->spatial=std::move(w.grouping->publication);w.grouping.reset();w.ReduceGroups();});
        }
        Light Merge(const Member* anchor,const std::vector<size_t>& indices,bool moveOrigin,size_t output)
        {
            const Member* winner=anchor;
            double sum=0,x=0,y=0,z=0;
            float radius=0,sourceRadius=0;bool shadow=false,stationary=false;
            uint64_t key=anchor&&anchor->source.referenceID?((1ull<<63)|anchor->source.referenceID):0;
            std::vector<uint64_t> membership;
            if(key)membership.push_back(key);
            auto add=[&](const Member& member){
                const auto& l=member.light;const double weight=.2126*std::max(0.0f,l.radiance.x)+.7152*std::max(0.0f,l.radiance.y)+.0722*std::max(0.0f,l.radiance.z);
                const auto& position=member.source.position;
                sum+=weight;x+=weight*position.x;y+=weight*position.y;z+=weight*position.z;
                radius=std::max(radius,l.radius);sourceRadius=std::max(sourceRadius,l.sourceRadius);shadow|=l.castsShadow;
                stationary|=member.flickers;
                if(&member!=anchor&&member.source.runtimeIdentity){
                    const auto id=member.source.runtimeIdentity;membership.push_back(id);
                    if(!anchor&&(!key||id<key))key=id;
                }
            };
            // Use the entire winning attenuation model and RGB, not summed intensity.
            double strongest=-1.0;
            auto consider=[&](const Member& member){
                const auto& l=member.light;
                const double strength=.2126*std::max(0.0f,l.radiance.x)+.7152*std::max(0.0f,l.radiance.y)+.0722*std::max(0.0f,l.radiance.z);
                if(strength>strongest){strongest=strength;winner=&member;}
                add(member);
            };
            if(anchor)consider(*anchor);
            for(auto index:indices)consider(runtime[index]);
            if(!winner)return {};
            Light merged=winner->light;merged.castsShadow=shadow;
            if(moveOrigin){
                if(sum>0)merged.position={float(x/sum),float(y/sum),float(z/sum)};
                merged.radius=radius;
                if(!merged.inverseSquare)merged.sourceRadius=sourceRadius;
                if(merged.inverseSquare)merged.fadeZone=1.0f/std::min(merged.radius,ISLMath::FadeZoneBase);
            }else if(!merged.spot)merged.position={winner->source.position.x,winner->source.position.y,winner->source.position.z};
            if(stationary&&key){
                std::ranges::sort(membership);
                const auto& held=std::as_const(owner->stationary);
                if(auto found=held.find(key);found!=held.end()&&found->second.members==membership){
                    merged=found->second.value;merged.castsShadow=shadow;
                }
                groupHolds[output]=std::pair{key,AsyncState::GroupHold{std::move(membership),merged}};
            }
            return merged;
        }
        void ReduceGroups()
        {
            const auto& plan=owner->spatial->grouping;
            reducedPrepared.resize(prepared.size());reducedRuntime.resize(plan.runtimeGroups.size());
            groupHolds.resize(prepared.size()+plan.runtimeGroups.size());
            Parallel(Lane::Grouping,prepared.size()+plan.runtimeGroups.size(),16,
                [](Work& w,size_t a,size_t b){
                    const auto& g=w.owner->spatial->grouping;
                    for(size_t i=a;i<b;++i){
                        if(i<w.prepared.size())w.reducedPrepared[i]=g.preparedRuntime[i].empty()?w.prepared[i].light:w.Merge(&w.prepared[i],g.preparedRuntime[i],false,i);
                        else {const size_t j=i-w.prepared.size();const auto& members=g.runtimeGroups[j];
                            if(!members.empty())w.reducedRuntime[j]=members.size()==1?w.runtime[members.front()].light:w.Merge(nullptr,members,true,i);}
                    }
                },[](Work& w){w.Publish();});
        }
        void Publish()
        {
            ZoneScopedN("NativeLLF::PackPublication");
            owner->stationary.clear();
            for(auto& hold:groupHolds)if(hold)owner->stationary.insert_or_assign(hold->first,std::move(hold->second));
            const size_t limit=DX12::kMaxPreparedLights;
            auto& points=result->points;points.reserve(std::min<size_t>(limit,reducedPrepared.size()+reducedRuntime.size()));
            auto append=[&](const auto& source){for(const auto& light:source){if(points.size()>=limit)break;
                if(DX12Native::ValidDirectLight(light)){
                    points.push_back(light);
                    result->spotCount+=light.spot?1u:0u;
                    result->shadowCount+=light.castsShadow?1u:0u;
                }else ++result->rejected;}};
            append(reducedPrepared);result->preparedCount=uint32_t(points.size());append(reducedRuntime);
            result->groupedCount=uint32_t(points.size());
            spheres.resize(points.size());
            result->packed.resize(points.size()*DX12Native::kDirectLightRecordVectors);
            Parallel(Lane::LightCollection,points.size(),64,
                [](Work& w,size_t a,size_t b){
                    for(size_t i=a;i<b;++i){
                        const auto& light=w.result->points[i];
                        const auto packed=DX12Native::PackDirectLightRecords(light);
                        std::copy(packed.begin(),packed.end(),w.result->packed.data()+i*DX12Native::kDirectLightRecordVectors);
                        w.spheres[i]={{light.position.x,light.position.y,light.position.z},light.radius};
                    }
                },[](Work& w){w.PublishPacked();});
        }
        void PublishPacked()
        {
            const auto prior=owner->ready.load(std::memory_order_acquire);
            if(prior&&prior->packedUpload&&prior->packedUpload->buffer&&
                prior->packedUpload->device.get()==observation->device.get()&&prior->packedUpload->records==result->packed) {
                result->packedUpload=prior->packedUpload;
                result->packed.clear();
            } else {
                auto upload=std::make_shared<DX12Native::PublishedDirectLights>();
                upload->records=std::move(result->packed);
                upload->device=observation->device;
                if(upload->device&&!upload->records.empty()&&!GraphicsBackend::NativeDeviceLost()) {
                    try {
                        using Eval=DX12Native::NativeMaterialEvaluation;
                        DX12Native::VideoMemoryBudget budget;
                        const auto desc=CD3DX12_RESOURCE_DESC::Buffer(upload->records.size()*sizeof(DX12Native::DirectLightRecord));
                        const auto bytes=upload->device->GetResourceAllocationInfo(0,1,&desc).SizeInBytes;
                        if(bytes!=UINT64_MAX&&bytes<=budget.Query(upload->device.get(),0).effectiveBytes) {
                            upload->buffer=Eval::Table(upload->device.get(),upload->records);
                            upload->buffer->SetName(L"NativeLLF::PublishedEmitters");
                        }
                    } catch(...) { upload->buffer=nullptr; }
                }
                result->packedUpload=std::move(upload);
            }
            if(observation->device&&!spheres.empty())result->clusters=owner->clusterWorker.Update(observation->device.get(),result->scope,std::move(spheres),result->preparedCount);
            owner->Complete(std::move(result));
        }
    };

    void Producer::AsyncState::TrySchedule()
    {
        std::scoped_lock lock(mutex);
        if(scheduled||!pending||closing.load(std::memory_order_acquire))return;
        scheduled=true;bool accepted=false;
        try { accepted=scheduler->TrySubmit(DX12::TaskLane::LightCollection,[self=shared_from_this()]{
            std::shared_ptr<Observation> input;
            {std::scoped_lock guard(self->mutex);input=std::exchange(self->pending,nullptr);}
            if(!input||self->closing.load(std::memory_order_acquire)){self->Complete(nullptr);return;}
            try {auto job=std::make_shared<Work>(self,std::move(input));if(job->Canceled())job->Cancel();else job->Begin();}
            catch(...){self->Complete(nullptr);}
        }); } catch(...) {}
        if(!accepted)scheduled=false;
    }

    json Producer::GetDiagnostics()
{
    std::scoped_lock lock(metadataMutex,observationMutex);
    const auto state=inventoryState.load(std::memory_order_acquire);
    const auto ready=state?state->ready.load(std::memory_order_acquire):nullptr;
    return {{"inventoryObservedFrame",ready?ready->frame:UINT32_MAX},{"inventoryContextEpoch",ready?ready->contextEpoch:0ull},
        {"inventoryReusedInputs",ready?ready->reused:0u},{"inventoryChangedInputs",ready?ready->changed:0u},
        {"inventoryPreparedCount",ready?ready->preparedCount:0u},{"inventoryClustersReady",ready&&bool(ready->clusters)},
        {"inventoryGpuEmittersReady",ready&&ready->packedUpload&&bool(ready->packedUpload->buffer)},
        {"authoredLightRecords",metadata.size()},{"authoredLightRejected",metadataRejected},
        {"particleSnapshotFrame",currentPluginFrame},{"particleEmitters",current.size()},
        {"preparedInputs",preparedInputCount.load()},{"directInputs",directInputCount.load()},
        {"spotInputs",spotInputCount.load()},{"particleInputs",particleInputCount.load()},
        {"shadowInputs",shadowInputCount.load()},{"nonShadowInputs",nonShadowInputCount.load()},
        {"compatibilityMetadataInputs",compatibilityMetadataCount.load()},
        {"spatialInputs",spatialInputCount.load()},{"spatialOutputs",spatialOutputCount.load()},
        {"spatialPlanApplied",spatialPlanApplied.load()},{"directInputCacheHits",directInputCacheHits.load()}};
}

    void Producer::InvalidateInventory()
    {
        if(auto old=inventoryState.exchange(nullptr,std::memory_order_acq_rel))old->Close();
        selectedInventory.reset();selectedInventoryFrame=selectedInventoryPluginFrame=observedFrame=UINT32_MAX;
        liveIdentities.clear();
        directInputPublication.store(nullptr,std::memory_order_release);
    }

    void Producer::ObserveFrame(std::shared_ptr<const DX12::Grid> grid,uint32_t scope,uint32_t frame,ID3D12Device* clusterDevice)
    {
        if(!loaded||!globals::features::dx12Control.WantsMaterialPreparation()||!globals::state||!scope||
            globals::state->isMapMenuOpen||globals::features::dx12Resources.IsLoading())return;
        const auto scheduler=DX12::GetTaskScheduler();
        const auto node=globals::game::smState?globals::game::smState->shadowSceneNode[0]:nullptr;
        const auto location=Util::GetPlayerSpatialLocation();
        const auto* cell=location?location->cell:nullptr;
        if(!scheduler||!node||!cell||!cell->IsAttached()||(cell->IsExteriorCell()&&!location->worldspace)){InvalidateInventory();return;}
        const uint32_t cellID=cell->GetFormID();const uintptr_t scene=reinterpret_cast<uintptr_t>(node);
        const uint32_t actualScope=location->worldspace?location->worldspace->GetFormID():cellID;
        if(actualScope!=scope){InvalidateInventory();return;}
        const auto compatible=[scope](const auto& candidate){return candidate&&!candidate->requested.empty()&&candidate->requested.front().scope==scope;};
        if(!compatible(grid)){grid=globals::features::dx12Resources.GetGrid();if(!compatible(grid))grid.reset();}
        auto state=inventoryState.load(std::memory_order_acquire);
        if(!state||state->scope!=scope||state->scene!=scene){
            InvalidateInventory();state=std::make_shared<AsyncState>(scheduler,scope,scene);
            inventoryState.store(state,std::memory_order_release);
        }
        {
            std::scoped_lock lock(state->mutex);
            if(state->currentCell.exchange(cellID,std::memory_order_acq_rel)!=cellID){
                state->contextEpoch.fetch_add(1,std::memory_order_acq_rel);
                state->ready.store(nullptr,std::memory_order_release);state->pending.reset();
                selectedInventory.reset();selectedInventoryFrame=selectedInventoryPluginFrame=observedFrame=UINT32_MAX;
                directInputPublication.store(nullptr,std::memory_order_release);
            }
        }
        if(observedFrame==frame){state->TrySchedule();return;}
        ZoneScopedN("NativeLLF::EngineObservation");
        try {
            BeginMetadataFrame();
            auto observation=std::make_shared<Observation>();
            observation->frame=frame;observation->pluginFrame=globals::state->frameCount;
            observation->scope=scope;observation->cell=cellID;observation->scene=scene;
            observation->contextEpoch=state->contextEpoch.load(std::memory_order_acquire);
            observation->interval=globals::features::dx12NativeScene.GetLightObservationFrames();
            observation->settings=globals::features::dx12NativeScene.GetFullNativeLightSettings();
            observation->prepared=GetPreparedCache(std::move(grid));
            observation->disabledPrepared.resize(observation->prepared->lights.size());
            if(clusterDevice)observation->device.copy_from(clusterDevice);
            const auto eye=Util::GetEyePosition(0);
            observation->eye={eye.x,eye.y,eye.z};
            observation->fadeStart=RE::Sky::GetLightLODStartFadeSquared();observation->fadeEnd=RE::Sky::GetLightLODEndFadeSquared();
            observation->maxDistance=particleSettings.MaxParticleDistance;
            {
                std::scoped_lock lock(observationMutex);
                if(currentPluginFrame==observation->pluginFrame){
                    const auto clustered=particlePreparation?particlePreparation->completed.load(std::memory_order_acquire):nullptr;
                    observation->particles=clustered?clustered:std::make_shared<const std::vector<ParticleEmitter>>(current);
                }
            }
            std::unordered_set<const RE::NiLight*> visited;
            std::unordered_set<uint32_t> livePlaced;
            uint32_t compatibilityInputs=0;
            const auto collect=[&](RE::BSLight* light){
                if(!light||!light->pointLight||!light->light)return;
                auto* ni=light->light.get();
                if(!visited.insert(ni).second||observation->live.size()>=size_t(DX12::kMaxPreparedLights)*2u)return;
                Observation::Live input;
                auto [identity,inserted]=liveIdentities.try_emplace(ni);
                if(inserted){identity->second.retained=RE::NiPointer<RE::NiLight>(ni);identity->second.serial=++nextLightIdentity;}
                identity->second.seen=frame;input.identity=identity->second.serial;
                uint32_t owner=0,placed=0;
                DX12Native::ReadFullLightOwner(ni,owner,placed);
                input.owner=owner;input.placed=placed;
                if(placed)livePlaced.insert(placed);
                if(const auto* ref=owner?RE::TESForm::LookupByID<RE::TESObjectREFR>(owner):nullptr)input.carried=ref->IsActor();
                const auto& position=ni->world.translate;
                float3 rest{position.x,position.y,position.z};
                const auto authored=FindMetadata(ni,placed);
                DX12Native::ReadFullLightRestPosition(ni,placed,rest,authored?authored->formID:0);
                input.flickers=authored&&authored->flickers;
                if(input.flickers&&ni->parent){
                    const auto& local=ni->local.translate;
                    if(ShadowCasterManager::WithinFlickerReach(local.x,local.y,local.z,authored->movementAmplitude)){
                        const auto& p=ni->parent->world.translate;
                        if(Finite({p.x,p.y,p.z}))rest={p.x,p.y,p.z};
                    }
                }
                input.rest=rest;
			using F = PointLightFlags::Flags;
			const auto runtimeFlags = globals::features::lightLimitFix.loaded ? PointLightFlags::GetRuntimeLightFlags(ni) : 0u;
			if (ni->GetFlags().any(RE::NiAVObject::Flag::kHidden) || (runtimeFlags & PointLightFlags::ToMask(F::Disabled))) {
				input.valid=false;
				observation->live.push_back(std::move(input)); return;
			}
			const auto& rt = ni->GetLightRuntimeData();
			// Raw engine values and native authored metadata own the evaluation.
			// The editor operates on a local snapshot, never on engine storage.
			LLFCommon::RuntimeLightDataExt snapshot{};
			snapshot.diffuse = rt.diffuse;
			snapshot.fade = rt.fade;
			snapshot.radius = rt.radius.x;
			snapshot.size = authored ? authored->size : 1.0f;
			snapshot.cutoffOverride = authored ? authored->cutoff : 1.0f;
			if (authored) {
				snapshot.lighFormId = authored->formID;
				if (authored->inverseSquare) snapshot.flags.set(F::InverseSquare);
				if (authored->linear) snapshot.flags.set(F::Linear);
				if (authored->spot) snapshot.flags.set(F::Spot);
			}
			// Pre-existing attached sources can carry placement-specific metadata
			// that is not present in the authored LIGH. Retain this explicit input
			// compatibility path only for sources without a placed reference.
			if (!placed && (runtimeFlags & PointLightFlags::ToMask(F::Initialised))) {
				const auto* ext = LLFCommon::RuntimeLightDataExt::Get(ni);
				snapshot.flags = ext->flags;
				snapshot.size = ext->size;
				snapshot.cutoffOverride = ext->cutoffOverride;
				snapshot.lighFormId = ext->lighFormId;
				++compatibilityInputs;
			}
			const auto& editor = EditorWindow::GetSingleton()->lightEditor;
			editor.ApplyOverrides(ni, &snapshot);
			const bool inverseSquare = snapshot.flags.any(F::InverseSquare);
			const bool linear = snapshot.flags.any(F::Linear);
			if ((inverseSquare && editor.disableInvSqLights) || (!inverseSquare && editor.disableRegularLights) ||
				!std::isfinite(snapshot.radius) || snapshot.radius <= 0.0f ||
				!std::isfinite(snapshot.fade) || snapshot.fade <= 0.0f ||
				!std::isfinite(snapshot.diffuse.red) || !std::isfinite(snapshot.diffuse.green) || !std::isfinite(snapshot.diffuse.blue) ||
				!std::isfinite(position.x) || !std::isfinite(position.y) || !std::isfinite(position.z)) {
				input.valid=false;
				observation->live.push_back(std::move(input)); return;
			}
			DX12Native::DirectPointLight value{ { position.x, position.y, position.z },
				{ snapshot.diffuse.red, snapshot.diffuse.green, snapshot.diffuse.blue },
				snapshot.radius, 0.0f, 0.0f, false };
			// Frustum wrappers also represent authored non-shadow spotlights.
			// Prefer authored type over the intrinsic wrapper when available.
			value.castsShadow = authored ? authored->castsShadow : ShadowCasterManager::IsShadowLightType(light);
			const bool spotSource = snapshot.flags.any(F::Spot) ||
				(PointLightFlags::GetPointLightTypeFlags(light) & PointLightFlags::ToMask(F::Spot));
			if (spotSource) {
				auto* spot = skyrim_cast<RE::BSShadowLight*>(light);
				std::array<float, 16> inverse{};
				if (!spot || !spot->GetIsFrustumLight() ||
					!ShadowCasterManager::GetLightProjection(spot, value.worldToSpot.data(), inverse.data()) ||
					!std::ranges::all_of(value.worldToSpot, [](float v) { return std::isfinite(v); })) {
					input.valid=false;
					observation->live.push_back(std::move(input)); return;
				}
				value.spot = true;
			}
			if (inverseSquare) {
				if (!std::isfinite(snapshot.size) || snapshot.size <= 0.0f || !std::isfinite(snapshot.cutoffOverride) || snapshot.cutoffOverride <= 0.0f) {
					input.valid=false;
					observation->live.push_back(std::move(input)); return;
				}
				input.inverse=true; input.cutoff=snapshot.cutoffOverride; input.size=snapshot.size;
			}
            input.value=value;
            input.linear=linear;
            input.fade=snapshot.fade;
            input.lod=light->lodDimmer;
            input.valid=std::isfinite(input.lod);
            observation->live.push_back(std::move(input));

            };
            const auto& lights=node->GetRuntimeData();
            for(const auto& light:lights.activeShadowLights)collect(light.get());
            for(const auto& light:lights.activeLights)collect(light.get());
            std::erase_if(liveIdentities,[&](const auto& pair){return pair.second.seen!=frame;});
            for(size_t i=0;i<observation->prepared->lights.size();++i){
                const auto id=observation->prepared->lights[i].referenceID;
                if(id&&!livePlaced.contains(id))if(const auto* ref=RE::TESForm::LookupByID<RE::TESObjectREFR>(id))
                    observation->disabledPrepared[i]=ref->IsDisabled()||ref->IsDeleted();
            }
            observation->compatibility=compatibilityInputs;
            {
                std::scoped_lock lock(state->mutex);
                if(state->closing.load(std::memory_order_acquire))return;
                if(state->pending)scheduler->RecordCancellation(DX12::TaskLane::LightCollection);
                state->pending=std::move(observation);
            }
            observedFrame=frame;state->TrySchedule();
        }catch(...){logger::warn("[NativeLLF] Engine observation failed");}
    }

    std::shared_ptr<const DirectInputFrame> Producer::CollectDirectInputs(std::shared_ptr<const DX12::Grid> grid,uint32_t scope,
        uint64_t geometryRevision,uint32_t frame,bool opaqueReady,ID3D12Device* clusterDevice)
    {
        if(!loaded||!globals::features::dx12Control.WantsMaterialPreparation()||!globals::state||!scope||
            globals::state->isMapMenuOpen||globals::features::dx12Resources.IsLoading())return {};
        const auto pluginFrame=globals::state->frameCount;
        ObserveFrame(grid,scope,frame,clusterDevice);
        const auto cached=directInputPublication.load(std::memory_order_acquire);
        if(cached&&cached->frame==frame&&cached->pluginFrame==pluginFrame&&cached->scope==scope&&cached->geometryRevision==geometryRevision&&
            (!opaqueReady||cached->directional.direction.w!=0)){
            directInputCacheHits.fetch_add(1,std::memory_order_relaxed);return cached;
        }
        auto state=inventoryState.load(std::memory_order_acquire);
        if(!state||state->scope!=scope)return {};
        if(selectedInventoryFrame!=frame||selectedInventoryPluginFrame!=pluginFrame){
            selectedInventory.reset();selectedInventoryFrame=frame;selectedInventoryPluginFrame=pluginFrame;
            // Every consumer in the render frame sees the same local publication, including a cold empty selection.
            auto candidate=state->ready.load(std::memory_order_acquire);
            if(candidate&&candidate->scope==scope&&candidate->cell==state->currentCell.load(std::memory_order_acquire)&&candidate->scene==state->scene&&
                candidate->contextEpoch==state->contextEpoch.load(std::memory_order_acquire)&&
                candidate->settings==globals::features::dx12NativeScene.GetFullNativeLightSettings())selectedInventory=std::move(candidate);
        }
        DirectInputFrame result;
        result.frame=frame;result.pluginFrame=pluginFrame;result.scope=scope;result.geometryRevision=geometryRevision;
        if(selectedInventory){
            const auto& source=*selectedInventory;
            result.observedFrame=source.frame;result.inventoryLease=selectedInventory;
            result.points=source.points;result.packedUpload=source.packedUpload;
            if(result.packedUpload)result.packedPoints=result.packedUpload->records;
            result.preparedCount=source.preparedCount;result.rejectedPoints=source.rejected;result.clusters=source.clusters;
            result.available=true;
            preparedInputCount=uint32_t(source.prepared->lights.size());directInputCount=uint32_t(result.points.size());
            particleInputCount=source.particleCount;compatibilityMetadataCount=source.compatibility;
            spatialInputCount=source.inputCount;spatialOutputCount=source.groupedCount;spatialPlanApplied=true;
            spotInputCount=source.spotCount;
            shadowInputCount=source.shadowCount;nonShadowInputCount=uint32_t(result.points.size())-source.shadowCount;
        }
        float4 sunDirection{},sunColor{};
        if(globals::state->GetNativeDirectionalLight(frame,pluginFrame,sunDirection,sunColor)&&
            Finite({sunDirection.x,sunDirection.y,sunDirection.z})&&Finite({sunColor.x,sunColor.y,sunColor.z})){
            const float lengthSquared=sunDirection.x*sunDirection.x+sunDirection.y*sunDirection.y+sunDirection.z*sunDirection.z;
            if(lengthSquared>1e-8f&&std::isfinite(lengthSquared)){
                const float inv=1.0f/std::sqrt(lengthSquared);
                result.directional.direction={sunDirection.x*inv,sunDirection.y*inv,sunDirection.z*inv,1};
                using DX12Native::LightMath::ToLinear;
                result.directional.radiance={ToLinear(sunColor.x,false),ToLinear(sunColor.y,false),ToLinear(sunColor.z,false),globals::state->HasDirectionalShadows()?0.0f:1.0f};
                result.available=true;
            }
        }
        // A valid scene can publish zero direct radiance while its first local inventory is being built.
        result.available=true;
        auto published=std::make_shared<const DirectInputFrame>(std::move(result));
        directInputPublication.store(published,std::memory_order_release);
        return published;
    }
}
