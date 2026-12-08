// RL-NX: Execute a batch of disjoint texture tile rows on the caller and one helper.
#include "tex_jobs.h"

#include <array>  // RL-NX: worker self-test.
#include <atomic>
#include <cstdlib>
#include <switch.h>

extern "C" void pc_log_line(const char*, ...);
extern "C" void rlnxTexThreadStarted();

namespace {

struct Job {
    RlTexRows run;
    void* context;
    uint32_t split, rows;
    bool measured;  // RL-NX: keep the startup test out of gameplay counters.
};

Thread s_thread;
UEvent s_work, s_finished;
Job s_job;
bool s_verified = false;  // RL-NX: startup hand-off test.
bool s_started = false;  // Game thread owns worker creation and shutdown.
std::atomic<bool> s_enabled{false}, s_stop{false}, s_pending{false}, s_done{false};
std::atomic_flag s_slot = ATOMIC_FLAG_INIT;
std::atomic<uint64_t> s_batches{0}, s_rows{0}, s_callerTicks{0}, s_workerTicks{0}, s_waitTicks{0}, s_busyFallbacks{0};
constexpr uint64_t kWaitSliceNs = 50'000'000;

void worker(void*) {
    rlnxTexThreadStarted();
    while (!s_stop.load(std::memory_order_acquire)) {
        if (R_FAILED(waitSingle(waiterForUEvent(&s_work), kWaitSliceNs))) continue;
        if (!s_pending.exchange(false, std::memory_order_acq_rel)) continue;
        const Job job = s_job;
        const uint64_t start = armGetSystemTick();
        job.run(job.context, job.split, job.rows);
        if (job.measured) s_workerTicks.fetch_add(armGetSystemTick() - start, std::memory_order_relaxed);  // RL-NX:
        s_done.store(true, std::memory_order_release);
        ueventSignal(&s_finished);
    }
}

bool runPair(RlTexRows run, void* context, uint32_t rows, bool measured);  // RL-NX:

bool envOn(const char* key) {
    const char* value = std::getenv(key);
    return value && *value && *value != '0';
}

}  // namespace

extern "C" bool rlnxTexJobsEnabled() { return s_enabled.load(std::memory_order_acquire); }

void rlnxTexJobsSet(bool enabled) {
    if (enabled && (envOn("R2_ORACLE") || envOn("R2_DETERMINISTIC") || std::getenv("R2_WATCH"))) enabled = false;
    if (enabled && !s_started) {
        u64 allowed = 0;
        if (R_FAILED(svcGetInfo(&allowed, InfoType_CoreMask, CUR_PROCESS_HANDLE, 0)) || (allowed & 0x4) == 0) {
            enabled = false;
        } else {
            ueventCreate(&s_work, true);
            ueventCreate(&s_finished, true);
            Result rc = threadCreate(&s_thread, worker, nullptr, nullptr, 0x10000, 0x2E, 2);
            if (R_SUCCEEDED(rc)) {
                rc = svcSetThreadCoreMask(s_thread.handle, 2, 0x4);  // RL-NX: pin the helper away from the FIFO and guest.
                if (R_SUCCEEDED(rc)) rc = threadStart(&s_thread);
                if (R_FAILED(rc)) threadClose(&s_thread);
            }
            s_started = R_SUCCEEDED(rc);
            if (!s_started) pc_log_line("[tex-jobs] worker start failed: 0x%x", rc);
        }
    }
    if (enabled && s_started && !s_verified) {  // RL-NX: validate the real events and join before enabling the row.
        std::array<uint32_t, 16> probe{};
        const bool ran = runPair([](void* data, uint32_t begin, uint32_t end) {
            auto& output = *static_cast<std::array<uint32_t, 16>*>(data);
            for (uint32_t i = begin; i < end; ++i) output[i] = i + 1;
        }, &probe, probe.size(), false);
        s_verified = ran;
        for (uint32_t i = 0; i < probe.size(); ++i) s_verified &= probe[i] == i + 1;
        pc_log_line("[tex-jobs] worker self-test %s", s_verified ? "passed" : "failed");
    }
    s_enabled.store(enabled && s_verified, std::memory_order_release);
    pc_log_line("[tex-jobs] TEX JOBS %s (R2_TEX_JOBS / - menu TEX JOBS)", rlnxTexJobsEnabled() ? "on" : "off");
}

namespace {
// RL-NX: Shared kernel hand-off for actual texture batches and the startup check.
bool runPair(RlTexRows run, void* context, uint32_t rows, bool measured) {
    if (s_slot.test_and_set(std::memory_order_acquire)) {
        if (measured) s_busyFallbacks.fetch_add(1, std::memory_order_relaxed);  // RL-NX:
        return false;
    }
    s_done.store(false, std::memory_order_relaxed);
    const uint32_t split = (rows + 1) / 2;
    s_job = {run, context, split, rows, measured};  // RL-NX:
    s_pending.store(true, std::memory_order_release);
    ueventSignal(&s_work);

    const uint64_t start = armGetSystemTick();
    run(context, 0, split);
    const uint64_t waitStart = armGetSystemTick();
    while (!s_done.load(std::memory_order_acquire)) waitSingle(waiterForUEvent(&s_finished), kWaitSliceNs);
    if (measured) {  // RL-NX:
        s_callerTicks.fetch_add(waitStart - start, std::memory_order_relaxed);
        s_waitTicks.fetch_add(armGetSystemTick() - waitStart, std::memory_order_relaxed);
        s_rows.fetch_add(rows, std::memory_order_relaxed);
        s_batches.fetch_add(1, std::memory_order_relaxed);
    }
    s_slot.clear(std::memory_order_release);
    return true;
}

}  // namespace

// RL-NX: Only publish real texture work while the row is enabled.
extern "C" bool rlnxTexJobPair(RlTexRows run, void* context, uint32_t rows) {
    return rlnxTexJobsEnabled() && rows >= 2 && runPair(run, context, rows, true);
}

RlTexJobTotals rlnxTexJobTotals() {
    return {s_batches.load(std::memory_order_relaxed), s_rows.load(std::memory_order_relaxed),
            s_callerTicks.load(std::memory_order_relaxed), s_workerTicks.load(std::memory_order_relaxed),
            s_waitTicks.load(std::memory_order_relaxed), s_busyFallbacks.load(std::memory_order_relaxed)};
}

void rlnxTexJobsShutdown() {
    s_enabled.store(false, std::memory_order_relaxed);
    if (!s_started) return;
    // RL-NX: Aurora has joined its FIFO producer, so each submitted batch is already finished.
    s_stop.store(true, std::memory_order_release);
    ueventSignal(&s_work);
    threadWaitForExit(&s_thread);
    threadClose(&s_thread);
    s_started = false;
}
