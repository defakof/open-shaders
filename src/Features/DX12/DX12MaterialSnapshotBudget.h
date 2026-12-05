#pragma once

#include <atomic>
#include <cstdint>
#include <memory>
#include <utility>

namespace DX12
{
    // Lease lifetime follows the immutable publication, not the queue entry.
    // Canceled tasks and GPU consumers retain their accounting until retirement.
    class MaterialSnapshotBudget
    {
        struct State
        {
            std::atomic<uint64_t> used{0}, generation{0};
        };
        struct Lease
        {
            std::shared_ptr<State> state;
            uint64_t bytes;
            Lease(std::shared_ptr<State> owner, uint64_t size) : state(std::move(owner)), bytes(size) {}
            ~Lease() {
                state->used.fetch_sub(bytes, std::memory_order_release);
                state->generation.fetch_add(1, std::memory_order_release);
            }
        };
        std::shared_ptr<State> state = std::make_shared<State>();

    public:
        static constexpr uint64_t kLimit = 256ull * 1024ull * 1024ull;
        uint64_t Bytes() const { return state->used.load(std::memory_order_acquire); }
        uint64_t Generation() const { return state->generation.load(std::memory_order_acquire); }
        std::shared_ptr<void> TryAcquire(uint64_t bytes) const
        {
            if (bytes > kLimit) return {};
            auto used = state->used.load(std::memory_order_acquire);
            do {
                if (bytes > kLimit - used) return {};
            } while (!state->used.compare_exchange_weak(used, used + bytes, std::memory_order_acq_rel));
            try {
                return std::make_shared<Lease>(state, bytes);
            } catch (...) {
                state->used.fetch_sub(bytes, std::memory_order_release);
                state->generation.fetch_add(1, std::memory_order_release);
                throw;
            }
        }
    };
}
