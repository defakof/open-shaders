#include "Features/DX12/DX12ControlMode.h"
#include "Features/DX12/DX12NativeAcquisition.h"
#include "Features/DX12/NativeOrdinaryMaterialReuse.h"
#include "../../package/Shaders/Common/NativeShadowRT.hlsli"
#include "Features/DX12/DX12FenceRetirementPolicy.h"
#include "Features/DX12/NativeLightPublication.h"
#include "Features/DX12/NativeShadowHistory.h"
#include "Features/DX12/SpatialGrid.h"
#include "Features/DX12/TilePreparationPolicy.h"
#include "Utils/RuntimeTaskGate.h"
#include "Features/DX12/CharacterPreparationPolicy.h"
#include "Features/DX12/AccelerationBatchPolicy.h"
#include "Features/DX12/DX12MaterialSnapshotBudget.h"
#include "Features/NativePBR/NativeTextureSubstitutionPolicy.h"
#include "Features/DX12/NativeWorldClusterMask.h"
#include "Features/DX12/NativeCasterBounds.h"
#include "Features/DX12/DX12NativeLightRecords.h"
#include "../../package/Shaders/Common/Vol2NativeFogRadiance.hlsli"

#include <atomic>
#include <catch2/catch_test_macros.hpp>
#include <latch>
#include <memory>
#include <thread>
#include <vector>

TEST_CASE("Runtime task admission shares the shader concurrency budget", "[dx12][runtime-task]")
{
	using Util::CanAdmitRuntimeTask;

	CHECK(CanAdmitRuntimeTask(false, false, false, 0, 1));
	CHECK(CanAdmitRuntimeTask(false, false, false, 3, 4));
	CHECK_FALSE(CanAdmitRuntimeTask(false, false, false, 4, 4));
	CHECK_FALSE(CanAdmitRuntimeTask(false, false, false, 0, 0));
	CHECK_FALSE(CanAdmitRuntimeTask(false, false, false, 0, -1));
	CHECK_FALSE(CanAdmitRuntimeTask(false, false, true, 0, 4));
	CHECK_FALSE(CanAdmitRuntimeTask(false, true, false, 0, 4));
	CHECK_FALSE(CanAdmitRuntimeTask(true, false, false, 0, 4));
}

TEST_CASE("Native preparation FIFO reserves shader capacity and bounds concurrency", "[dx12][runtime-task]")
{
	using Util::CanDispatchRuntimePreparation;
	using Util::CanQueueRuntimePreparation;
	CHECK(CanQueueRuntimePreparation(false, 15));
	CHECK_FALSE(CanQueueRuntimePreparation(false, 16));
	CHECK_FALSE(CanQueueRuntimePreparation(true, 0));
	using Util::RuntimePreparationLane;
	using Util::RuntimePreparationLaneHasCapacity;
	CHECK(RuntimePreparationLaneHasCapacity(RuntimePreparationLane::Rigid, 3));
	CHECK_FALSE(RuntimePreparationLaneHasCapacity(RuntimePreparationLane::Rigid, 4));
	CHECK(RuntimePreparationLaneHasCapacity(RuntimePreparationLane::Character, 0));
	CHECK(RuntimePreparationLaneHasCapacity(RuntimePreparationLane::Light, 0));
	CHECK_FALSE(RuntimePreparationLaneHasCapacity(RuntimePreparationLane::Count, 0));
	CHECK(CanDispatchRuntimePreparation(0, 0, 1, false, false));
	CHECK_FALSE(CanDispatchRuntimePreparation(0, 0, 1, false, true));
	CHECK(CanDispatchRuntimePreparation(1, 2, 4, false, true));
	CHECK_FALSE(CanDispatchRuntimePreparation(3, 3, 8, false, false));
	CHECK_FALSE(CanDispatchRuntimePreparation(1, 1, 2, false, true));
	CHECK_FALSE(CanDispatchRuntimePreparation(0, 0, 8, true, false));
	CHECK_FALSE(Util::RuntimePreparationFairTurn(15));
	CHECK(Util::RuntimePreparationFairTurn(16));
	CHECK(CanDispatchRuntimePreparation(0, 0, 1, true, true, true));
	CHECK(CanDispatchRuntimePreparation(0, 1, 2, true, true, true));
	CHECK_FALSE(CanDispatchRuntimePreparation(1, 1, 2, true, true, true));
	CHECK_FALSE(CanDispatchRuntimePreparation(0, 2, 2, true, true, true));
	CHECK_FALSE(CanDispatchRuntimePreparation(0, 4, 4, false, false));
}

TEST_CASE("A closed runtime gate rejects late fence continuations", "[dx12][runtime-task]")
{
	int admitted = 0;
	Util::RuntimeTaskGate gate([&](Util::RuntimeTaskGate::Task) {
		++admitted;
		return true;
	});
	CHECK_FALSE(gate.TrySubmit({}));
	CHECK(gate.TrySubmit([] {}));
	gate.Close();
	CHECK_FALSE(gate.TrySubmit([] {}));
	gate.Close();
	CHECK_FALSE(gate.TrySubmit([] {}));
	CHECK(admitted == 1);
}

TEST_CASE("Closing a runtime gate serializes against concurrent submitters", "[dx12][runtime-task]")
{
	std::atomic<bool> closed = false;
	std::atomic<bool> submittedAfterClose = false;
	Util::RuntimeTaskGate gate([&](Util::RuntimeTaskGate::Task) {
		if (closed.load(std::memory_order_acquire))
			submittedAfterClose.store(true, std::memory_order_release);
		return true;
	});
	std::latch ready(5);
	std::vector<std::jthread> submitters;
	for (int i = 0; i < 4; ++i) {
		submitters.emplace_back([&] {
			ready.arrive_and_wait();
			for (int attempt = 0; attempt < 256; ++attempt)
				(void)gate.TrySubmit([] {});
		});
	}
	ready.arrive_and_wait();
	gate.Close();
	closed.store(true, std::memory_order_release);
	for (auto& thread : submitters)
		thread.join();
	CHECK_FALSE(submittedAfterClose.load(std::memory_order_acquire));
	CHECK_FALSE(gate.TrySubmit([] {}));
}

TEST_CASE("Detailed runtime reservation preserves capacity permission and legacy admission", "[dx12][runtime-task]")
{
	using namespace Util;
	auto generation=std::make_shared<std::atomic<uint64_t>>(1);
	bool full=true;
	uint32_t attempts=0;
	RuntimeTaskGate gate(
		[](RuntimePreparationLane, RuntimeTaskGate::Task) { return true; },
		[&](RuntimePreparationLane) {
			++attempts;
			return RuntimeReservationResult{full ? 0u : 7u,
				full ? RuntimeReservationStatus::AwaitingCapacity : RuntimeReservationStatus::Admitted,
				generation->load()};
		},
		[](uint64_t id, RuntimeTaskGate::Task) { return id==7; }, generation);
	const auto denied=gate.TryReserveDetailed(RuntimePreparationLane::Material);
	CHECK(denied.id==0);
	CHECK(denied.status==RuntimeReservationStatus::AwaitingCapacity);
	CHECK(denied.capacityGeneration==1);
	for (uint32_t frame=0; frame<600; ++frame) {
		if (gate.CapacityGeneration()!=denied.capacityGeneration)
			(void)gate.TryReserveDetailed(RuntimePreparationLane::Material);
	}
	CHECK(attempts==1);
	full=false;
	generation->fetch_add(1);
	CHECK(gate.CapacityGeneration()!=denied.capacityGeneration);
	const auto admitted=gate.TryReserveDetailed(RuntimePreparationLane::Material);
	CHECK(admitted.status==RuntimeReservationStatus::Admitted);
	CHECK(admitted.id==7);
	CHECK(gate.CompleteReservation(admitted.id, [] {}));
	CHECK(gate.TryReserve(RuntimePreparationLane::Material)==7);
	gate.Close();
	CHECK(gate.TryReserveDetailed(RuntimePreparationLane::Material).status==RuntimeReservationStatus::Closed);
	CHECK(gate.TryReserve(RuntimePreparationLane::Material)==0);
}

TEST_CASE("GPU retirement requires a real completion or device removal", "[dx12][fence]")
{
	using DX12Native::FenceValueRetired;
	using DX12Native::kUntrackedFenceValue;

	CHECK(FenceValueRetired(false, 0, 0));
	CHECK_FALSE(FenceValueRetired(false, kUntrackedFenceValue, 1));
	CHECK_FALSE(FenceValueRetired(true, 4, 5));
	CHECK(FenceValueRetired(true, 5, 5));
	CHECK(FenceValueRetired(true, 6, 5));
	CHECK_FALSE(FenceValueRetired(true, kUntrackedFenceValue - 1, kUntrackedFenceValue));
	CHECK(FenceValueRetired(true, kUntrackedFenceValue, 5));
	CHECK(FenceValueRetired(true, kUntrackedFenceValue, kUntrackedFenceValue));
}

