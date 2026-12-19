// RL-NX (Stage80): Coarse immutable native tasks; no guest/FIFO replay on either helper.
#pragma once
#include "native_resource_budget.hpp"
#include <condition_variable>
#include <deque>
#include <mutex>
#include <optional>
#include <thread>

namespace aurora::gx::scene {
enum class TaskOutcome { Ready, Failed, Cancelled };
enum class SubmitStatus { Accepted, Pressure, Closed, Invalid };
enum class PrepareRole { Coordinator, RenderHelper };
struct SceneTicket { uint64_t sequence=0,epoch=0; };
struct SubmitResult { SubmitStatus status;SceneTicket ticket{}; };
// RL-NX: Derived tasks own frozen inputs and reserved disjoint outputs. prepare() is pure CPU:
// no Ctx/guest/VM pointers, GPU/cache/allocator APIs, global GX state, waits or visible side effects.
// Units/grain describe independent instance/tile ranges, never one task per original GX command.
class SceneTask {
public:
  virtual ~SceneTask()=default;
  virtual uint32_t units()const noexcept=0;
  virtual uint32_t grain()const noexcept=0;
  virtual uint64_t retained_bytes()const noexcept=0;
  virtual bool prepare(uint32_t begin,uint32_t end,const std::atomic<bool>& cancelled)noexcept=0;
  // RL-NX: Only the coordinator invokes this, once, after all ranges stop. Failed/cancelled work
  // cannot replay guest effects. Control/barrier tasks have zero units and commit in this same order.
  virtual void commit(TaskOutcome outcome)noexcept=0;
};
struct SchedulerStats {
  uint64_t submitted=0,committed=0,cancelled=0,failed=0,pressure=0;
  uint64_t coordinatorRanges=0,helperRanges=0,coordinatorNs=0,helperNs=0;
  uint64_t liveJobs=0,chargedBytes=0,lastCommitted=0,lastSubmitted=0;
};
class NativeScheduler {
  struct Slot {
    std::unique_ptr<SceneTask> task;
    std::shared_ptr<const void> charge;
    SceneTicket ticket;
    uint64_t dependency=0;
    uint32_t next=0,total=0,grain=0,active=0;
    bool failed=false;
    std::atomic<bool> cancelled{false};
  };
  const std::thread::id m_owner=std::this_thread::get_id();
  const size_t m_capacity;
  ResourceBudget m_budget;
  mutable std::mutex m_mutex;
  std::condition_variable m_progress;
  std::deque<std::unique_ptr<Slot>> m_slots;
  SchedulerStats m_stats;
  uint64_t m_epoch=0,m_closedEpoch=0;
  bool m_accepting=true,m_committing=false,m_attached=false,m_shutdown=false;
  void require_owner()const noexcept;
  friend bool help_native_scene_once();
public:
  // RL-NX: Construct on the actual core0 coordinator; bounds come from the scene-mode budget.
  NativeScheduler(size_t capacity,uint64_t byteBudget):m_capacity(capacity),m_budget(byteBudget){}
  ~NativeScheduler();
  NativeScheduler(const NativeScheduler&)=delete;
  NativeScheduler&operator=(const NativeScheduler&)=delete;
  SubmitResult try_submit(std::unique_ptr<SceneTask>& task,uint64_t epoch,uint64_t dependency=0);
  // RL-NX: Epoch closure is a sequence watermark, not a global wait for all later frames.
  std::optional<SceneTicket> close_epoch(uint64_t epoch);
  bool help_one(PrepareRole role,uint64_t through=UINT64_MAX);
  size_t commit_ready(uint64_t through=UINT64_MAX);
  bool drain_through(SceneTicket ticket);
  void cancel_through(SceneTicket ticket);
  bool attach_render_helper();
  void shutdown();
  SchedulerStats stats()const;
};
// RL-NX: The render worker calls only between its normal queue items. Detach waits for the
// current bounded helper range before destroying a scheduler; no helper can retain its pointer.
bool has_render_helper();
bool help_native_scene_once();
} // namespace aurora::gx::scene
