// RL-NX (Stage177): memory kept back for the moment the heap is full. LOGS 12232026-180026 (1.0.0) ended after 19 minutes in a
// small operator new: the image heap had just taken the last 32 MiB. The block is given back to the heap once, the caller
// tries again, and `taken` tells the renderer to drop its cached textures. arm() takes a new block when there is room again.
#pragma once
#include <atomic>
#include <cstddef>
#include <cstdlib>

namespace rlnx {
inline constexpr std::size_t kHeapReserve = 16u << 20;
struct HeapReserve {
    std::atomic<void*> block{nullptr};
    std::atomic<bool> taken{false};
    bool armed() const { return block.load(std::memory_order_relaxed) != nullptr; }
    bool arm() {
        if (armed()) return true;
        void* p = std::malloc(kHeapReserve);
        if (!p) return false;
        void* none = nullptr;
        if (!block.compare_exchange_strong(none, p)) std::free(p);
        return true;
    }
    // True: memory was given back, the allocation is worth another try.
    bool release() {
        void* p = block.exchange(nullptr);
        if (!p) return false;
        std::free(p);
        taken.store(true, std::memory_order_release);
        return true;
    }
};
}  // namespace rlnx
