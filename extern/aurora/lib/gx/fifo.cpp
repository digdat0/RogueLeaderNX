#include "fifo.hpp"

#include "../thread.hpp"
#include "command_processor.hpp"

#include <algorithm>
#include <atomic>
#include <condition_variable> // RL-NX (Stage121): dedicated CVs replace libstdc++ global atomic::wait mutex table.
#include <cstring>
#include <deque>       // RL-NX (Stage 7): frame boundaries
#include <functional>  // RL-NX (Stage 7)
#include <limits>
#include <mutex>
#include <vector> // RL-NX (Stage124): retired buffer list for lock-free steady-state process_to.

#include <tracy/Tracy.hpp>
#ifdef __SWITCH__
// RL-NX (Stage134): Lock-free libnx UEvent + system tick counter replace sWakeMutex/sWakeCv on Switch.
extern "C" {
#include <switch/arm/counter.h>
#include <switch/kernel/uevent.h>
#include <switch/kernel/wait.h>
}
#endif

// RL-NX: Stage 67 one saved control for both decoded handoffs, default OFF.
namespace { std::atomic<bool> s_gxDecoded{false},s_gxPrepared{false}; }
// RL-NX: Stage69 independent saved switch; record tags make live changes safe.
extern "C" void rlnxGxPreparedSet(int on) {
 s_gxPrepared.store(on!=0,std::memory_order_relaxed);
 aurora::Module{"gx-prepared"}.info("GX PREPARED {} (R2_GX_PREPARED / - menu GX PREPARED)",on?"on":"off");
}
extern "C" int rlnxGxPreparedOn(){return s_gxPrepared.load(std::memory_order_relaxed);}
extern "C" void rlnxGxPreparedTotals(uint64_t* out){for(unsigned i=0;i<6;++i)out[i]=rlnx::gxprep::published[i].load(std::memory_order_relaxed);}
extern "C" void rlnxGxDecodedSet(int on) {
  s_gxDecoded.store(on!=0,std::memory_order_relaxed);
  aurora::Module{"gx-decoded"}.info("GX DECODED {} (R2_GX_DECODED / - menu GX DECODED)",on?"on":"off");
}
extern "C" int rlnxGxDecodedOn() { return s_gxDecoded.load(std::memory_order_relaxed); }
namespace aurora::gx::fifo {
namespace detail {
uint8_t* sBufferData = nullptr;
uint32_t sBufferSize = 0;
uint32_t sBufferCapacity = 0;
uint32_t sDecodedBpAt=~0u; uint16_t sDecodedBpCount=0; // RL-NX: Stage 67.
bool sInDisplayList = false;
uint8_t* sDlBuffer = nullptr;
uint32_t sDlSize = 0;
uint32_t sDlWritePos = 0;
// RL-NX (Stage106/124): Exported to native_jobs.hpp for inline native_queue_enabled/reserve_native/commit_native.
bool sNativeQueueFast = false;
constexpr uint32_t kPublishChunk = 64u * 1024u; // RL-NX (Stage124): 64 KB chunks (was 16 KB) to cut publish/wake cadence 4x.
uint32_t sNextPublishOffset = kPublishChunk;
uint64_t sNativeQueued = 0;
thread_local bool sNativeOwner = false;
} // namespace detail

namespace {
using detail::sNativeQueueFast;
using detail::sNextPublishOffset;
using detail::sNativeQueued;
using detail::sNativeOwner;
constexpr Module Log{"aurora::gx::fifo"};
ProcessingMode sProcessingMode = ProcessingMode::Thread;
// Draws handed to the worker at once: waking it is a system call, too costly for every draw
// of a heavy frame (drain() still hands over everything at frame ends and sync points)
// RL-NX (Stage131): Raised 16 -> 64 to cut sWakeMutex contention (commit_native already publishes every 64 KiB).
constexpr uint32_t kDrawBatchSize = 64;

bool sFrameActive = false;
std::atomic<uint64_t> sNativePublished{0},sNativeExecuted{0},sNativeBytes{0},sNativeBackpressure{0};
uint32_t sPendingDraws = 0;
std::atomic<uint64_t> sPublished{0};
std::atomic<uint64_t> sProcessed{0};
uint64_t sStreamBase = 0;
uint64_t sPreparedEpoch=1; // RL-NX: Stage69 producer-only lifetime epoch.
std::mutex sBufferMutex;
std::atomic<uint32_t> sWorkerWake{0};
thread::Thread sWorkerThread;
std::atomic<DrawDoneCallback> sDrawDoneCallback{nullptr};

// RL-NX (Stage 7, from SFA-NX): notify only a side that is actually waiting. libstdc++'s atomic wait/notify is a
// shared mutex + condition variable on the Switch (no futex), so every unconditional notify_all was a lock the two
// cores fought over (SFA-NX build 2046: 3.3 ms a frame of svcArbitrateLock on the FIFO thread). The flag and the
// value are both seq_cst, so either the waiter sees the new value or the writer sees the flag.
std::atomic<bool> sWorkerSleeping{false};
std::atomic<uint32_t> sProcessedWaiters{0};

// RL-NX (Stage 7): frame overlap, ported from SFA-NX's Aurora (foxhollow extern/aurora/lib/gx/fifo.cpp). Without it
// the producer (RL-NX's GX bridge worker) waited in end_frame until this thread had decoded the whole frame
// (hardware build 14:45, level 22: 5-9 ms a frame, and the game thread then waited on the bridge worker). Now each
// frame's commands live in their own buffer: end_frame_async hands the finished buffer over with a frame boundary
// (a stream position plus the work that ends the frame's recording and opens the next one), and the producer goes
// straight on writing the next frame into the other buffer. At most one boundary is pending, so a frame can be at
// most one ahead, as the GameCube's GPU ran a frame behind its CPU. drain() still waits for everything, boundaries
// included, so the bridge's sync points (CP reads, PE interrupts) keep their guarantee that the renderer has read
// all guest memory behind the commands so far.
uint8_t* sPrevData = nullptr; // previous frame's commands (guarded by sBufferMutex)
uint32_t sPrevCapacity = 0;
uint64_t sPrevBase = 0;
uint32_t sPrevSize = 0;
struct Boundary {
  uint64_t pos;
  std::function<void()> work;
};
std::deque<Boundary> sBoundaries; // guarded by sBufferMutex
// RL-NX (Stage 7/124/125): Lock-free steady-state FIFO consumer using seqlock sBufferEpoch + Dekker sProcessingData.
// Stage125 adds atomic sNextBoundaryPos + sPrevData/Base/End so frame_overlap=1 stays 100% lock-free across both buffers.
std::atomic<const uint8_t*> sProcessingData{nullptr};
std::atomic<uint64_t> sBufferEpoch{0}; // even = stable, odd = producer mutating under sBufferMutex
std::atomic<uint8_t*> sCurData{nullptr};
std::atomic<uint64_t> sCurBase{0};
std::atomic<uint8_t*> sPrevDataAtomic{nullptr};
std::atomic<uint64_t> sPrevBaseAtomic{0};
std::atomic<uint64_t> sPrevEndAtomic{0};
std::atomic<uint64_t> sNextBoundaryPos{UINT64_MAX};
std::atomic<bool> sRetiredPending{false};
std::vector<uint8_t*> sRetiredList; // guarded by sBufferMutex
std::atomic<uint64_t> sBoundariesQueued{0};
std::atomic<uint64_t> sBoundariesDone{0};
// RL-NX (Stage121): Dedicated mutex/CV pairs avoid libstdc++'s small global __waitable_state mutex table.
std::mutex sWakeMutex;
std::condition_variable sWakeCv;
#ifdef __SWITCH__
UEvent sWakeUEvent{};
std::atomic<bool> sWakeUEventInit{false};
inline void ensure_wake_uevent() noexcept {
  if (!sWakeUEventInit.load(std::memory_order_acquire)) {
    static std::mutex sInitMx;
    std::lock_guard lk{sInitMx};
    if (!sWakeUEventInit.load(std::memory_order_relaxed)) {
      ueventCreate(&sWakeUEvent, true);
      sWakeUEventInit.store(true, std::memory_order_release);
    }
  }
}
#endif
std::mutex sDoneMutex;
std::condition_variable sDoneCv;
std::atomic<uint32_t> sBoundaryWaiters{0};

void dispatch_draw_done() noexcept {
  if (const auto callback = sDrawDoneCallback.load(std::memory_order_acquire); callback != nullptr) {
    callback();
  }
}

void wake_worker() noexcept {
  sWorkerWake.fetch_add(1, std::memory_order_seq_cst);
  if (sWorkerSleeping.load(std::memory_order_seq_cst)) { // RL-NX (Stage 7/121/131/134)
#ifdef __SWITCH__
    if (sWakeUEventInit.load(std::memory_order_acquire)) ueventSignal(&sWakeUEvent);
#else
    { std::lock_guard lk{sWakeMutex}; }
    sWakeCv.notify_one();
#endif
  }
}

// RL-NX (Stage 7/124): processes up to target, running any frame boundary the stream reaches on the way.
// Steady-state Thread + scheduled-native mode runs completely lock-free via sBufferEpoch + sProcessingData Dekker handshake.
void process_to(uint64_t target, std::memory_order order) noexcept {
  const bool threaded = sProcessingMode == ProcessingMode::Thread;
  const bool scheduled = rlnxGxScheduledActive();
  uint64_t processed = sProcessed.load(std::memory_order_relaxed);
  while (true) {
    // RL-NX (Stage124/125): Lock-free fast path works even during frame_overlap=1 (both prev & cur buffers)
    // whenever processed < sNextBoundaryPos and no retired buffer needs freeing.
    const uint64_t nextBnd = sNextBoundaryPos.load(std::memory_order_acquire);
    if (threaded && scheduled && processed < target && processed < nextBnd &&
        !sRetiredPending.load(std::memory_order_relaxed)) [[likely]] {
      const uint64_t e1 = sBufferEpoch.load(std::memory_order_acquire);
      if ((e1 & 1u) == 0u) [[likely]] {
        const uint64_t prevEnd = sPrevEndAtomic.load(std::memory_order_relaxed);
        const uint8_t* data = nullptr;
        uint64_t base = 0;
        uint64_t limit = std::min(target, nextBnd);
        if (processed < prevEnd) {
          data = sPrevDataAtomic.load(std::memory_order_relaxed);
          base = sPrevBaseAtomic.load(std::memory_order_relaxed);
          limit = std::min(limit, prevEnd);
        } else {
          data = sCurData.load(std::memory_order_relaxed);
          base = sCurBase.load(std::memory_order_relaxed);
        }
        sProcessingData.store(data, std::memory_order_seq_cst);
        const uint64_t e2 = sBufferEpoch.load(std::memory_order_seq_cst);
        if (e2 == e1 && data != nullptr && processed >= base && limit > processed) [[likely]] {
          const auto* cursor = data + static_cast<uint32_t>(processed - base);
          const auto* finish = cursor + static_cast<uint32_t>(limit - processed);
          uint64_t jobs = 0;
          while (cursor < finish) {
            AURORA_ASSERT(size_t(finish - cursor) >= sizeof(NativeJob), "short native job header");
            NativeJob job;
            memcpy(&job, cursor, sizeof(job));
            AURORA_ASSERT(job.run && job.bytes >= sizeof(job) && job.bytes % 8 == 0 && job.bytes <= size_t(finish - cursor) &&
                              uint64_t(sizeof(job)) + job.captureBytes + job.firstBytes + job.secondBytes <= job.bytes,
                          "invalid native job");
            const auto* capture = cursor + sizeof(job);
            const auto* payload = capture + job.captureBytes;
            job.run(capture, payload, payload + job.firstBytes);
            cursor += job.bytes;
            ++jobs;
          }
          sNativeExecuted.fetch_add(jobs, std::memory_order_relaxed);
          sProcessingData.store(nullptr, std::memory_order_seq_cst);
          if (sRetiredPending.load(std::memory_order_acquire)) [[unlikely]] {
            std::lock_guard lock{sBufferMutex};
            for (uint8_t* p : sRetiredList) free(p);
            sRetiredList.clear();
            sRetiredPending.store(false, std::memory_order_relaxed);
          }
          processed = limit;
          sProcessed.store(processed, order == std::memory_order_relaxed ? order : std::memory_order_seq_cst);
          if (sProcessedWaiters.load(std::memory_order_seq_cst) != 0) [[unlikely]] {
            { std::lock_guard lk{sDoneMutex}; }
            sDoneCv.notify_all();
          }
          if (processed >= target && processed < sNextBoundaryPos.load(std::memory_order_acquire)) {
            break;
          }
          continue;
        }
        sProcessingData.store(nullptr, std::memory_order_relaxed);
      }
    }
    ProcessResult result{};
    std::function<void()> boundary;
    uint64_t limit = target;
    bool batchDone = false;
    {
      std::unique_lock lock{sBufferMutex, std::defer_lock};
      if (threaded) {
        lock.lock();
      }
      if (!sBoundaries.empty() && sBoundaries.front().pos <= processed) {
        boundary = std::move(sBoundaries.front().work);
        sBoundaries.pop_front();
        sNextBoundaryPos.store(sBoundaries.empty() ? UINT64_MAX : sBoundaries.front().pos, std::memory_order_release);
      } else if (processed >= target) {
        break;
      } else {
        if (!sBoundaries.empty() && sBoundaries.front().pos < limit) {
          limit = sBoundaries.front().pos;
        }
        const uint8_t* data;
        uint64_t base;
        if (sPrevSize != 0 && processed < sPrevBase + sPrevSize) {
          data = sPrevData;
          base = sPrevBase;
          limit = std::min<uint64_t>(limit, sPrevBase + sPrevSize);
        } else {
          AURORA_ASSERT(processed >= sStreamBase && limit <= sStreamBase + detail::sBufferSize,
                        "FIFO processing range [{}, {}) is outside buffered range [{}, {})", processed, limit,
                        sStreamBase, sStreamBase + detail::sBufferSize);
          data = detail::sBufferData;
          base = sStreamBase;
        }
        if (threaded) {
          sProcessingData.store(data, std::memory_order_seq_cst);
          lock.unlock();
        }
        if(scheduled) { // RL-NX: Stage73 typed closures, legacy decoder remains forbidden.
          const auto* cursor=data+static_cast<uint32_t>(processed-base);
          const auto* finish=cursor+static_cast<uint32_t>(limit-processed);
          uint64_t jobs=0; // RL-NX: Stage73 one atomic update per consumed batch.
          while(cursor<finish){
            AURORA_ASSERT(size_t(finish-cursor)>=sizeof(NativeJob),"short native job header");
            NativeJob job;memcpy(&job,cursor,sizeof(job));
            AURORA_ASSERT(job.run&&job.bytes>=sizeof(job)&&job.bytes%8==0&&job.bytes<=size_t(finish-cursor)&&
              uint64_t(sizeof(job))+job.captureBytes+job.firstBytes+job.secondBytes<=job.bytes,"invalid native job");
            const auto* capture=cursor+sizeof(job);const auto* payload=capture+job.captureBytes;
            job.run(capture,payload,payload+job.firstBytes);cursor+=job.bytes;++jobs;
          }
          sNativeExecuted.fetch_add(jobs,std::memory_order_relaxed);
          result.bytesProcessed=static_cast<uint32_t>(limit-processed);
        } else result = process(data + static_cast<uint32_t>(processed - base), static_cast<uint32_t>(limit - processed));
        if (threaded) {
          lock.lock();
          sProcessingData.store(nullptr, std::memory_order_seq_cst);
          if (!sRetiredList.empty()) {
            for (uint8_t* p : sRetiredList) free(p);
            sRetiredList.clear();
            sRetiredPending.store(false, std::memory_order_relaxed);
          }
          // RL-NX (Stage122): Check completion under the same lock to skip an extra sBufferMutex acquire on exit.
          const uint64_t nextProcessed = processed + result.bytesProcessed;
          if (nextProcessed >= target && (sBoundaries.empty() || sBoundaries.front().pos > nextProcessed)) {
            batchDone = true;
          }
        }
      }
    }
    if (boundary) {
      boundary();
      sBoundariesDone.fetch_add(1, std::memory_order_seq_cst);
      if (threaded && sBoundaryWaiters.load(std::memory_order_seq_cst) != 0) { // RL-NX (Stage121)
        { std::lock_guard lk{sDoneMutex}; }
        sDoneCv.notify_all();
      }
      continue;
    }
    AURORA_ASSERT(result.bytesProcessed > 0 && result.bytesProcessed <= limit - processed,
                  "FIFO processor made invalid progress: processed {} of {} remaining bytes", result.bytesProcessed,
                  limit - processed);
    if (result.drawDone) {
      dispatch_draw_done();
    }
    processed += result.bytesProcessed;
    sProcessed.store(processed, order == std::memory_order_relaxed ? order : std::memory_order_seq_cst);
    if (threaded && sProcessedWaiters.load(std::memory_order_seq_cst) != 0) { // RL-NX (Stage 7/121)
      { std::lock_guard lk{sDoneMutex}; }
      sDoneCv.notify_all();
    }
    if (batchDone) {
      break;
    }
  }
}

// RL-NX (Stage 7): true while a frame boundary queued by end_frame_async has not run yet on the FIFO thread.
bool boundaries_pending() noexcept {
  return sBoundariesDone.load(std::memory_order_acquire) != sBoundariesQueued.load(std::memory_order_relaxed);
}

// RL-NX (Stage 7/121): waits until every queued frame boundary has run (the previous frame is recorded and submitted).
void wait_boundaries() noexcept {
  const uint64_t queued = sBoundariesQueued.load(std::memory_order_relaxed);
  if (sBoundariesDone.load(std::memory_order_acquire) == queued) return;
  sBoundaryWaiters.fetch_add(1, std::memory_order_seq_cst);
  std::unique_lock lk{sDoneMutex};
  sDoneCv.wait(lk, [queued] { return sBoundariesDone.load(std::memory_order_acquire) == queued; });
  lk.unlock();
  sBoundaryWaiters.fetch_sub(1, std::memory_order_relaxed);
}

void worker_main(std::stop_token token) noexcept {
  sNativeOwner=rlnxGxScheduledActive(); // RL-NX: Stage73 callback-safe consumer identity.
  std::stop_callback wakeOnStop{token, [] {
                                  sWorkerWake.fetch_add(1, std::memory_order_seq_cst);
#ifdef __SWITCH__
                                  if (sWakeUEventInit.load(std::memory_order_acquire)) ueventSignal(&sWakeUEvent);
#else
                                  { std::lock_guard lk{sWakeMutex}; }
                                  sWakeCv.notify_all();
#endif
                                }};
#ifdef __SWITCH__
  ensure_wake_uevent();
#endif
  while (true) {
    const uint32_t event = sWorkerWake.load(std::memory_order_acquire);
    const uint64_t processed = sProcessed.load(std::memory_order_relaxed);
    const uint64_t published = sPublished.load(std::memory_order_acquire);
    if (published != processed || boundaries_pending()) {
      process_to(published, std::memory_order_release);
      continue;
    }

    if (token.stop_requested()) {
      break;
    }
    // RL-NX (Stage131/133/134): Time-bounded spin (~80 us on 19.2 MHz Switch counter) before parking
    // on lock-free UEvent (zero sWakeMutex / svcArbitrateLock contention between R1 and R5).
    bool gotWork = false;
#ifdef __SWITCH__
    const uint64_t spinDeadline = armGetSystemTick() + 1536ull; // ~80 us at 19.2 MHz
    while (armGetSystemTick() < spinDeadline) {
#if defined(RL_NX_PCTEST) // RL-NX (Stage173)
      for (int i = 0; i < 32; ++i) __builtin_ia32_pause();
#else
      for (int i = 0; i < 32; ++i) asm volatile("yield" ::: "memory");
#endif
      if (sPublished.load(std::memory_order_acquire) != processed || boundaries_pending()) {
        gotWork = true;
        break;
      }
    }
#else
    for (int spin = 0; spin < 2048; ++spin) {
      if (sPublished.load(std::memory_order_acquire) != processed || boundaries_pending()) {
        gotWork = true;
        break;
      }
    }
#endif
    if (gotWork) {
      continue;
    }
    // RL-NX (Stage 7/121/134): announce the sleep, then check once more for work published meanwhile (sWorkerSleeping)
    sWorkerSleeping.store(true, std::memory_order_seq_cst);
    if (sPublished.load(std::memory_order_seq_cst) == sProcessed.load(std::memory_order_relaxed) &&
        !boundaries_pending() && !token.stop_requested()) {
#ifdef __SWITCH__
      waitSingle(waiterForUEvent(&sWakeUEvent), 20'000'000ull);
#else
      std::unique_lock lk{sWakeMutex};
      sWakeCv.wait(lk, [event, &token] {
        return sWorkerWake.load(std::memory_order_acquire) != event ||
               sPublished.load(std::memory_order_acquire) != sProcessed.load(std::memory_order_relaxed) ||
               boundaries_pending() || token.stop_requested();
      });
#endif
    }
    sWorkerSleeping.store(false, std::memory_order_relaxed);
  }
}

void start_worker() {
  if (sProcessingMode != ProcessingMode::Thread || sWorkerThread.joinable()) {
    return;
  }
  sWorkerThread = thread::Thread{{
                                     .name = rlnxGxScheduledActive()?"GX native preparation":"Aurora FIFO processor", // RL-NX: Stage73 role1 remains preparation, never byte decoding.
                                     .affinity = thread::Affinity::SharedCache,
                                 },
                                 worker_main};
}

void stop_worker() {
  if (!sWorkerThread.joinable()) {
    return;
  }
  sWorkerThread.request_stop();
  sWorkerThread.join();
}
} // namespace

// RL-NX: Stage 67 owner-only open BP run. It is never modified after publication.
using detail::sDecodedBpAt; using detail::sDecodedBpCount; // RL-NX: Stage 67 producer ownership.
bool decoded_on() noexcept { if(native::active())return false; return s_gxDecoded.load(std::memory_order_relaxed) && !detail::sInDisplayList; }
static void decoded_append(const void* data,uint32_t size) {
  if(size<=detail::sBufferCapacity-detail::sBufferSize) {
    std::memcpy(detail::sBufferData+detail::sBufferSize,data,size);detail::sBufferSize+=size;
  } else write_data_grow(data,size);
}
// RL-NX: Stage 67 value-level entry points are also used for bridge-generated BP commands.
bool write_decoded_bp(uint32_t v) {
  if(!decoded_on())return false;
  using namespace rlnx::gxdecode;
  if(sDecodedBpAt!=~0u && sDecodedBpCount!=0xffff) {
    decoded_append(&v,4);++sDecodedBpCount;
    std::memcpy(detail::sBufferData+sDecodedBpAt+2,&sDecodedBpCount,2);
  } else {
    close_decoded();sDecodedBpAt=detail::sBufferSize;sDecodedBpCount=1;
    Header h{};h.kind=Kind::Bp;h.count=1;
    decoded_append(&h,sizeof(h));decoded_append(&v,4);
  }
  if(v>>24==0x45)close_decoded(); // RL-NX: never merge beyond a draw-done notification.
  return true;
}
bool write_decoded_cp(uint8_t reg,uint32_t value) {
  if(!decoded_on())return false;
  close_decoded();rlnx::gxdecode::Header h{};h.kind=rlnx::gxdecode::Kind::Cp;h.count=reg;h.arg=value;
  decoded_append(&h,sizeof(h));return true;
}
bool write_decoded_xf(uint16_t addr,uint32_t count,const uint8_t* words) {
  if(!decoded_on() || count==0 || count>0xffff)return false;
  close_decoded();rlnx::gxdecode::Header h{};h.kind=rlnx::gxdecode::Kind::Xf;h.count=uint16_t(count);h.arg=addr;
  decoded_append(&h,sizeof(h));decoded_append(words,count*4);return true;
}
// RL-NX: Stage69 producer-owned plan versions. Records own all bytes, never live pointers.
bool write_prepared_draw(const uint8_t* p,uint32_t size,const rlnx::gxprep::InputPlan& plan) {
  if(!rlnxGxPreparedOn() || !decoded_on() || size<3 || p[0]<0x80 || p[0]>=0xc0)return false;
  const uint32_t vertices=read_bits<uint16_t>(p+1);
  if(plan.stride*vertices!=size-3)return false;
  using namespace rlnx::gxdecode;
  struct Sent {std::array<uint32_t,5> registers{};uint64_t base=~0ull;uint32_t version=0;};
  static Sent sent[8]{};static uint32_t serial=0;
  auto& cached=sent[p[0]&7];
  close_decoded();
  if(cached.base!=sPreparedEpoch || cached.version==0 || cached.registers!=plan.registers) {
    if(++serial==0)++serial;
    Header state{};state.kind=Kind::InputPlan;state.count=p[0]&7;state.arg=serial;
    decoded_append(&state,sizeof(state));decoded_append(&plan,sizeof(plan));
    cached={plan.registers,sPreparedEpoch,serial};
  }
  Header draw{};draw.kind=Kind::PreparedDraw;draw.count=vertices;draw.arg=p[0];
  decoded_append(&draw,sizeof(draw));decoded_append(&cached.version,4);
  if(size>3)decoded_append(p+3,size-3);
  return true;
}
bool write_decoded_gx(const uint8_t* p,uint32_t size) {
  if(!decoded_on() || !size)return false;
  if(p[0]==0x61 && size==5)return write_decoded_bp(read_bits<uint32_t>(p+1));
  if(p[0]==0x08 && size==6)return write_decoded_cp(p[1],read_bits<uint32_t>(p+2));
  if(p[0]==0x10 && size>=9) {
    const uint32_t xf=read_bits<uint32_t>(p+1),count=(xf>>16)+1;
    return size==5+count*4 && write_decoded_xf(uint16_t(xf),count,p+5);
  }
  if(p[0]<0x80 || p[0]>=0xc0 || size<3)return false;
  close_decoded();rlnx::gxdecode::Header h{};h.kind=rlnx::gxdecode::Kind::Draw;
  h.count=read_bits<uint16_t>(p+1);h.arg=p[0];
  decoded_append(&h,sizeof(h));if(size>3)decoded_append(p+3,size-3);return true;
}
bool write_decoded_array(uint32_t slot,const void* data,uint32_t size,bool le) {
  if(!decoded_on())return false;
  using namespace rlnx::gxdecode;
  close_decoded();Header h{};h.kind=Kind::Array;h.count=uint16_t(slot);h.arg=size;
  const uint64_t address=reinterpret_cast<uint64_t>(data);const uint8_t little=le;
  decoded_append(&h,sizeof(h));decoded_append(&address,8);decoded_append(&little,1);return true;
}
ProcessingMode processing_mode() noexcept { return sProcessingMode; }

void init(ProcessingMode mode) {
  if(native::active())mode=rlnxGxScheduledActive()?ProcessingMode::Thread:ProcessingMode::Inline; // RL-NX: Stage73 typed preparation owner.
  close_decoded(); // RL-NX: Stage 67 immutable published records.
  stop_worker();
  ++sPreparedEpoch; // RL-NX: Stage69 init cannot reuse a discarded plan publication.
  sProcessingMode = mode;
  sNativeQueueFast = rlnxGxScheduledActive() && (mode == ProcessingMode::Thread); // RL-NX (Stage99B).
  sNextPublishOffset = detail::kPublishChunk; // RL-NX (Stage99B/124).

  constexpr uint32_t initialCapacity = 256 * 1024; // RL-NX (Stage124): larger initial arena reduces early grows.
  free(detail::sBufferData);
  detail::sBufferData = static_cast<uint8_t*>(malloc(initialCapacity));
  AURORA_ASSERT(detail::sBufferData != nullptr, "fifo::init: failed to allocate {} bytes", initialCapacity);
  detail::sBufferSize = 0;
  detail::sBufferCapacity = initialCapacity;
  detail::sInDisplayList = false;
  detail::sDlBuffer = nullptr;
  detail::sDlSize = 0;
  detail::sDlWritePos = 0;

  sNativeQueued=0;sNativePublished.store(0);sNativeExecuted.store(0);sNativeBytes.store(0);sNativeBackpressure.store(0); // RL-NX: Stage73 new queue lifetime.
  sFrameActive = false;
  sPendingDraws = 0;
  sStreamBase = 0;
  sPublished.store(0, std::memory_order_relaxed);
  sProcessed.store(0, std::memory_order_relaxed);
  sWorkerWake.store(0, std::memory_order_relaxed);
  // RL-NX (Stage 7/124): the second buffer and the boundary queue
  free(sPrevData);
  sPrevData = nullptr;
  for (uint8_t* p : sRetiredList) free(p);
  sRetiredList.clear();
  sRetiredPending.store(false, std::memory_order_relaxed);
  sProcessingData.store(nullptr, std::memory_order_relaxed);
  sCurData.store(detail::sBufferData, std::memory_order_relaxed);
  sCurBase.store(0, std::memory_order_relaxed);
  sPrevDataAtomic.store(nullptr, std::memory_order_relaxed);
  sPrevBaseAtomic.store(0, std::memory_order_relaxed);
  sPrevEndAtomic.store(0, std::memory_order_relaxed);
  sNextBoundaryPos.store(UINT64_MAX, std::memory_order_relaxed);
  sBufferEpoch.store(0, std::memory_order_relaxed);
  sPrevCapacity = 0;
  sPrevBase = 0;
  sPrevSize = 0;
  sBoundaries.clear();
  sBoundariesQueued.store(0, std::memory_order_relaxed);
  sBoundariesDone.store(0, std::memory_order_relaxed);

  start_worker();
}

void shutdown() {if(rlnxGxScheduledActive())native::synchronize();stop_worker();} // RL-NX: Stage75 release all mesh leases, including unpublished preparation tails.

void begin_frame() noexcept { ++sPreparedEpoch;sFrameActive = true; } // RL-NX: Stage69 new frame plan lease.

void end_frame() noexcept {
  sFrameActive = false;
  clear_draw_cache(); // command_processor
}

// RL-NX (Stage 7): the producer's frame is over but its end runs later, on the FIFO thread (end_frame_async)
void set_frame_inactive() noexcept { sFrameActive = false; }

// RL-NX (Stage 7, from SFA-NX): hands the frame written so far to the FIFO thread together with `work`, which runs
// there once every command before it has been processed, and gives the producer the other buffer for the next frame.
void end_frame_async(std::function<void()> work) {
  if(rlnxGxScheduledActive()&&!sNativeOwner)native::flush_pending(); // RL-NX: Stage73 immutable BP prefix.
  close_decoded(); // RL-NX: Stage 67 immutable published records.
  // One frame in flight: the previous frame's boundary must have run, so its buffer is free again.
  wait_boundaries();
  const uint64_t target = sStreamBase + detail::sBufferSize;
  {
    std::lock_guard lock{sBufferMutex};
    sBufferEpoch.fetch_add(1, std::memory_order_seq_cst); // RL-NX (Stage124): odd = mutating
    sBoundaries.push_back({target, std::move(work)});
    sNextBoundaryPos.store(sBoundaries.front().pos, std::memory_order_release);
    uint8_t* spare = sPrevData;
    uint32_t spareCapacity = sPrevCapacity;
    if (spare == nullptr) {
      spareCapacity = detail::sBufferCapacity;
      spare = static_cast<uint8_t*>(malloc(spareCapacity));
      AURORA_ASSERT(spare != nullptr, "fifo::end_frame_async: failed to allocate {} bytes", spareCapacity);
    }
    sPrevData = detail::sBufferData;
    sPrevCapacity = detail::sBufferCapacity;
    sPrevBase = sStreamBase;
    sPrevSize = detail::sBufferSize;
    detail::sBufferData = spare;
    detail::sBufferCapacity = spareCapacity;
    detail::sBufferSize = 0;
    sNextPublishOffset = detail::kPublishChunk; // RL-NX (Stage99B/124).
    sStreamBase = target;
    sPrevDataAtomic.store(sPrevData, std::memory_order_relaxed);
    sPrevBaseAtomic.store(sPrevBase, std::memory_order_relaxed);
    sPrevEndAtomic.store(sPrevSize ? (sPrevBase + sPrevSize) : 0, std::memory_order_relaxed);
    sCurData.store(detail::sBufferData, std::memory_order_relaxed);
    sCurBase.store(sStreamBase, std::memory_order_relaxed);
    sBufferEpoch.fetch_add(1, std::memory_order_release); // RL-NX (Stage124): even = stable
  }
  sBoundariesQueued.fetch_add(1, std::memory_order_seq_cst);
  sPendingDraws = 0;
  if(rlnxGxScheduledActive()){sNativePublished.store(sNativeQueued,std::memory_order_relaxed);sNativeBytes.store(target,std::memory_order_relaxed);} // RL-NX: Stage73.
  sPublished.store(target, std::memory_order_seq_cst);
  wake_worker();
}

// RL-NX: Stage73 internal arena growth, shared allocation policy without permitting GX writers.
static void grow_arena(const void* data, uint32_t length) {
  const uint64_t needed64 = static_cast<uint64_t>(detail::sBufferSize) + length;
  AURORA_ASSERT(needed64 <= std::numeric_limits<uint32_t>::max(), "fifo::write_data: buffer size overflow");
  const auto needed = static_cast<uint32_t>(needed64);
  const auto doubledCapacity = static_cast<uint64_t>(detail::sBufferCapacity) * 2;
  const auto newCapacity = static_cast<uint32_t>(
      std::min<uint64_t>(std::max(doubledCapacity, needed64), std::numeric_limits<uint32_t>::max()));
  const auto grow = [newCapacity] {
    // RL-NX (Stage 7/124): the FIFO thread reads this buffer outside the lock: Dekker handshake via sBufferEpoch + sProcessingData.
    sBufferEpoch.fetch_add(1, std::memory_order_seq_cst);
    if (detail::sBufferData != nullptr && detail::sBufferData == sProcessingData.load(std::memory_order_seq_cst)) {
      auto* fresh = static_cast<uint8_t*>(malloc(newCapacity));
      AURORA_ASSERT(fresh != nullptr, "fifo::write_data: failed to allocate {} bytes", newCapacity);
      std::memcpy(fresh, detail::sBufferData, detail::sBufferSize);
      sRetiredList.push_back(detail::sBufferData);
      sRetiredPending.store(true, std::memory_order_release);
      detail::sBufferData = fresh;
    } else {
      auto* resized = static_cast<uint8_t*>(realloc(detail::sBufferData, newCapacity));
      AURORA_ASSERT(resized != nullptr, "fifo::write_data: failed to allocate {} bytes", newCapacity);
      detail::sBufferData = resized;
    }
    sCurData.store(detail::sBufferData, std::memory_order_relaxed);
    sBufferEpoch.fetch_add(1, std::memory_order_release);
  };
  if (sWorkerThread.joinable()) {
    std::lock_guard lock{sBufferMutex};
    grow();
  } else {
    grow();
  }
  if(data&&length)std::memcpy(detail::sBufferData + detail::sBufferSize, data, length); // RL-NX: reserve may request uninitialized tail.
  detail::sBufferSize = needed;
  detail::sBufferCapacity = newCapacity;
}

// RL-NX: Stage73 only typed producers can reserve the native preparation arena.
void write_data_grow(const void* data,uint32_t length){if(native::active())native::violation(false);grow_arena(data,length);}
// RL-NX (Stage106): Slow path for inline reserve_native() in native_jobs.hpp.
uint8_t* reserve_native_slow(uint32_t size){
  AURORA_ASSERT(native_queue_enabled()&&size<=8u*1024u*1024u,"invalid native reservation");
  // RL-NX: bounded backpressure, including partial frames, before consuming excessive memory.
  if(uint64_t(detail::sBufferSize)+size>8u*1024u*1024u)[[unlikely]]{sNativeBackpressure.fetch_add(1,std::memory_order_relaxed);drain();}
  const auto offset=detail::sBufferSize;
  if(size>detail::sBufferCapacity-offset)[[unlikely]]grow_arena(nullptr,size);else detail::sBufferSize+=size;
  return detail::sBufferData+offset;
}
void publish() noexcept {
  if(rlnxGxScheduledActive()&&!sNativeOwner)native::flush_pending(); // RL-NX: Stage73 immutable BP prefix.
  if(native::active()&&!rlnxGxScheduledActive()){AURORA_ASSERT(detail::sBufferSize==0,"native output FIFO must stay empty");return;} // RL-NX: Stage71 no publication layer.
  close_decoded(); // RL-NX: Stage 67 immutable published records.
  if (!sFrameActive || sProcessingMode == ProcessingMode::Drain || detail::sInDisplayList) {
    return;
  }

  const uint64_t target = sStreamBase + detail::sBufferSize;
  if (target > sPublished.load(std::memory_order_relaxed)) {
    sNextPublishOffset = detail::sBufferSize + detail::kPublishChunk; // RL-NX (Stage99B/124).
    sPendingDraws = 0;
    if(rlnxGxScheduledActive()){sNativePublished.store(sNativeQueued,std::memory_order_relaxed);sNativeBytes.store(target,std::memory_order_relaxed);} // RL-NX: Stage73.
    sPublished.store(target, std::memory_order_seq_cst); // RL-NX (Stage 7): seq_cst for the sleep handshake
    if (sProcessingMode == ProcessingMode::Thread) {
      wake_worker();
    } else {
      process_to(target, std::memory_order_relaxed);
    }
  }
}

void notify_draw_done() noexcept {dispatch_draw_done();} // RL-NX: Stage71 same callback, no encoded fence.
DrawDoneCallback set_draw_done_callback(DrawDoneCallback callback) noexcept {
  return sDrawDoneCallback.exchange(callback, std::memory_order_acq_rel);
}

void finish_draw() noexcept {
  if(native::active()&&!rlnxGxScheduledActive())return; // RL-NX: Stage73 scheduled draws publish in batches.
  if (!sFrameActive || sProcessingMode == ProcessingMode::Drain || detail::sInDisplayList) {
    return;
  }
  if (++sPendingDraws >= kDrawBatchSize) {
    publish();
  }
}

void patch_u32(uint32_t offset, uint32_t val) {
  AURORA_ASSERT(!detail::sInDisplayList && offset <= detail::sBufferSize &&
                    sizeof(uint32_t) <= detail::sBufferSize - offset,
                "fifo::patch_u32: invalid patch offset {} (buffer size {})", offset, detail::sBufferSize);
  AURORA_ASSERT(sStreamBase + offset >= sPublished.load(std::memory_order_relaxed),
                "fifo::patch_u32: offset {} is below the published watermark", offset);
  const auto out = bswap(val);
  std::memcpy(detail::sBufferData + offset, &out, sizeof(out));
}

void begin_display_list(uint8_t* buf, uint32_t size) {
  close_decoded(); // RL-NX: Stage 67 immutable published records.
  detail::sInDisplayList = true;
  detail::sDlBuffer = buf;
  detail::sDlSize = size;
  detail::sDlWritePos = 0;
}

uint32_t end_display_list() {
  detail::sInDisplayList = false;
  const uint32_t bytesWritten = detail::sDlWritePos;
  const uint32_t padded = (bytesWritten + 31) & ~31u;
  while (detail::sDlWritePos < padded && detail::sDlWritePos < detail::sDlSize) {
    detail::sDlBuffer[detail::sDlWritePos++] = 0;
  }
  detail::sDlBuffer = nullptr;
  detail::sDlSize = 0;
  detail::sDlWritePos = 0;
  return padded;
}

bool in_display_list() { return detail::sInDisplayList; }

void drain() {
  if(rlnxGxScheduledActive()&&!sNativeOwner)native::flush_pending(); // RL-NX: Stage73 immutable BP prefix.
  if(native::active()&&!rlnxGxScheduledActive()){native::synchronize();AURORA_ASSERT(detail::sBufferSize==0,"native output FIFO must stay empty");return;} // RL-NX: Stage73 scheduled drains fence typed preparation.
  if(sNativeOwner)return; // RL-NX: frame/readback callbacks already own the current prefix.
  close_decoded(); // RL-NX: Stage 67 immutable published records.
  if (detail::sBufferSize == 0) {
    // RL-NX (Stage 7): nothing new, but a frame handed over by end_frame_async may still be running
    if (sProcessingMode == ProcessingMode::Thread) {
      wait_boundaries();
    }
    return;
  }

  ZoneScoped;
  const uint64_t target = sStreamBase + detail::sBufferSize;

  switch (sProcessingMode) {
  case ProcessingMode::Drain:
  case ProcessingMode::Inline:
    sPublished.store(target, std::memory_order_relaxed);
    process_to(target, std::memory_order_relaxed);
    break;
  case ProcessingMode::Thread: {
    if(rlnxGxScheduledActive()){sNativePublished.store(sNativeQueued,std::memory_order_relaxed);sNativeBytes.store(target,std::memory_order_relaxed);} // RL-NX: Stage73.
    sPublished.store(target, std::memory_order_seq_cst);
    wake_worker();

    // RL-NX (Stage 7/121): registered as a waiter so the FIFO thread notifies via dedicated sDoneCv.
    if (sProcessed.load(std::memory_order_acquire) < target) {
      sProcessedWaiters.fetch_add(1, std::memory_order_seq_cst);
      std::unique_lock lk{sDoneMutex};
      sDoneCv.wait(lk, [target] { return sProcessed.load(std::memory_order_acquire) >= target; });
      lk.unlock();
      sProcessedWaiters.fetch_sub(1, std::memory_order_relaxed);
    }
    wait_boundaries();
    break;
  }
  }

  {
    std::lock_guard lock{sBufferMutex};
    sBufferEpoch.fetch_add(1, std::memory_order_seq_cst);
    sStreamBase = target;
    detail::sBufferSize = 0;
    sNextPublishOffset = detail::kPublishChunk; // RL-NX (Stage99B/124).
    sPrevSize = 0; // RL-NX (Stage 7): the previous frame's buffer is processed too
    sPrevEndAtomic.store(0, std::memory_order_relaxed);
    sCurData.store(detail::sBufferData, std::memory_order_relaxed);
    sCurBase.store(sStreamBase, std::memory_order_relaxed);
    sBufferEpoch.fetch_add(1, std::memory_order_release);
  }
  sPendingDraws = 0;
}

const uint8_t* get_buffer_data() { return detail::sBufferData; }
uint32_t get_buffer_size() { return detail::sBufferSize; }

void clear_buffer() {
  ++sPreparedEpoch; // RL-NX: Stage69 dropped bytes include any unpublished plans.
  close_decoded(); // RL-NX: Stage 67 immutable published records.
  const uint64_t processed = sProcessed.load(std::memory_order_acquire);
  AURORA_ASSERT(sPublished.load(std::memory_order_acquire) == processed,
                "fifo::clear_buffer: published commands are still pending");
  if (sProcessingMode == ProcessingMode::Thread) {
    wait_boundaries(); // RL-NX (Stage 7)
  }
  std::lock_guard lock{sBufferMutex};
  sBufferEpoch.fetch_add(1, std::memory_order_seq_cst);
  sStreamBase = processed;
  detail::sBufferSize = 0;
  sNextPublishOffset = detail::kPublishChunk; // RL-NX (Stage99B/124).
  sPrevSize = 0; // RL-NX (Stage 7)
  sPrevEndAtomic.store(0, std::memory_order_relaxed);
  sCurData.store(detail::sBufferData, std::memory_order_relaxed);
  sCurBase.store(sStreamBase, std::memory_order_relaxed);
  sBufferEpoch.fetch_add(1, std::memory_order_release);
  sPendingDraws = 0;
}

// RL-NX: Stage73 cumulative snapshots, no queue locks or per-job telemetry atomics.
extern "C" void rlnxGxScheduleTotals(uint64_t* out){
 out[0]=sNativePublished.load(std::memory_order_relaxed);out[1]=sNativeExecuted.load(std::memory_order_relaxed);
 out[2]=sNativeBytes.load(std::memory_order_relaxed);out[3]=sBoundariesQueued.load(std::memory_order_relaxed);
 out[4]=sBoundariesDone.load(std::memory_order_relaxed);out[5]=sNativeBackpressure.load(std::memory_order_relaxed);
}
} // namespace aurora::gx::fifo
