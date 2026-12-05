#pragma once

#include <Windows.h>
#include <cstdint>
#include <atomic>
#include <memory>
#include <mutex>

namespace DX12
{
	inline bool HasAvailableSystemMemory(uint64_t bytes)
	{
		MEMORYSTATUSEX memory{};
		memory.dwLength = sizeof(memory);
		return GlobalMemoryStatusEx(&memory) && bytes <= memory.ullAvailPhys && bytes <= memory.ullAvailPageFile;
	}
    // Global transient texture working set; reservations survive asynchronous GPU copies.
    class TextureSystemMemoryBudget
    {
        struct Lease
        {
            uint64_t bytes;
            explicit Lease(uint64_t size) : bytes(size) {}
            ~Lease() { Used().fetch_sub(bytes, std::memory_order_acq_rel); }
        };
        static std::atomic<uint64_t>& Used()
        {
            static auto* used = new std::atomic<uint64_t>{0};
            return *used;
        }
        static std::mutex& Gate()
        {
            static std::mutex gate;
            return gate;
        }
    public:
        static constexpr uint64_t kLimit = 768ull * 1024 * 1024;
        static constexpr uint64_t kReserve = 1024ull * 1024 * 1024;
        static uint64_t Bytes() { return Used().load(std::memory_order_acquire); }
        static std::shared_ptr<void> TryAcquire(uint64_t bytes)
        {
            std::scoped_lock lock(Gate());
            const auto used = Bytes();
            if (bytes > kLimit - used || !HasAvailableSystemMemory(kReserve + used + bytes))
                return {};
            Used().fetch_add(bytes, std::memory_order_acq_rel);
            try {
                return std::make_shared<Lease>(bytes);
            } catch (...) {
                Used().fetch_sub(bytes, std::memory_order_acq_rel);
                throw;
            }
        }
    };
}
