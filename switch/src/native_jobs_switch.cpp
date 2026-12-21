// RL-NX: Stage 22b. Two reusable workers process independent native array ranges.
#include "native_jobs.h"
#include <array>
#include <atomic>
#include <cstdlib>
#include <switch.h>
extern "C" void pc_log_line(const char*,...);
extern "C" void rlnxNativeThreadStarted(unsigned);
namespace {
struct Work { RlArrayKernel run;void* context;uint32_t begin,end;bool measured; };
struct Worker {
    Thread thread{};UEvent work{},finished{};Work job{};
    std::atomic<bool> pending{false},done{false};bool started=false;unsigned index;
};
Worker s_workers[2];
std::atomic<bool> s_enabled{false},s_stop{false};
std::atomic_flag s_slot=ATOMIC_FLAG_INIT;
bool s_verified=false;
std::atomic<uint64_t> s_batches{0},s_elements{0},s_caller{0},s_worker{0},s_wait{0},s_busy{0};
constexpr uint64_t kWaitSlice=50'000'000;
bool envOn(const char* key){const char* p=std::getenv(key);return p&&*p&&*p!='0';}
void worker(void* pointer) {
    auto& w=*static_cast<Worker*>(pointer);rlnxNativeThreadStarted(w.index);
    while(!s_stop.load(std::memory_order_acquire)) {
        if(R_FAILED(waitSingle(waiterForUEvent(&w.work),kWaitSlice)))continue;
        if(!w.pending.exchange(false,std::memory_order_acq_rel))continue;
        const Work job=w.job;const auto start=armGetSystemTick();
        job.run(job.context,job.begin,job.end);
        if(job.measured)s_worker.fetch_add(armGetSystemTick()-start,std::memory_order_relaxed);
        w.done.store(true,std::memory_order_release);ueventSignal(&w.finished);
    }
}
// RL-NX: The slot is held through the join. Worker pointers never outlive the caller's batch.
bool execute(RlArrayKernel run,void* context,uint32_t elements,uint32_t grain,bool measured) {
    if(!run || elements<3 || !grain || elements/3<grain)return false;
    if(s_slot.test_and_set(std::memory_order_acquire)) {
        if(measured)s_busy.fetch_add(1,std::memory_order_relaxed);return false;
    }
    const uint32_t first=elements/3,second=first*2;
    const uint32_t starts[2]={first,second},ends[2]={second,elements};
    for(unsigned i=0;i<2;++i) {
        auto& w=s_workers[i];w.done.store(false,std::memory_order_relaxed);
        w.job={run,context,starts[i],ends[i],measured};
        w.pending.store(true,std::memory_order_release);ueventSignal(&w.work);
    }
    const auto start=armGetSystemTick();run(context,0,first);const auto waitStart=armGetSystemTick();
    for(auto& w:s_workers)while(!w.done.load(std::memory_order_acquire))
        waitSingle(waiterForUEvent(&w.finished),kWaitSlice);
    if(measured) {
        s_caller.fetch_add(waitStart-start,std::memory_order_relaxed);
        s_wait.fetch_add(armGetSystemTick()-waitStart,std::memory_order_relaxed);
        s_elements.fetch_add(elements,std::memory_order_relaxed);s_batches.fetch_add(1,std::memory_order_relaxed);
    }
    s_slot.clear(std::memory_order_release);return true;
}
} // namespace
extern "C" bool rlnxNativeJobsEnabled(){return s_enabled.load(std::memory_order_acquire);}
void rlnxNativeJobsShutdown() {
    s_enabled.store(false,std::memory_order_release);s_stop.store(true,std::memory_order_release);
    for(auto& w:s_workers)if(w.started)ueventSignal(&w.work);
    for(auto& w:s_workers)if(w.started){threadWaitForExit(&w.thread);threadClose(&w.thread);w.started=false;}
    s_verified=false;
}
void rlnxNativeJobsSet(bool on) {
    // RL-NX: Oracle and watch modes must execute exclusively on the calling host thread.
    if(on&&(envOn("R2_ORACLE")||envOn("R2_DETERMINISTIC")||std::getenv("R2_WATCH")))on=false;
    if(on&&!s_workers[0].started) {
        u64 allowed=0;
        if(R_FAILED(svcGetInfo(&allowed,InfoType_CoreMask,CUR_PROCESS_HANDLE,0))||(allowed&5)!=5)on=false;
        if(on) {
            s_stop.store(false,std::memory_order_release);
            for(unsigned i=0;i<2;++i) {
                auto& w=s_workers[i];w.index=i;ueventCreate(&w.work,true);ueventCreate(&w.finished,true);
                const int core=i?2:0;
                Result rc=threadCreate(&w.thread,worker,&w,nullptr,0x10000,0x2D,core);
                if(R_SUCCEEDED(rc)) {
                    rc=svcSetThreadCoreMask(w.thread.handle,core,1ull<<core);
                    if(R_SUCCEEDED(rc))rc=threadStart(&w.thread);
                    if(R_FAILED(rc))threadClose(&w.thread);
                }
                if(R_FAILED(rc)){pc_log_line("[native-jobs] worker %u failed: %x",i,rc);rlnxNativeJobsShutdown();on=false;break;}
                w.started=true;
            }
        }
    }
    if(on&&!s_verified) {
        std::array<uint32_t,96> probe{};
        s_verified=execute([](void* p,uint32_t begin,uint32_t end){
            auto* values=static_cast<uint32_t*>(p);for(uint32_t i=begin;i<end;++i)values[i]=i+1;
        },probe.data(),probe.size(),16,false);
        for(unsigned i=0;i<probe.size();++i)s_verified&=probe[i]==i+1;
        pc_log_line("[native-jobs] two-worker hand-off self-test %s",s_verified?"passed":"failed");
    }
    s_enabled.store(on&&s_verified,std::memory_order_release);
    pc_log_line("[native-jobs] NATIVE JOBS %s (R2_NATIVE_JOBS / - menu NATIVE JOBS)",rlnxNativeJobsEnabled()?"on":"off");
}
extern "C" bool rlnxNativeArray(RlArrayKernel run,void* context,uint32_t elements,uint32_t grain) {
    return rlnxNativeJobsEnabled()&&execute(run,context,elements,grain,true);
}
// RL-NX (Stage158): Overlap a single independent native task on Core 2 (s_workers[1]) with caller work on Core 1.
extern "C" bool rlnxNativeCore2(void(*workerRun)(void*),void* workerCtx,void(*callerRun)(void*),void* callerCtx) {
    if(!rlnxNativeJobsEnabled() || !workerRun || !callerRun || !s_workers[1].started)return false;
    if(s_slot.test_and_set(std::memory_order_acquire)) {
        s_busy.fetch_add(1,std::memory_order_relaxed);return false;
    }
    struct Core2Tramp { void(*fn)(void*); void* ctx; };
    Core2Tramp tramp{workerRun,workerCtx};
    auto& w=s_workers[1];
    w.done.store(false,std::memory_order_relaxed);
    w.job={[](void* p,uint32_t,uint32_t){ auto* t=static_cast<Core2Tramp*>(p); t->fn(t->ctx); },&tramp,0,1,true};
    w.pending.store(true,std::memory_order_release);ueventSignal(&w.work);
    const auto start=armGetSystemTick();
    callerRun(callerCtx);
    const auto waitStart=armGetSystemTick();
    while(!w.done.load(std::memory_order_acquire))
        waitSingle(waiterForUEvent(&w.finished),kWaitSlice);
    s_caller.fetch_add(waitStart-start,std::memory_order_relaxed);
    s_wait.fetch_add(armGetSystemTick()-waitStart,std::memory_order_relaxed);
    s_batches.fetch_add(1,std::memory_order_relaxed);
    s_slot.clear(std::memory_order_release);
    return true;
}
RlNativeJobTotals rlnxNativeJobTotals() {
    return {s_batches.load(std::memory_order_relaxed),s_elements.load(std::memory_order_relaxed),
            s_caller.load(std::memory_order_relaxed),s_worker.load(std::memory_order_relaxed),
            s_wait.load(std::memory_order_relaxed),s_busy.load(std::memory_order_relaxed)};
}
