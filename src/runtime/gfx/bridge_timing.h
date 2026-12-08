#pragma once

// RL-NX: Optional elapsed-time measurements for the GX bridge worker.
#include <array>
#include <atomic>
#include <cstdint>

namespace rt::gfx {

enum class BridgeWork { Parse, DisplayList, Texture, Vertex, Count };
using BridgeWorkTicks = std::array<uint64_t, static_cast<unsigned>(BridgeWork::Count)>;

extern std::atomic<bool> g_bridgeTiming;
bool bridgeTimingOn();
void setBridgeTiming(bool on);
BridgeWorkTicks bridgeWorkTicks();

class BridgeWorkScope {
public:
    explicit BridgeWorkScope(BridgeWork work) noexcept : work_(work) {
        if (g_bridgeTiming.load(std::memory_order_relaxed)) begin();
    }
    ~BridgeWorkScope() {
        if (start_) finish();
    }
    BridgeWorkScope(const BridgeWorkScope&) = delete;
    BridgeWorkScope& operator=(const BridgeWorkScope&) = delete;

private:
    void begin() noexcept;
    void finish() noexcept;

    BridgeWork work_;
    BridgeWorkScope* parent_ = nullptr;
    uint64_t start_ = 0;
    uint64_t children_ = 0;
};

}  // namespace rt::gfx