TEST_CASE("DX12 grid sizes and predictive ordering retain their existing contract", "[dx12][grid]")
{
	constexpr std::array<uint32_t, 7> expected{ 4096, 6144, 8192, 10240, 12288, 14336, 16384 };
	CHECK(DX12::kSubcellSizes == expected);
	CHECK(DX12::kGridCapacity == 9);
	CHECK(DX12::kPredictiveCapacity == 16);
	CHECK(DX12::kPredictiveSideCount == 12);

	const auto active = DX12::Neighborhood(1, DX12::kMinSubcellSize, -1.0, 0.0);
	const auto predictive = DX12::PredictiveNeighborhood(1, DX12::kMinSubcellSize, -1.0, 0.0);
	REQUIRE(active);
	REQUIRE(predictive);
	const auto center = active->front();
	CHECK(center.x == -1);
	CHECK(center.y == 0);
	for (size_t i = 0; i < predictive->size(); ++i) {
		const auto& tile = (*predictive)[i];
		const auto dx = std::abs(tile.x - center.x);
		const auto dy = std::abs(tile.y - center.y);
		CHECK(std::max(dx, dy) == 2);
		CHECK((dx == 2 && dy == 2) == (i >= DX12::kPredictiveSideCount));
		CHECK_FALSE(std::ranges::contains(*active, tile));
		CHECK(std::ranges::count(*predictive, tile) == 1);
	}
}

TEST_CASE("DX12 empty tile classification distinguishes failure from completed enumeration", "[dx12][resources]")
{
	using DX12::ClassifyTilePreparation;
	using DX12::TilePreparationOutcome;
	CHECK(ClassifyTilePreparation(true, true, true, false) == TilePreparationOutcome::Empty);
	CHECK(ClassifyTilePreparation(true, true, false, false) == TilePreparationOutcome::EmptyPartial);
	CHECK(ClassifyTilePreparation(true, false, false, false) == TilePreparationOutcome::Retry);
	CHECK(ClassifyTilePreparation(false, true, true, false) == TilePreparationOutcome::Retry);
	CHECK(ClassifyTilePreparation(true, true, false, true) == TilePreparationOutcome::Partial);
	CHECK(ClassifyTilePreparation(true, true, true, true) == TilePreparationOutcome::Ready);
}

TEST_CASE("DX12 offloading has one quarter-resolution layout", "[dx12][shadow]")
{
	using namespace DX12Native;
	CHECK(NativeShadowOffloadExtent(1920) == 960);
	CHECK(NativeShadowOffloadExtent(1080) == 540);
	CHECK(NativeShadowOffloadExtent(1921) == 961);
	CHECK(NativeShadowOffloadExtent(1081) == 541);
	CHECK(NativeShadowOffloadExtent(1) == 1);
	CHECK(NativeShadowOffloadRenderCoordinate(0, 1920) == 1);
	CHECK(NativeShadowOffloadRenderCoordinate(959, 1920) == 1919);
	CHECK(NativeShadowOffloadRenderCoordinate(960, 1921) == 1920);
	CHECK(NativeShadowOffloadRenderCoordinate(0, 1) == 0);
	CHECK(kOffloadingBlend == 0.40f);
	CHECK(kOffloadingEmitterMultiplier == 0.30f);
	CHECK(kOffloadingFadeRange == 0.66f);
	CHECK(kOffloadingNearRadius == 16.0f);
}

TEST_CASE("DX12 full RT keeps the two accepted checkerboard layouts", "[dx12][shadow]")
{
	using namespace DX12Native;
	CHECK(SanitizeRTQuality(0) == kShadowQualityQuality);
	CHECK(SanitizeRTQuality(3) == kShadowQualityPerformance);
	CHECK(ShadowPhysicalWidth(ShadowLogicalExtent(1920, kShadowQualityQuality), kShadowQualityQuality) == 960);
	CHECK(ShadowLogicalExtent(1080, kShadowQualityQuality) == 1080);
	CHECK(ShadowPhysicalWidth(ShadowLogicalExtent(1920, kShadowQualityPerformance), kShadowQualityPerformance) == 480);
	CHECK(ShadowLogicalExtent(1080, kShadowQualityPerformance) == 540);
	CHECK(ShadowPhysicalWidth(ShadowLogicalExtent(1921, kShadowQualityQuality), kShadowQualityQuality) == 961);
	CHECK(ShadowPhysicalWidth(ShadowLogicalExtent(1921, kShadowQualityPerformance), kShadowQualityPerformance) == 481);
	CHECK(ShadowLogicalExtent(1081, kShadowQualityPerformance) == 541);
	CHECK(ShadowLogicalX(0, 0, 0) == 0);
	CHECK(ShadowLogicalX(0, 0, 1) == 1);
	CHECK(ShadowLogicalX(0, 1, 0) == 1);
	CHECK(ShadowLogicalX(0, 1, 1) == 0);
	CHECK(ShadowRenderCoordinate(480, 961, kShadowQualityPerformance) == 960);
	CHECK(ShadowEmitterMultiplier(kShadowQualityQuality) == 0.65f);
	CHECK(ShadowEmitterMultiplier(kShadowQualityPerformance) == 0.15f);
	CHECK(ShadowEmitterMultiplier(kShadowQualityOffloading) == 0.30f);
	CHECK(ShadowVariant(kShadowQualityOffloading) == 0);
	CHECK(ShadowVariant(kShadowQualityQuality) == 1);
	CHECK(ShadowVariant(kShadowQualityPerformance) == 2);
}

TEST_CASE("Per-light visibility preserves ordinary trace variants and bounds array capacity", "[dx12][shadow]")
{
	using namespace DX12Native;
	CHECK(ShadowTraceVariant(kShadowQualityOffloading, true) == 0u);
	CHECK(ShadowTraceVariant(kShadowQualityQuality, false) == 1u);
	CHECK(ShadowTraceVariant(kShadowQualityPerformance, false) == 2u);
	CHECK(ShadowTraceVariant(kShadowQualityQuality, true) == 3u);
	CHECK(ShadowTraceVariant(kShadowQualityPerformance, true) == 4u);
	CHECK(ShadowTraceVariant(kShadowQualityPerformance, true) < kShadowTracePipelineCount);
	CHECK(ShadowVisibilityCount(4096u, false) == 0u);
	CHECK(ShadowVisibilityCount(0u, true) == 0u);
	CHECK(ShadowVisibilityCount(1u, true) == 1u);
	CHECK(ShadowVisibilityCount(4096u, true) == kMaxLightVisibilitySlots);
	CHECK(ShadowVisibilityCapacity(0u) == 0u);
	CHECK(ShadowVisibilityCapacity(1u) == 2u);
	CHECK(ShadowVisibilityCapacity(kMaxLightVisibilitySlots) == kMaxLightVisibilitySlots);
}

namespace
{
	struct ConsolidationLight
	{
		struct Vector
		{
			float x, y, z;
		};
		uint32_t referenceID = 0, flags = 0;
		Vector position{}, color{ 1, 1, 1 };
		float radius = 100, fade = 1, emitterRadius = 0, falloffExponent = 1;
		uint64_t runtimeIdentity = 0;
		uint32_t unifiedCount = 1;
	};
}

TEST_CASE("Full-shadow consolidation preserves prepared authority", "[dx12][shadow]")
{
	using namespace DX12Native;
	using Light = ConsolidationLight;
	const std::vector<Light> prepared{ { .referenceID = 10, .position = { 0, 0, 0 }, .fade = 2 } };
	const std::vector<Light> runtime{
		{ .referenceID = 20, .position = { 128, 0, 0 }, .runtimeIdentity = 1 },
		{ .referenceID = 20, .position = { 132, 0, 0 }, .runtimeIdentity = 2 },
		{ .referenceID = 20, .position = { 136, 0, 0 }, .runtimeIdentity = 3 }
	};
	auto result = ConsolidateFullShadowLights<Light>(prepared, runtime, 64, 128);
	REQUIRE(result.size() == 2);
	CHECK(SamePreparedShadowLight(result[0], prepared[0]));
	CHECK(result[1].unifiedCount == 2);
	CHECK(result[1].color.x * result[1].fade == 1);
	CHECK(result[1].position.x == 134);
	result = ConsolidateFullShadowLights<Light>(prepared, runtime, 0, 0);
	CHECK(result.size() == 4);
	CHECK(SanitizeFullShadowRadius(63) == 64);
	CHECK(SanitizeFullShadowRadius(513) == 512);
}

