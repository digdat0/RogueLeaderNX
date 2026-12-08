#pragma once

// RL-NX: Fixed-slot texture decode worker. The caller joins before its buffers go out of scope.
#include <cstdint>

using RlTexRows = void (*)(void*, uint32_t, uint32_t);

struct RlTexJobTotals {
    uint64_t batches, rows, callerTicks, workerTicks, waitTicks, busyFallbacks;
};

extern "C" bool rlnxTexJobsEnabled();
extern "C" bool rlnxTexJobPair(RlTexRows run, void* context, uint32_t rows);
void rlnxTexJobsSet(bool enabled);
RlTexJobTotals rlnxTexJobTotals();
void rlnxTexJobsShutdown();
