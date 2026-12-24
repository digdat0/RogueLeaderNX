// RL-NX (Stage177): a submission the driver could not take in time. LOGS 12232026-180026 (1.0.0) ended at a level start with
// "kickoff failed: 2348-0006" (libnx Timeout) while the GPU was still working and the channel reported no error; deko3d ends the
// program on any failed kickoff. libnx only repeats a "try again" result itself. A failed kickoff keeps the entries and the fence
// count in the channel (nvGpuChannelKickoff clears them on success only), so the same kickoff can be made again.
#pragma once
#include <cstdint>

namespace rlnx::submit {
inline constexpr uint32_t kTimeout = 0x00000d5c;       // 2348-0006
inline constexpr uint64_t kGiveUpNs = 10'000'000'000;  // a GPU that takes nothing for this long is hung
inline constexpr uint64_t kPauseNs = 2'000'000;

// Repeats `kickoff` while it times out and `channelError` stays false, for at most kGiveUpNs. Returns the last result.
template <class Kickoff, class ChannelError, class Now, class Sleep>
uint32_t retry(uint32_t result, Kickoff&& kickoff, ChannelError&& channelError, Now&& now, Sleep&& sleep, unsigned& tries) {
    tries = 0;
    const uint64_t start = now();
    while (result == kTimeout && now() - start < kGiveUpNs && !channelError()) {
        sleep(kPauseNs);
        ++tries;
        result = kickoff();
    }
    return result;
}
}  // namespace rlnx::submit