TEST_CASE("Full-shadow runtime grouping is owner-aware and deterministic", "[dx12][shadow]")
{
	using namespace DX12Native;
	using Light = ConsolidationLight;
	std::vector<Light> runtime{
		{ .referenceID = 7, .position = { -2, 0, 0 }, .color = { 1, 0, 0 }, .radius = 100, .fade = 2, .runtimeIdentity = 1 },
		{ .referenceID = 7, .position = { 2, 0, 0 }, .color = { 0, 1, 0 }, .radius = 200, .fade = 3, .runtimeIdentity = 2 },
		{ .referenceID = 7, .position = { 100, 0, 0 }, .runtimeIdentity = 3 },
		{ .referenceID = 8, .position = { 0, 0, 0 }, .runtimeIdentity = 4 },
		{ .referenceID = 0, .position = { 0, 0, 0 }, .runtimeIdentity = 5 },
		{ .referenceID = 0, .position = { 0, 0, 0 }, .runtimeIdentity = 6 }
	};
	const auto result = ConsolidateFullShadowLights<Light>({}, runtime, 64, 0);
	REQUIRE(result.size() == 5);
	CHECK(result[0].unifiedCount == 2);
	CHECK(result[0].color.x == 0);
	CHECK(result[0].color.y == 1);
	CHECK(result[0].color.z == 0);
	CHECK(result[0].fade == 3);
	CHECK(result[0].radius == 200);
	CHECK(result[0].position.x > 0);
	CHECK(result[0].position.x < 2);
	std::ranges::reverse(runtime);
	const auto reordered = ConsolidateFullShadowLights<Light>({}, runtime, 64, 0);
	REQUIRE(reordered.size() == result.size());
	for (size_t i = 0; i < result.size(); ++i) {
		CHECK(SamePreparedShadowLight(result[i], reordered[i]));
		CHECK(result[i].runtimeIdentity == reordered[i].runtimeIdentity);
	}
}

TEST_CASE("Four equal brazier emitters retain one peak emission", "[dx12][shadow]")
{
	using namespace DX12Native;
	using Light = ConsolidationLight;
	const std::vector<Light> runtime{
		{ .referenceID = 7, .position = { -12, 0, 0 }, .runtimeIdentity = 1 },
		{ .referenceID = 7, .position = { 12, 0, 0 }, .runtimeIdentity = 2 },
		{ .referenceID = 7, .position = { 0, -12, 0 }, .runtimeIdentity = 3 },
		{ .referenceID = 7, .position = { 0, 12, 0 }, .runtimeIdentity = 4 }
	};
	const auto result = ConsolidateFullShadowLights<Light>({}, runtime, 64, 0);
	REQUIRE(result.size() == 1);
	CHECK(result.front().unifiedCount == 4);
	CHECK(result.front().color.x * result.front().fade == 1);
	CHECK(result.front().position.x == 0);
	CHECK(result.front().position.y == 0);
	const std::vector<Light> prepared{ { .referenceID = 9, .position = { 0, 0, 0 } } };
	const auto excluded = ConsolidateFullShadowLights<Light>(prepared, runtime, 64, 128);
	REQUIRE(excluded.size() == 1);
	CHECK(SamePreparedShadowLight(excluded.front(), prepared.front()));
	CHECK(excluded.front().unifiedCount == 1);
}

TEST_CASE("Prepared peak replacement is opt-in and assigned once", "[dx12][shadow]")
{
	using namespace DX12Native;
	using Light = ConsolidationLight;
	const std::vector<Light> prepared{
		{ .referenceID = 1, .position = { 0, 0, 0 }, .color = { 1, 2, 3 }, .radius = 300, .fade = 2 },
		{ .referenceID = 2, .position = { 100, 0, 0 }, .fade = 3 }
	};
	const std::vector<Light> runtime{
		{ .referenceID = 7, .position = { 10, 0, 0 }, .color = { 3, 1, 0 }, .fade = 2, .runtimeIdentity = 1 },
		{ .referenceID = 8, .position = { 50, 0, 0 }, .runtimeIdentity = 2 },
		{ .referenceID = 9, .position = { 99, 0, 0 }, .runtimeIdentity = 3 }
	};
	const auto disabled = ConsolidateFullShadowLights<Light>(prepared, runtime, 128, 256, false);
	REQUIRE(disabled.size() == 2);
	CHECK(SamePreparedShadowLight(disabled[0], prepared[0]));
	CHECK(SamePreparedShadowLight(disabled[1], prepared[1]));
	const auto enabled = ConsolidateFullShadowLights<Light>(prepared, runtime, 128, 256, true);
	REQUIRE(enabled.size() == 2);
	CHECK(enabled[0].color.x * enabled[0].fade == 2);
	CHECK(enabled[0].color.y * enabled[0].fade == 4);
	CHECK(enabled[0].color.z * enabled[0].fade == 6);
	CHECK(enabled[1].color.x * enabled[1].fade == 3);
	CHECK(enabled[0].position.x == prepared[0].position.x);
	CHECK(enabled[0].radius == prepared[0].radius);
	CHECK(enabled[0].referenceID == prepared[0].referenceID);
	CHECK(ConsolidateFullShadowLights<Light>(prepared, runtime, 0, 0, true).size() == 5);
}

TEST_CASE("Full RT restores the established game-unit defaults", "[dx12][shadow]")
{
	using namespace DX12Native;
	CHECK(kDefaultRuntimeUnificationRadius == 128);
	CHECK(kDefaultPreparedExclusionRadius == 256);
	CHECK(kFullShadowRadiusMax == 512);
	CHECK(kFullShadowRadiusStep == 4);
}

TEST_CASE("Native light observation interval handles frame wrap", "[dx12][shadow]")
{
	using namespace DX12Native;
	CHECK(kDefaultLightObservationFrames == 30);
	CHECK_FALSE(NativeLightObservationDue(129, 100, kDefaultLightObservationFrames));
	CHECK(NativeLightObservationDue(130, 100, kDefaultLightObservationFrames));
	CHECK_FALSE(NativeLightObservationDue(107, 100, 8));
	CHECK(NativeLightObservationDue(108, 100, 8));
	CHECK(NativeLightObservationDue(3, UINT32_MAX - 4, 8));
	CHECK_FALSE(NativeLightObservationDue(100, 100, 0));
	CHECK(NativeLightObservationDue(220, 100, UINT32_MAX));
}

TEST_CASE("Native light revision equality includes emission and identity", "[dx12][shadow]")
{
	using namespace DX12Native;
	using Light = ConsolidationLight;
	const std::vector<Light> original{ { .referenceID = 1, .runtimeIdentity = 7 } };
	auto changed = original;
	CHECK(SameNativeLightInventory<Light>(original, changed));
	changed[0].color.x += 1;
	CHECK_FALSE(SameNativeLightInventory<Light>(original, changed));
	changed = original;
	changed[0].runtimeIdentity += 1;
	CHECK_FALSE(SameNativeLightInventory<Light>(original, changed));
	changed = original;
	changed[0].unifiedCount += 1;
	CHECK_FALSE(SameNativeLightInventory<Light>(original, changed));
	CHECK_FALSE(SameNativeLightInventory<Light>(original, {}));
}

TEST_CASE("Native packed records preserve the consolidated shadow ABI", "[dx12][shadow]")
{
	using namespace DX12Native;
	const ConsolidationLight light{ .referenceID = 0x12345678u, .position = { 1, 2, 3 }, .color = { 4, 4, 4 }, .radius = 200, .fade = 2, .emitterRadius = 5 };
	const auto packed = PackNativeLight(light);
	static_assert(sizeof(PackedNativeLight) == 32);
	CHECK(packed[0][0] == 1);
	CHECK(packed[0][3] == 200);
	CHECK(packed[1][0] == 8);
	CHECK(packed[1][1] == 25);
	CHECK(packed[1][2] == 5);
	CHECK(std::bit_cast<uint32_t>(packed[1][3]) == light.referenceID);
}

TEST_CASE("Loading destination uses the established spatial priority groups", "[dx12][runtime-task]")
{
	using namespace DX12;
	const auto order = LoadingPreparationOrder(42, 4096, -1, 8192);
	REQUIRE(order);
	CHECK(order->size() == 25);
	CHECK((order->front().key == SubcellKey{ 42, -1, 2 }));
	for (size_t i = 0; i < order->size(); ++i) {
		const auto& item = (*order)[i];
		CHECK(item.key.scope == 42);
		CHECK(item.predictive == (i >= kGridCapacity));
		CHECK(item.corner == (i >= kGridCapacity + kPredictiveSideCount));
		for (size_t j = 0; j < i; ++j)
			CHECK(item.key != (*order)[j].key);
	}
	CHECK_FALSE(LoadingPreparationOrder(0, 4096, 0, 0));
	CHECK_FALSE(LoadingPreparationOrder(42, 1024, 0, 0));
	CHECK_FALSE(LoadingPreparationOrder(42, 4096, std::numeric_limits<double>::infinity(), 0));
}

TEST_CASE("Native RT composite profiles retain finite temporal windows", "[dx12][shadow]")
{
	using namespace DX12Native;
	CHECK(ShadowReconstructionRadius(kShadowQualityQuality) == 1);
	CHECK(ShadowReconstructionRadius(kShadowQualityPerformance) == 2);
	CHECK(ShadowTemporalFrames(kShadowQualityQuality) == 2);
	CHECK(ShadowTemporalFrames(kShadowQualityPerformance) == 4);
	CHECK(ShadowTemporalFrames(kShadowQualityOffloading) == 1);
	CHECK_FALSE(ShadowFilterDirectSamples(kShadowQualityQuality));
	CHECK(ShadowFilterDirectSamples(kShadowQualityPerformance));
	CHECK_FALSE(ShadowClampHistory(kShadowQualityQuality));
	CHECK(ShadowClampHistory(kShadowQualityPerformance));
}

