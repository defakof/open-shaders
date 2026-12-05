#include "Features/DX12/DX12TaskScheduler.h"

#include <atomic>
#include <catch2/catch_test_macros.hpp>
#include <chrono>
#include <condition_variable>
#include <mutex>
#include <vector>

TEST_CASE("Native worker capacity rounds fifty percent upward", "[dx12][runtime-task]")
{
	using DX12::TaskWorkerCount;
	CHECK(TaskWorkerCount(0) == 1);
	CHECK(TaskWorkerCount(1) == 1);
	CHECK(TaskWorkerCount(3) == 2);
	CHECK(TaskWorkerCount(4) == 2);
	CHECK(TaskWorkerCount(5) == 3);
	CHECK(TaskWorkerCount(6) == 3);
	CHECK(TaskWorkerCount(8) == 4);
	CHECK(TaskWorkerCount(12) == 6);
	CHECK(TaskWorkerCount(16) == 8);
	CHECK(TaskWorkerCount(24) == 12);
	CHECK(TaskWorkerCount(32) == 16);
}

TEST_CASE("Independent native producers execute concurrently", "[dx12][runtime-task]")
{
	using namespace DX12;
	TaskScheduler scheduler(2);
	std::mutex mutex;
	std::condition_variable cv;
	unsigned entered = 0;
	bool release = false;
	const auto task = [&] {
		std::unique_lock lock(mutex);
		++entered;
		cv.notify_all();
		cv.wait(lock, [&] { return release; });
	};
	const bool first = scheduler.TrySubmit(TaskLane::Acceleration, task);
	const bool second = scheduler.TrySubmit(TaskLane::Grouping, task);
	bool concurrent = false;
	{
		std::unique_lock lock(mutex);
		concurrent = cv.wait_for(lock, std::chrono::seconds(2), [&] { return entered == 2; });
		release = true;
	}
	cv.notify_all();
	scheduler.Close();
	CHECK(first);
	CHECK(second);
	CHECK(concurrent);
	CHECK(scheduler.Snapshot().peakActive == 2);
	CHECK_FALSE(scheduler.TrySubmit(TaskLane::Acceleration, [] {}));
}

TEST_CASE("Serial model acquisition cannot occupy other native slots", "[dx12][runtime-task]")
{
	using namespace DX12;
	TaskScheduler scheduler(2);
	std::mutex mutex;
	std::condition_variable cv;
	bool entered = false, release = false, independent = false;
	std::atomic<unsigned> modelActive{ 0 }, overlap{ 0 }, completed{ 0 };
	const bool first = scheduler.TrySubmit(TaskLane::SceneModel, [&] {
		modelActive.fetch_add(1);
		{
			std::unique_lock lock(mutex);
			entered = true;
			cv.notify_all();
			cv.wait(lock, [&] { return release; });
		}
		modelActive.fetch_sub(1);
		completed.fetch_add(1);
	});
	const bool second = scheduler.TrySubmit(TaskLane::SceneModel, [&] {
		if (modelActive.fetch_add(1) != 0)
			overlap.fetch_add(1);
		modelActive.fetch_sub(1);
		completed.fetch_add(1);
	});
	const bool third = scheduler.TrySubmit(TaskLane::Clusters, [&] {
		std::scoped_lock lock(mutex);
		independent = true;
		cv.notify_all();
	});
	bool progressed = false;
	{
		std::unique_lock lock(mutex);
		progressed = cv.wait_for(lock, std::chrono::seconds(2), [&] { return entered && independent; });
		release = true;
	}
	cv.notify_all();
	scheduler.Close();
	CHECK(first);
	CHECK(second);
	CHECK(third);
	CHECK(progressed);
	CHECK(overlap.load() == 0);
	CHECK(completed.load() == 2);
}


TEST_CASE("Native reservation bounds capture before submission without occupying a worker", "[dx12][runtime-task]")
{
    using namespace DX12;
    TaskScheduler scheduler(1);
    std::vector<uint64_t> reservations;
    for (size_t i = 0; i < TaskLaneQueueLimit(TaskLane::Acceleration); ++i) {
        const auto id = scheduler.TryReserve(TaskLane::Acceleration);
        REQUIRE(id);
        reservations.push_back(id);
    }
    CHECK(scheduler.Snapshot().active == 0);
    CHECK_FALSE(scheduler.TryReserve(TaskLane::Acceleration));
    CHECK_FALSE(scheduler.TrySubmit(TaskLane::Acceleration, [] {}));
    const auto blockedGeneration=scheduler.CapacityGeneration();
    CHECK(scheduler.CompleteReservation(reservations.back()));
    CHECK(scheduler.CapacityGeneration()>blockedGeneration);
    reservations.pop_back();
    std::atomic<bool> ran{ false };
    CHECK(scheduler.CompleteReservation(reservations.back(), [&] { ran.store(true); }));
    reservations.pop_back();
    scheduler.Close();
    CHECK(ran.load());
    CHECK_FALSE(scheduler.CompleteReservation(reservations.front()));
    CHECK_FALSE(scheduler.TryReserve(TaskLane::Acceleration));
}

TEST_CASE("Texture residency participates in the dedicated native pool", "[dx12][runtime-task]")
{
    using namespace DX12;
    CHECK(TaskLaneLimit(TaskLane::TextureResidency,1)==1);
    CHECK(TaskLaneLimit(TaskLane::TextureResidency,8)==4);
    CHECK(TaskLaneQueueLimit(TaskLane::TextureResidency)>0);
    TaskScheduler scheduler(2);
    scheduler.SetLoading(true);
    std::atomic<bool> ran{false};
    REQUIRE(scheduler.TrySubmit(TaskLane::TextureResidency,[&]{ran.store(true);}));
    scheduler.Close();
    CHECK(ran.load());
}

TEST_CASE("Dequeued native tasks publish admission capacity", "[dx12][runtime-task]")
{
    using namespace DX12;
    TaskScheduler scheduler(1);
    const auto generation=scheduler.CapacityGeneration();
    std::atomic<uint64_t> observed{0};
    REQUIRE(scheduler.TrySubmit(TaskLane::ScenePrepare,[&]{observed.store(scheduler.CapacityGeneration());}));
    scheduler.Close();
    CHECK(observed.load()>generation);
}
