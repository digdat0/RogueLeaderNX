// RL-NX: Stage 22b. Bounded whole-array native jobs; guest code stays on Core 1.
#pragma once
#include <cstdint>
using RlArrayKernel=void(*)(void*,uint32_t,uint32_t);
struct RlNativeJobTotals { uint64_t batches,elements,callerTicks,workerTicks,waitTicks,busyFallbacks; };
extern "C" bool rlnxNativeJobsEnabled();
void rlnxNativeJobsSet(bool on);
// RL-NX: False means no work was started. The caller then runs the original serial kernel.
extern "C" bool rlnxNativeArray(RlArrayKernel run,void* context,uint32_t elements,uint32_t grain);
// RL-NX (Stage158): Run workerRun(workerCtx) on Core 2 while caller runs callerRun(callerCtx) on Core 1, then join.
extern "C" bool rlnxNativeCore2(void(*workerRun)(void*),void* workerCtx,void(*callerRun)(void*),void* callerCtx);
RlNativeJobTotals rlnxNativeJobTotals();
void rlnxNativeJobsShutdown();