TEST_CASE("Native RT history accepts only compatible consecutive frames", "[dx12][shadow]")
{
	using namespace DX12Native;
	const ShadowHistoryStamp previous{ 10, 1920, 1080, kShadowQualityPerformance, 1, 2, 3, 3 };
	auto next = previous;
	++next.frame;
	CHECK(ShadowHistoryCount(previous, next) == 3);
	auto warming = previous;
	warming.samples = 1;
	CHECK(ShadowHistoryCount(warming, next) == 1);
	warming.samples = 2;
	CHECK(ShadowHistoryCount(warming, next) == 2);
	warming.samples = 4;
	CHECK(ShadowHistoryCount(warming, next) == 3);
	auto quality = previous;
	quality.quality = kShadowQualityQuality;
	auto nextQuality = quality;
	++nextQuality.frame;
	CHECK(ShadowHistoryCount(quality, nextQuality) == 1);
	CHECK(ShadowHistoryCount(previous, nextQuality) == 0);
	++next.width;
	CHECK(ShadowHistoryCount(previous, next) == 0);
	next = previous;
	next.frame += 2;
	CHECK(ShadowHistoryCount(previous, next) == 0);
	next = previous;
	++next.frame;
	++next.cell;
	CHECK(ShadowHistoryCount(previous, next) == 0);
	next = previous;
	++next.frame;
	++next.epoch;
	CHECK(ShadowHistoryCount(previous, next) == 0);
}

TEST_CASE("Interior fallback reuses only non-truncated enumerations", "[dx12][scene-prep]")
{
	using DX12::CanReuseWholeInterior;
	CHECK(CanReuseWholeInterior(true, false, true, true, false, false, false, true));
	CHECK_FALSE(CanReuseWholeInterior(false, false, true, true, false, false, false, true));
	CHECK_FALSE(CanReuseWholeInterior(true, true, true, true, false, false, false, true));
	CHECK_FALSE(CanReuseWholeInterior(true, false, false, true, false, false, false, true));
	CHECK_FALSE(CanReuseWholeInterior(true, false, true, false, false, false, false, true));
	CHECK_FALSE(CanReuseWholeInterior(true, false, true, true, true, false, false, true));
	CHECK_FALSE(CanReuseWholeInterior(true, false, true, true, false, true, false, true));
	CHECK_FALSE(CanReuseWholeInterior(true, false, true, true, false, false, true, true));
	CHECK_FALSE(CanReuseWholeInterior(true, false, true, true, false, false, false, false));
}

TEST_CASE("Exact shadow-light identity replaces its prepared placeholder", "[dx12][shadow]")
{
	using Light = ConsolidationLight;
	struct Emitter
	{
		Light value;
		uint32_t placedReference;
		bool shadowLight;
	};
	Light placed{};
	placed.referenceID = 11;
	Light runtime = placed;
	runtime.runtimeIdentity = 42;
	std::array<Light, 1> prepared{ placed };
	std::array<Emitter, 1> emitters{ Emitter{ runtime, 11, true } };
	DX12Native::NativeLightSettings settings;
	auto legacy = DX12Native::BuildNativeLightInventory<Light, Emitter>(prepared, emitters, settings, 16);
	REQUIRE(legacy.first.size() == 1);
	CHECK(legacy.first.front().runtimeIdentity == 0);
	settings.preserveShadowLights = true;
	auto exact = DX12Native::BuildNativeLightInventory<Light, Emitter>(prepared, emitters, settings, 16);
	REQUIRE(exact.first.size() == 1);
	CHECK(exact.first.front().runtimeIdentity == 42);
	CHECK(exact.second == 0);
}

TEST_CASE("GPU completion never accepts device removal or untracked submissions", "[dx12][fence]")
{
	using DX12Native::FenceValueCompleted;
	using DX12Native::kUntrackedFenceValue;
	CHECK(FenceValueCompleted(false, 0, 0));
	CHECK_FALSE(FenceValueCompleted(false, 5, 5));
	CHECK_FALSE(FenceValueCompleted(true, 4, 5));
	CHECK(FenceValueCompleted(true, 5, 5));
	CHECK(FenceValueCompleted(true, 6, 5));
	CHECK_FALSE(FenceValueCompleted(true, kUntrackedFenceValue, 5));
	CHECK_FALSE(FenceValueCompleted(true, kUntrackedFenceValue, kUntrackedFenceValue));
}

TEST_CASE("Failed scene preparation workers cannot admit requests", "[dx12][scene-prep]")
{
	using DX12::PreparationWorkerAcceptsRequest;
	CHECK_FALSE(PreparationWorkerAcceptsRequest(0, 0));
	CHECK(PreparationWorkerAcceptsRequest(5, 0));
	CHECK(PreparationWorkerAcceptsRequest(5, 4));
	CHECK_FALSE(PreparationWorkerAcceptsRequest(5, 5));
	CHECK_FALSE(PreparationWorkerAcceptsRequest(5, 6));
}

TEST_CASE("Scene preparation worker recovery is bounded", "[dx12][scene-prep]")
{
	CHECK(DX12::CanRestartPreparationWorker(0));
	CHECK(DX12::CanRestartPreparationWorker(DX12::kMaxPreparationWorkerRestarts - 1));
	CHECK_FALSE(DX12::CanRestartPreparationWorker(DX12::kMaxPreparationWorkerRestarts));
	CHECK_FALSE(DX12::CanRestartPreparationWorker(UINT32_MAX));
}

TEST_CASE("Full Native feature ownership excludes legacy lighting and upscaler fallback", "[dx12][ownership]")
{
	using namespace DX12;
	for (const auto kind : { CounterpartKind::LegacyMaterial, CounterpartKind::LegacyLighting, CounterpartKind::DeferredComposite }) {
		CHECK(SelectExecutionRole(FeatureBackend::Baseline, kind) == ExecutionRole::Baseline);
		CHECK(SelectExecutionRole(FeatureBackend::FullNative, kind) == ExecutionRole::Dormant);
	}
	CHECK(SelectExecutionRole(FeatureBackend::Baseline, CounterpartKind::NativeProducer) == ExecutionRole::Dormant);
	for (const auto kind : { CounterpartKind::NativeProducer, CounterpartKind::NativeComposite, CounterpartKind::RuntimeUpscaler })
		CHECK(SelectExecutionRole(FeatureBackend::FullNative, kind) == ExecutionRole::NativeAuthority);
	CHECK(SelectExecutionRole(FeatureBackend::Baseline, CounterpartKind::RuntimeUpscaler) == ExecutionRole::Baseline);
	CHECK(SelectExecutionRole(FeatureBackend::FullNative, CounterpartKind::Shared) == ExecutionRole::Baseline);
	CHECK(kDefaultControlMode == ControlMode::FullNative);
	CHECK(SelectFeatureBackend(true, kDefaultControlMode, false) == FeatureBackend::FullNative);
	CHECK(SelectFeatureBackend(false, kDefaultControlMode, false) == FeatureBackend::Baseline);
	CHECK(SelectFeatureBackend(true, kDefaultControlMode, true) == FeatureBackend::Baseline);
	CHECK(RequiresModeRestart(ControlMode::FullRT, ControlMode::FullNative));
	CHECK(RequiresModeRestart(ControlMode::FullNative, ControlMode::FullRT));
}

TEST_CASE("Actor capture cadence and asynchronous pose age are independent", "[dx12][character]")
{
    using namespace DX12Native;
    CHECK(ActorCaptureDue(101, 100, 1, true));
    CHECK_FALSE(ActorCaptureDue(101, 100, 2, true));
    CHECK(ActorCaptureDue(102, 100, 2, true));
    CHECK(ActorPoseAgeAllowed(104, 100, 1));
    CHECK(ActorPoseAgeAllowed(104, 100, 2));
    CHECK_FALSE(ActorPoseAgeAllowed(109, 100, 1));
    CHECK(ActorPoseAgeAllowed(109, 100, 2));
    CHECK_FALSE(ActorPoseAgeAllowed(110, 100, 2));
    CHECK(ActorRequestCompatible(1, 2, 1, 2));
    CHECK_FALSE(ActorRequestCompatible(1, 2, 1, 1));
    CHECK_FALSE(ActorRequestCompatible(1, 2, 2, 2));
    CHECK(ActorPoseAgeAllowed(0, UINT32_MAX, 1));
}

namespace
{
	void ExhaustAcquisitionRoutes(DX12Native::Acquisition::Coordinator& coordinator, const DX12Native::Acquisition::Ticket& ticket, bool additional = false)
	{
		using DX12Native::Acquisition::Route;
		REQUIRE(coordinator.Exhaust(ticket, Route::Prepared));
		REQUIRE(coordinator.Exhaust(ticket, Route::SharedCache));
		REQUIRE(coordinator.Exhaust(ticket, Route::EngineMetadata));
		if (additional) REQUIRE(coordinator.Exhaust(ticket, Route::NaturalDraw));
	}
}

TEST_CASE("Native acquisition deduplicates pending dependencies and bounds retries", "[dx12][acquisition]")
{
	using namespace DX12Native::Acquisition;
	Coordinator coordinator;
	Request request{{1, 2, 3, Dependency::Material, 4}, 1, 2, 0};
	const auto first = coordinator.Submit(request);
	REQUIRE(first.admitted);
	REQUIRE(coordinator.Begin(first.ticket));
	ExhaustAcquisitionRoutes(coordinator, first.ticket);
	REQUIRE(coordinator.Await(first.ticket, Route::NaturalDraw));
	request.consumers = 2;
	for (uint32_t frame = 0; frame < 600; ++frame) {
		const auto duplicate = coordinator.Submit(request);
		CHECK_FALSE(duplicate.admitted);
		CHECK(duplicate.ticket.serial == first.ticket.serial);
		CHECK(duplicate.permission == 0);
	}
	CHECK(coordinator.GetCounters().armed == 1);
	CHECK(coordinator.GetCounters().admitted == 1);
	REQUIRE(coordinator.ClaimNaturalDraw(first.ticket));
	CHECK_FALSE(coordinator.ClaimNaturalDraw(first.ticket));
	const auto partial = coordinator.Complete(first.ticket, State::Updated);
	CHECK(partial.permission == 1);
	CHECK_FALSE(coordinator.Submit(request).admitted);
	const auto retry = coordinator.Retry(first.ticket);
	REQUIRE(retry.admitted);
	CHECK_FALSE(coordinator.Begin(first.ticket));
	REQUIRE(coordinator.Begin(retry.ticket));
	REQUIRE(coordinator.Complete(retry.ticket, State::Unsupported).ticket);
	const auto last = coordinator.Retry(retry.ticket);
	REQUIRE(last.admitted);
	REQUIRE(coordinator.Begin(last.ticket));
	REQUIRE(coordinator.Complete(last.ticket, State::Unsupported).ticket);
	CHECK_FALSE(coordinator.Retry(last.ticket).admitted);
	CHECK(coordinator.GetCounters().retries == 2);
	coordinator.Reset();
	CHECK(coordinator.Read(last.ticket).state == State::Invalidated);
	CHECK(coordinator.Submit(request).ticket.serial != last.ticket.serial);
}

TEST_CASE("Native acquisition draw authorization is independent and disabled by default", "[dx12][acquisition]")
{
	using namespace DX12Native::Acquisition;
	Coordinator coordinator;
	Request request{{1, 2, 3, Dependency::Material, 4}, 1, 0, 0};
	const auto first = coordinator.Submit(request);
	REQUIRE(coordinator.Begin(first.ticket));
	ExhaustAcquisitionRoutes(coordinator, first.ticket, true);
	REQUIRE(coordinator.Await(first.ticket, Route::AdditionalDraw));
	CHECK_FALSE(coordinator.ClaimAdditionalDraw(first.ticket, 1, false));
	CHECK_FALSE(coordinator.ClaimAdditionalDraw(first.ticket, 1, true));
	REQUIRE(coordinator.ConfigureDrawPolicy({1, 1, 2, 1, false, true}));
	CHECK_FALSE(coordinator.ClaimAdditionalDraw(first.ticket, 1, false));
	REQUIRE(coordinator.ClaimAdditionalDraw(first.ticket, 1, true));
	request.key.property = 5;
	const auto second = coordinator.Submit(request);
	REQUIRE(coordinator.Begin(second.ticket));
	ExhaustAcquisitionRoutes(coordinator, second.ticket, true);
	REQUIRE(coordinator.Await(second.ticket, Route::AdditionalDraw));
	CHECK_FALSE(coordinator.ClaimAdditionalDraw(second.ticket, 2, true));
	REQUIRE(coordinator.FinishAdditionalDraw(first.ticket));
	CHECK_FALSE(coordinator.ClaimAdditionalDraw(second.ticket, 1, true));
	REQUIRE(coordinator.ClaimAdditionalDraw(second.ticket, 2, true));
	REQUIRE(coordinator.FinishAdditionalDraw(second.ticket));
	request.key.property = 6;
	const auto third = coordinator.Submit(request);
	REQUIRE(coordinator.Begin(third.ticket));
	ExhaustAcquisitionRoutes(coordinator, third.ticket, true);
	REQUIRE(coordinator.Await(third.ticket, Route::AdditionalDraw));
	CHECK_FALSE(coordinator.ClaimAdditionalDraw(third.ticket, 3, true));
	CHECK(coordinator.GetCounters().drawAuthorizations == 2);
}

TEST_CASE("Acquisition publication checks expanded requirements and scope atomically", "[dx12][acquisition]")
{
	using namespace DX12Native::Acquisition;
	Coordinator coordinator;
	Request request{{1, 2, 3, Dependency::Material, 4}, 1, 0, 1};
	const auto first = coordinator.Submit(request);
	REQUIRE(coordinator.Begin(first.ticket));
	request.consumers = 2;
	request.requirements = 3;
	CHECK_FALSE(coordinator.Submit(request).admitted);
	CHECK(coordinator.Read(first.ticket).requested == 3);
	const auto partial = coordinator.Publish(first.ticket, 1, 0, std::make_shared<const int>(7));
	CHECK(partial.state == State::Updated);
	CHECK(partial.Pending() == 2);
	CHECK(coordinator.Drain(1, 4).size() == 1);
	const auto retry = coordinator.Retry(first.ticket);
	REQUIRE(retry.admitted);
	CHECK(retry.subscription == first.subscription);
	CHECK(retry.ticket.serial != first.ticket.serial);
	REQUIRE(coordinator.Begin(retry.ticket));
	CHECK_FALSE(coordinator.Publish(first.ticket, 3, 0, std::make_shared<const int>(8)).ticket);
	CHECK_FALSE(coordinator.Publish(retry.ticket, 2, 0, std::make_shared<const int>(8)).ticket);
	const auto ready = coordinator.Publish(retry.ticket, 3, 0, std::make_shared<const int>(9));
	CHECK(ready.state == State::Ready);
	CHECK(coordinator.ReadPublication(retry.ticket).data);
	CHECK_FALSE(coordinator.Retire(retry.ticket, true));
	CHECK(coordinator.Drain(1, 4).size() == 1);
	const auto events = coordinator.Drain(2, 4);
	REQUIRE(events.size() == 1);
	CHECK(events.front().status.ticket.serial == retry.ticket.serial);
	CHECK(events.front().status.acquired == 3);
	CHECK_FALSE(coordinator.Retire(retry.ticket, false));
	CHECK(coordinator.Retire(retry.ticket, true));
	CHECK(coordinator.ReadPublication(retry.ticket).data);
	CHECK_FALSE(coordinator.Submit(request).admitted);
	REQUIRE(coordinator.InvalidateSource(request.key));
	CHECK_FALSE(coordinator.ReadPublication(retry.ticket).data);
	CHECK(coordinator.Drain(1, 4).size() == 1);
	CHECK(coordinator.Drain(2, 4).size() == 1);
	const auto again = coordinator.Submit(request);
	REQUIRE(coordinator.Begin(again.ticket));
	coordinator.Reset();
	CHECK_FALSE(coordinator.Publish(again.ticket, 3, 0, std::make_shared<const int>(10)).ticket);
	CHECK_FALSE(coordinator.ReadPublication(again.ticket).data);
	const auto invalidated = coordinator.Drain(2, 4);
	REQUIRE(invalidated.size() == 1);
	CHECK(invalidated.front().status.state == State::Invalidated);
}

TEST_CASE("Acquisition capacity recovers after cancellation delivery", "[dx12][acquisition]")
{
	using namespace DX12Native::Acquisition;
	Coordinator coordinator;
	Request request{{1, 1, 1, Dependency::Placement, 1}, 1, 0, 0};
	const auto first = coordinator.Submit(request);
	for (size_t i = 2; i <= Coordinator::kCapacity; ++i) {
		request.key.identity = i;
		REQUIRE(coordinator.Submit(request).admitted);
	}
	++request.key.identity;
	const auto denied = coordinator.Submit(request);
	CHECK_FALSE(denied.admitted);
	REQUIRE(coordinator.Cancel(first.ticket));
	CHECK_FALSE(coordinator.Retire(first.ticket, false));
	const auto cancelled = coordinator.Drain(1, 1);
	REQUIRE(cancelled.size() == 1);
	CHECK(cancelled.front().status.state == State::Cancelled);
	REQUIRE(coordinator.Retire(first.ticket, false));
	CHECK(coordinator.AdmissionGeneration() != denied.admissionGeneration);
	CHECK(coordinator.Submit(request).admitted);
}

TEST_CASE("Natural acquisition is single-claim across concurrent observers", "[dx12][acquisition]")
{
	using namespace DX12Native::Acquisition;
	Coordinator coordinator;
	Request request{{1, 2, 3, Dependency::Placement, 4}, 1, 0, 0};
	const auto first = coordinator.Submit(request);
	REQUIRE(coordinator.Begin(first.ticket));
	CHECK_FALSE(coordinator.Await(first.ticket, Route::NaturalDraw));
	ExhaustAcquisitionRoutes(coordinator, first.ticket);
	REQUIRE(coordinator.Await(first.ticket, Route::NaturalDraw));
	std::atomic<int> claims{0};
	{
		std::jthread a([&]{ if (coordinator.ClaimNaturalDraw(request.key)) ++claims; });
		std::jthread b([&]{ if (coordinator.ClaimNaturalDraw(request.key)) ++claims; });
	}
	CHECK(claims.load() == 1);
	CHECK_FALSE(coordinator.ClaimNaturalDraw(request.key));
	CHECK_FALSE(coordinator.Await(first.ticket, Route::NaturalDraw));
	CHECK(coordinator.GetCounters().disarmed == 1);
}

TEST_CASE("Cancellation invalidates an outstanding draw reservation", "[dx12][acquisition]")
{
	using namespace DX12Native::Acquisition;
	Coordinator coordinator;
	Request request{{1, 2, 3, Dependency::Material, 4}, 1, 0, 0};
	const auto first = coordinator.Submit(request);
	REQUIRE(coordinator.Begin(first.ticket));
	ExhaustAcquisitionRoutes(coordinator, first.ticket, true);
	REQUIRE(coordinator.Await(first.ticket, Route::AdditionalDraw));
	REQUIRE(coordinator.ConfigureDrawPolicy({1, 1, 2, 1, false, true}));
	REQUIRE(coordinator.ClaimAdditionalDraw(first.ticket, 1, true));
	REQUIRE(coordinator.Cancel(first.ticket));
	CHECK(coordinator.GetCounters().outstandingDraws == 0);
	CHECK_FALSE(coordinator.FinishAdditionalDraw(first.ticket));
	CHECK_FALSE(coordinator.Complete(first.ticket, State::Ready).ticket);
}

TEST_CASE("Immutable prepared classification hits avoid expensive acquisition", "[dx12][acquisition]")
{
	using namespace DX12Native::Acquisition;
	ImmutableSourceCache<int, uint32_t, uint32_t, 4> cache;
	auto revision = std::make_shared<const int>(1);
	int calls = 0;
	bool hit = false;
	const auto evaluate = [&](const int* source, uint32_t key) {
		++calls;
		return uint32_t(*source) * key;
	};
	for (int frame = 0; frame < 600; ++frame) {
		CHECK(cache.Get(revision, 7, evaluate, hit) == 7);
		CHECK(hit == (frame != 0));
	}
	CHECK(calls == 1);
	revision = std::make_shared<const int>(2);
	CHECK(cache.Get(revision, 7, evaluate, hit) == 14);
	CHECK_FALSE(hit);
	CHECK(calls == 2);
}

TEST_CASE("Abandoned scoped draw lease releases reservation and notifies", "[dx12][acquisition]")
{
	using namespace DX12Native::Acquisition;
	Coordinator coordinator(true);
	Request request{{1, 2, 3, Dependency::Placement, 4}, 1, 0, 1};
	CHECK_FALSE(coordinator.Submit(request).admitted);
	coordinator.Reset(1);
	const auto first = coordinator.Submit(request);
	REQUIRE(coordinator.Begin(first.ticket));
	ExhaustAcquisitionRoutes(coordinator, first.ticket, true);
	REQUIRE(coordinator.Await(first.ticket, Route::AdditionalDraw));
	REQUIRE(coordinator.ConfigureDrawPolicy({1, 1, 2, 1, false, true}));
	{
		auto lease = coordinator.ReserveAdditionalDraw(first.ticket, 1, true);
		REQUIRE(bool(lease));
		CHECK(coordinator.GetCounters().outstandingDraws == 1);
	}
	CHECK(coordinator.GetCounters().outstandingDraws == 0);
	CHECK(coordinator.GetCounters().abandonedDraws == 1);
	const auto events = coordinator.Drain(1, 4);
	REQUIRE(events.size() == 1);
	CHECK(events.front().status.state == State::Cancelled);
	coordinator.Reset(2);
	CHECK_FALSE(coordinator.Submit(request).admitted);
}

TEST_CASE("Mixed supported and unsupported properties are not certified ready", "[dx12][acquisition]")
{
	using namespace DX12Native::Acquisition;
	Coordinator coordinator;
	Request request{{1, 2, 3, Dependency::Material, 4}, 1, 0, 3};
	const auto first = coordinator.Submit(request);
	REQUIRE(coordinator.Begin(first.ticket));
	const auto mixed = coordinator.Publish(first.ticket, 1, 2, std::make_shared<const int>(1));
	CHECK(mixed.state == State::Updated);
	CHECK(mixed.acquired == 1);
	CHECK(mixed.unsupported == 2);
	CHECK(mixed.Pending() == 0);
	CHECK(coordinator.Drain(1, 4).size() == 1);
	CHECK(coordinator.Retire(first.ticket, true));
}

TEST_CASE("Retired negative acquisition remains suppressed until source invalidation", "[dx12][acquisition]")
{
	using namespace DX12Native::Acquisition;
	Coordinator coordinator;
	Request request{{1, 2, 3, Dependency::Material, 4}, 1, 0, 1};
	const auto first = coordinator.Submit(request);
	REQUIRE(coordinator.Begin(first.ticket));
	CHECK(coordinator.Publish(first.ticket, 0, 1, {}).state == State::Unsupported);
	CHECK(coordinator.Drain(1, 4).size() == 1);
	REQUIRE(coordinator.Retire(first.ticket, true));
	CHECK(coordinator.GetCounters().entries == 0);
	CHECK(coordinator.GetCounters().retainedResults == 1);
	for (uint32_t frame = 0; frame < 600; ++frame) {
		const auto result = coordinator.Submit(request);
		CHECK_FALSE(result.admitted);
		CHECK(result.unsupported == 1);
	}
	request.requirements = 3;
	const auto expanded = coordinator.Submit(request);
	REQUIRE(expanded.admitted);
	CHECK(expanded.subscription == first.subscription);
	CHECK(expanded.unsupported == 1);
	CHECK(expanded.Pending() == 2);
	REQUIRE(coordinator.Begin(expanded.ticket));
	REQUIRE(coordinator.InvalidateSource(request.key));
	CHECK_FALSE(coordinator.Publish(expanded.ticket, 2, 1, std::make_shared<const int>(1)).ticket);
	const auto events = coordinator.Drain(1, 4);
	REQUIRE(events.size() == 1);
	CHECK(events.front().status.state == State::Invalidated);
	++request.key.revision;
	CHECK(coordinator.Submit(request).admitted);
}

TEST_CASE("Ordinary raster cache requires live value and immutable source evidence", "[dx12][acquisition]")
{
	using namespace DX12Native::Acquisition;
	OrdinaryMaterialWitness cached;
	cached.observedShaderFlags = 7;
	cached.authoredShaderFlags = 9;
	cached.nifThinSurface = std::array<float, 4>{1, 2, 3, 4};
	cached.clampMode = 1;
	cached.uvTransform = {0, 0, 1, 1};
	auto live = cached;
	const auto textures = std::make_shared<const int>(1);
	const auto catalog = std::make_shared<const int>(2);
	uint32_t liveChecks = 0, fullObservations = 0;
	for (uint32_t frame = 0; frame < 600; ++frame) {
		++liveChecks;
		if (!CanReuseOrdinaryMaterial(cached, live, textures, textures, catalog, catalog)) ++fullObservations;
	}
	CHECK(liveChecks == 600);
	CHECK(fullObservations == 0);
	live.authoredShaderFlags = 10;
	CHECK_FALSE(CanReuseOrdinaryMaterial(cached, live, textures, textures, catalog, catalog));
	live = cached;
	live.nifThinSurface.reset();
	CHECK_FALSE(CanReuseOrdinaryMaterial(cached, live, textures, textures, catalog, catalog));
	live = cached;
	live.uvTransform[2] = 2;
	CHECK_FALSE(CanReuseOrdinaryMaterial(cached, live, textures, textures, catalog, catalog));
	live = cached;
	live.colorOffset = 0;
	CHECK_FALSE(CanReuseOrdinaryMaterial(cached, live, textures, textures, catalog, catalog));
	live = cached;
	CHECK_FALSE(CanReuseOrdinaryMaterial(cached, live, textures, std::make_shared<const int>(1), catalog, catalog));
	CHECK_FALSE(CanReuseOrdinaryMaterial(cached, live, textures, textures, catalog, std::make_shared<const int>(2)));
}

TEST_CASE("Rejected ordinary draw transfers acquired witness to observation without rereading", "[dx12][acquisition]")
{
	using namespace DX12Native::Acquisition;
	OrdinaryMaterialWitness cached;
	cached.authoredShaderFlags = 9;
	cached.observedShaderFlags = 7;
	cached.clampMode = 1;
	const auto textures = std::make_shared<const int>(1);
	const auto catalog = std::make_shared<const int>(2);
	uint32_t metadataAcquisitions = 0, rejected = 0, fullObservations = 0;
	for (uint32_t frame = 0; frame < 600; ++frame) {
		OrdinaryDrawWitness<int> draw;
		++metadataAcquisitions; // models the actual required live witness
		draw.material = cached;
		draw.textures = textures;
		if (frame == 300) {
			draw.material->nifFuzz = std::array<float, 2>{1, 2};
			draw.material->uvTransform = {0, 0, 2, 1};
			draw.textures = std::make_shared<const int>(3);
		}
		if (!CanReuseOrdinaryMaterial(cached, *draw.material, textures, draw.textures, catalog, catalog)) {
			++rejected;
			++fullObservations;
			OrdinaryMaterialWitness observed;
			ApplyOrdinaryMaterialWitness(observed, *draw.material);
			CHECK(MatchesOrdinaryMaterial(observed, *draw.material));
			CHECK(draw.textures != textures);
		}
	}
	CHECK(metadataAcquisitions == 600); // no false zero-acquisition claim
	CHECK(rejected == 1);
	CHECK(fullObservations == 1);
}

TEST_CASE("Shared SSE skin stream accepts authored influences and valid triangles", "[dx12][character]")
{
    using namespace DX12Native;
    CHECK(ActorSkinInfluenceAccepted(0.5f, 200, 256));
    CHECK_FALSE(ActorSkinInfluenceAccepted(0.5f, 256, 256));
    CHECK_FALSE(ActorSkinInfluenceAccepted(0.0f, 0, 256));
    CHECK_FALSE(ActorSkinInfluenceAccepted(-0.2f, 0, 256));
    CHECK(ActorSkinTriangleAccepted(0, 50, 99, 100));
    CHECK_FALSE(ActorSkinTriangleAccepted(0, 50, 100, 100));
    CHECK_FALSE(ActorSkinTriangleAccepted(0, 50, 50, 100));
}

TEST_CASE("Actor refits require stable geometry and periodically rebuild", "[dx12][character]")
{
    using namespace DX12Native;
    CHECK(ActorRefitAllowed(0, true, true));
    CHECK(ActorRefitAllowed(kMaxActorRefits - 1, true, true));
    CHECK_FALSE(ActorRefitAllowed(kMaxActorRefits, true, true));
    CHECK_FALSE(ActorRefitAllowed(0, false, true));
    CHECK_FALSE(ActorRefitAllowed(0, true, false));
}

TEST_CASE("Static BLAS batch uses aligned disjoint upload and scratch slices", "[dx12][acceleration]")
{
    using namespace DX12Native;
    BottomBatch batch;
    const auto allocation = [](uint64_t bytes, bool) { return bytes; };
    CHECK(batch.Add({ 100, 300, 512 }, 256, 4096, allocation));
    CHECK(batch.Add({ 100, 300, 512 }, 256, 4096, allocation));
    REQUIRE(batch.slices.size() == 2);
    CHECK(batch.slices[1].source == 256);
    CHECK(batch.slices[1].scratch == 512);
    CHECK(batch.slices[1].result == 512);
    CHECK(batch.resultBytes == 1024);
    CHECK_FALSE(batch.Add({ 4096, 4096, 4096 }, 256, 4096, allocation));
    CHECK(batch.overBudget);
}

TEST_CASE("Native direct light world masks preserve ordered emitter membership", "[dx12][lighting]")
{
    using namespace DX12Native::WorldClusters;
    const std::vector<Sphere> spheres{ { {-1024, 0, 0}, 16 }, { {1024, 0, 0}, 16 } };
    const auto grid = MakeGrid(spheres);
    REQUIRE(grid);
    const auto table = BuildMaskTable(*grid, spheres);
    REQUIRE(table.size() == kMaskHeaderWords + grid->Count());
    CHECK(table[0] == 1u);
    CHECK(table[1] == 2u);
    CHECK(table[2] == 1u);
    const auto cell = [&](const Sphere& sphere) {
        std::array<uint32_t,3> p{};
        for (uint32_t a=0;a<3;++a) p[a] = uint32_t(std::floor((sphere.center[a]-grid->origin[a])/grid->extent[a]));
        return p[0]+grid->size[0]*(p[1]+grid->size[1]*p[2]);
    };
    CHECK((table[kMaskHeaderWords+cell(spheres[0])] & 1u) != 0u);
    CHECK((table[kMaskHeaderWords+cell(spheres[0])] & 2u) == 0u);
    CHECK((table[kMaskHeaderWords+cell(spheres[1])] & 2u) != 0u);
    CHECK((table[kMaskHeaderWords+cell(spheres[1])] & 1u) == 0u);
}

TEST_CASE("Dynamic caster envelopes retain transformed geometry conservatively", "[dx12][character]")
{
    using DX12Native::CasterBounds;
    CasterBounds local;
    local.IncludePoint({-1.0f,-2.0f,-3.0f});
    local.IncludePoint({1.0f,2.0f,3.0f});
    const auto world = CasterBounds::Transform(local, {1,0,0,10,0,1,0,20,0,0,1,30});
    REQUIRE(world.Valid());
    const auto packed = world.Pack();
    CHECK(packed.lower[3] == 1.0f);
    CHECK(packed.lower[0] <= 9.0f);
    CHECK(packed.upper[2] >= 33.0f);
    CasterBounds uncertain;
    uncertain.Include(world);
    uncertain.Include(CasterBounds{});
    CHECK_FALSE(uncertain.Valid());
    CHECK(uncertain.Pack().lower[3] == 0.0f);
}

TEST_CASE("Player and NPC capture intervals can be independent", "[dx12][character]")
{
    using namespace DX12Native;
    CHECK(ActorCaptureDue(101, 100, 1, true));
    CHECK_FALSE(ActorCaptureDue(101, 100, 2, true));
    CHECK(ActorCaptureDue(102, 100, 2, true));
    CHECK_FALSE(ActorRequestCompatible(1, 1, 1, 2));
}

TEST_CASE("Shared native emitter ABI retains shadow and spotlight metadata", "[dx12][lighting]")
{
    DX12Native::DirectPointLight light;
    light.position = {1,2,3}; light.radiance = {4,5,6}; light.radius = 64;
    light.castsShadow = false; light.spot = true; light.worldToSpot[15] = 1;
    REQUIRE(DX12Native::ValidDirectLight(light));
    std::vector<DX12Native::DirectLightRecord> records;
    DX12Native::AppendDirectLightRecords(records, light);
    REQUIRE(records.size() == DX12Native::kDirectLightRecordVectors);
    const auto packed = DX12Native::PackDirectLightRecords(light);
    CHECK(std::ranges::equal(records, packed));
    auto second = light; second.position.x = 8; second.castsShadow = true;
    const auto secondPacked = DX12Native::PackDirectLightRecords(second);
    DX12Native::AppendDirectLightRecords(records, second);
    CHECK(std::ranges::equal(std::span(records).subspan(DX12Native::kDirectLightRecordVectors), secondPacked));
    CHECK(secondPacked[0][0] == 8);
    CHECK(secondPacked[1][3] == 0);
    CHECK(records[0][3] == 64);
    CHECK(records[1][3] == 1);
    CHECK(records[2][3] == 1);
    CHECK(records[6][3] == 1);
    light.radius = 0;
    CHECK_FALSE(DX12Native::ValidDirectLight(light));
}

TEST_CASE("Native fog radiance atlas has bounded age and exact RGB addressing", "[dx12][fog]")
{
    using namespace DX12Native;
    CHECK(FogRadianceWords(1,1,1)==51);
    CHECK(FogRadianceWords(240,135,64)==48+3ull*240*135*64);
    CHECK(FogRadianceAgeAccepted(10,8));
    CHECK_FALSE(FogRadianceAgeAccepted(10,7));
    CHECK(FogRadianceAgeAccepted(0,UINT32_MAX));
}

TEST_CASE("Native light hierarchy preserves all emitter indices across separate prepared and dynamic roots", "[dx12][lighting]")
{
    using namespace DX12Native;
    using namespace WorldClusters;
    std::vector<LightHierarchy::Emitter> lights;
    std::vector<Sphere> spheres;
    for(uint32_t i=0;i<96;++i) {
        Sphere sphere{{float(i*128),float((i%3)*256),0},32};
        spheres.push_back(sphere);
        lights.push_back({sphere.center,sphere.radius,1.0f,i,uint64_t(i)+1});
    }
    const auto first=LightHierarchy::Publish(1,1,lights,48);
    lights.back().center[0]+=16;
    const auto second=LightHierarchy::Publish(1,2,lights,48,&first);
    CHECK(second.prepared==first.prepared);
    CHECK(second.dynamic!=first.dynamic);
    const auto grid=MakeGrid(spheres);
    REQUIRE(grid);
    auto table=BuildMaskTable(*grid,spheres);
    REQUIRE(AppendHierarchy(table,first));
    REQUIRE(table[7]<=64);
    REQUIRE(table[15]>0);
    std::vector<bool> visited(lights.size());
    for(uint32_t lane=0;lane<table[7];++lane) {
        const auto start=table[table[3]+2*lane],end=table[table[3]+2*lane+1];
        for(uint32_t node=start;node<end;++node) {
            const auto token=table[table[11]+8*node+7];
            if(!(token&0x80000000u))continue;
            const auto index=token&0x7fffffffu;
            REQUIRE(index<visited.size());
            CHECK_FALSE(visited[index]);
            visited[index]=true;
        }
    }
    CHECK(std::ranges::all_of(visited,[](bool v){return v;}));
}

TEST_CASE("Compacted bottom levels pack at aligned offsets only when they commit fewer pages", "[dx12][acceleration]")
{
	using namespace DX12Native;
	constexpr uint64_t kPage = 64ull * 1024ull;

	const auto packed = PlanCompaction({ 1000, 500, 64 }, 256, 3 * kPage, kPage);
	REQUIRE(packed.offsets.size() == 3);
	CHECK(packed.offsets[1] == 1024);
	CHECK(packed.offsets[2] == 1536);
	CHECK(packed.bytes == 1600);

	CHECK(PlanCompaction({ 1000 }, 256, kPage, kPage).offsets.empty());
	CHECK(PlanCompaction({ kPage, kPage }, 256, 2 * kPage, kPage).offsets.empty());
	CHECK(PlanCompaction({ kPage, 0 }, 256, 8 * kPage, kPage).offsets.empty());
	CHECK(PlanCompaction({}, 256, kPage, kPage).offsets.empty());
}


TEST_CASE("Native material snapshot bytes follow publication ownership", "[dx12][material]")
{
    DX12::MaterialSnapshotBudget budget;
    auto lease=budget.TryAcquire(budget.kLimit-16);
    REQUIRE(lease);
    CHECK_FALSE(budget.TryAcquire(17));
    auto second=budget.TryAcquire(16);
    REQUIRE(second);
    CHECK(budget.Bytes()==budget.kLimit);
    auto consumer=lease;
    lease.reset();
    CHECK(budget.Bytes()==budget.kLimit);
    const auto generation=budget.Generation();
    consumer.reset();
    CHECK(budget.Bytes()==16);
    CHECK(budget.Generation()==generation+1);
    second.reset();
    CHECK(budget.Bytes()==0);
}

TEST_CASE("Full Native dummy substitution preserves protected texture paths and procedural water ownership","[dx12][material]")
{
    using namespace NativePBR::DummyTextures;
    CHECK(Canonical("Data\\Textures\\Architecture\\Wall.DDS")=="textures/architecture/wall.dds");
    CHECK(Canonical("../bad.dds").empty());
    const auto material=Canonical("textures/architecture/wall.dds");
    CHECK(Select(Use::Lighting,material,0,false)==Kind::White);
    CHECK(Select(Use::Lighting,material,1,false)==Kind::Normal);
    CHECK(Select(Use::Lighting,material,kUnmappedNormalSlot,false)==Kind::Normal);
    CHECK(Select(Use::Lighting,material,4,false)==Kind::Black);
    CHECK(Select(Use::Lighting,material,5,true)==Kind::Cube);
    CHECK(Select(Use::Protected,material,0,false)==Kind::None);
    CHECK(Select(Use::Lighting,"textures/effects/spell.dds",0,false)==Kind::None);
    CHECK(Select(Use::Lighting,"textures/interface/menu.dds",0,false)==Kind::None);
    CHECK(Select(Use::Water,"textures/water/noise.dds",kNoSlot,false)==Kind::Normal);
    CHECK(IsDummy(Asset(Kind::White)));
    CHECK(Select(Use::Lighting,Canonical(Asset(Kind::White)),0,false)==Kind::None);
    CHECK(RequestOriginal(Use::Lighting,Kind::Normal));
    CHECK_FALSE(RequestOriginal(Use::Water,Kind::Normal));
    CHECK(ProtectedModelPath("Meshes\\Effects\\MagicExplosion.nif"));
    CHECK(ProtectedModelPath("meshes/interface/menu.nif"));
    CHECK_FALSE(ProtectedModelPath("meshes/architecture/whiterun/wall.nif"));
    CHECK(IsDummy("Data\\Textures\\CommunityShaders\\NativePBR\\Dummy_White.dds"));
    CHECK(IsDummy("communityshaders/nativepbr/dummy_normal.dds"));
    CHECK(Select(Use::Water,"textures/effects/water_foam.dds",kNoSlot,false)==Kind::Normal);
}

#include "Features/DX12/DX12NativeWaterGeometryPolicy.h"
TEST_CASE("Native water plane instances cover negative Skyrim cells without opaque geometry","[dx12][water]")
{
    using namespace DX12Native::WaterGeometry;
    const auto window=Window(-1,0,4096);
    REQUIRE(window);
    CHECK(window->minX==-2);
    CHECK(window->maxX==0);
    CHECK(window->minY==-1);
    CHECK(window->maxY==1);
    const auto transform=PlaneTransform(-2,3,1,127.5f);
    REQUIRE(transform);
    CHECK((*transform)[0]==4096);
    CHECK((*transform)[3]==-8192);
    CHECK((*transform)[7]==12288);
    CHECK((*transform)[11]==127.5f);
    CHECK_FALSE(PlaneTransform(0,0,0,1));
    CHECK_FALSE(PlaneTransform(0,0,1,std::numeric_limits<float>::infinity()));
    CHECK(IsWaterInstance(0x80));
    CHECK_FALSE(IsWaterInstance(0xff));
}

TEST_CASE("World water coarse rectangles exclude attached cells without gaps or overlaps","[dx12][water]")
{
    using namespace DX12Native::WaterGeometry;
    std::vector<CellRectangle> rectangles{{-16,-16,32,32}};
    RemoveCell(rectangles,-1,-1);
    RemoveCell(rectangles,0,0);
    RemoveCell(rectangles,-1,-1);
    RemoveCell(rectangles,32,32);
    uint64_t area=0;
    for(const auto& r:rectangles) {
        area+=uint64_t(r.width)*r.height;
        REQUIRE(PlaneTransform(r,123.0f));
    }
    CHECK(area==1022);
    for(int y=-16;y<16;++y)
        for(int x=-16;x<16;++x) {
            unsigned count=0;
            for(const auto& r:rectangles)
                count+=x>=r.x && y>=r.y && x<int64_t(r.x)+r.width && y<int64_t(r.y)+r.height;
            CHECK(count==((x==y && (x==-1 || x==0))?0u:1u));
        }
}

#include "Features/NativeLLF/NativeLightSpatialPolicy.h"

TEST_CASE("NativeLLF parallel grouping agrees with serial discovery and isolates carried and spot sources","[dx12][nativellf]")
{
    using namespace NativeLLF::SpatialPolicy;
    Signature signature;
    signature.scope=1;signature.frame=10;signature.settings.unify=10;signature.settings.exclude=5;
    signature.prepared={{{0,0,0},1,1,false,false}};
    signature.runtime={{{3,0,0},2,2,false,false},{{30,0,0},3,3,false,false},
        {{39,0,0},4,4,false,false},{{48,0,0},5,5,false,false},
        {{31,0,0},6,6,true,false},{{32,0,0},7,7,false,true}};
    Publication serial;serial.signature=signature;BuildGrouping(serial);
    ParallelGrouping parallel(signature,3);
    parallel.BuildIndex(0);parallel.BuildIndex(1);
    parallel.FindAnchors(0,3);parallel.FindAnchors(3,signature.runtime.size());
    for(size_t i=0;i<parallel.forests.size();++i)parallel.Discover(i);
    parallel.Finish();
    const auto& grouping=parallel.publication->grouping;
    CHECK(grouping.preparedRuntime==serial.grouping.preparedRuntime);
    CHECK(grouping.runtimeGroups==serial.grouping.runtimeGroups);
    REQUIRE(grouping.preparedRuntime.size()==1);
    CHECK((grouping.preparedRuntime[0]==std::vector<size_t>{0}));
    REQUIRE(grouping.runtimeGroups.size()==3);
    CHECK((grouping.runtimeGroups[0]==std::vector<size_t>{1,2,3}));
    CHECK((grouping.runtimeGroups[1]==std::vector<size_t>{4}));
    CHECK((grouping.runtimeGroups[2]==std::vector<size_t>{5}));
}

TEST_CASE("Published GPU dependencies only wait across queues", "[dx12][fence]")
{
	using DX12Native::ProducerWait;
	using DX12Native::SelectProducerWait;
	CHECK(SelectProducerWait(true, true, 3, 5) == ProducerWait::None);
	CHECK(SelectProducerWait(false, true, 3, 5) == ProducerWait::CrossQueue);
	CHECK(SelectProducerWait(false, true, 5, 5) == ProducerWait::None);
	CHECK(SelectProducerWait(true, false, 0, 5) == ProducerWait::Invalid);
	CHECK(SelectProducerWait(true, true, 0, 0) == ProducerWait::Invalid);
	CHECK(SelectProducerWait(true, true, UINT64_MAX, 5) == ProducerWait::Invalid);
	CHECK(SelectProducerWait(true, true, 3, UINT64_MAX) == ProducerWait::Invalid);
}
