// RL-NX (Stage80): CPU-only native range scheduling; guest execution and GPU/cache owners are separate.
#include "native_scheduler.hpp"
#include <algorithm>
#include <chrono>
#include <cstdlib>
#include <limits>

namespace aurora::gx::scene {
namespace {
std::mutex s_helperMutex;
NativeScheduler* s_helper=nullptr;
std::atomic<bool> s_hasHelper{false};
using Clock=std::chrono::steady_clock;
}
void NativeScheduler::require_owner()const noexcept {if(std::this_thread::get_id()!=m_owner)std::abort();}
NativeScheduler::~NativeScheduler(){shutdown();}
SubmitResult NativeScheduler::try_submit(std::unique_ptr<SceneTask>& task,uint64_t epoch,uint64_t dependency) {
  if(!task||!epoch||!task->grain())return {SubmitStatus::Invalid};
  std::lock_guard lock(m_mutex);
  if(!m_accepting)return {SubmitStatus::Closed};
  if(epoch<=m_closedEpoch||epoch<m_epoch||dependency>m_stats.lastSubmitted||m_stats.lastSubmitted==std::numeric_limits<uint64_t>::max())return {SubmitStatus::Invalid};
  if(m_stats.liveJobs>=m_capacity){++m_stats.pressure;return {SubmitStatus::Pressure};}
  const auto bytes=task->retained_bytes();
  if(bytes>std::numeric_limits<uint64_t>::max()-sizeof(Slot))return {SubmitStatus::Invalid};
  auto charge=m_budget.acquire(bytes+sizeof(Slot));if(!charge){++m_stats.pressure;return {SubmitStatus::Pressure};}
  auto slot=std::make_unique<Slot>();slot->total=task->units();slot->grain=task->grain();
  slot->charge=std::move(charge);slot->task=std::move(task);slot->dependency=dependency;
  slot->ticket={++m_stats.lastSubmitted,epoch};m_epoch=epoch;
  const auto ticket=slot->ticket;m_slots.push_back(std::move(slot));++m_stats.liveJobs;++m_stats.submitted;
  m_progress.notify_all();return {SubmitStatus::Accepted,ticket};
}
std::optional<SceneTicket> NativeScheduler::close_epoch(uint64_t epoch) {
  std::lock_guard lock(m_mutex);
  if(!m_accepting||!epoch||epoch<=m_closedEpoch||epoch<m_epoch)return {};
  m_epoch=epoch;m_closedEpoch=epoch;return SceneTicket{m_stats.lastSubmitted,epoch};
}
bool NativeScheduler::help_one(PrepareRole role,uint64_t through) {
  if(role==PrepareRole::Coordinator)require_owner();
  Slot* slot=nullptr;uint32_t begin=0,end=0;
  {
    std::lock_guard lock(m_mutex);
    for(const auto& candidate:m_slots) {
      if(candidate->ticket.sequence>through)break; // RL-NX: Do not spend a fence wait on a later epoch.
      if(candidate->dependency>m_stats.lastCommitted||candidate->cancelled.load(std::memory_order_acquire)||candidate->next==candidate->total)continue;
      slot=candidate.get();begin=slot->next;end=begin+std::min(slot->grain,slot->total-begin);
      slot->next=end;++slot->active;break;
    }
  }
  if(!slot)return false;
  const auto start=Clock::now();
  const bool ready=slot->task->prepare(begin,end,slot->cancelled);
  const auto elapsed=uint64_t(std::chrono::duration_cast<std::chrono::nanoseconds>(Clock::now()-start).count());
  {
    std::lock_guard lock(m_mutex);
    slot->failed|=!ready;
    // RL-NX: No helper owns the task/slot. After active reaches zero the pointer is never read
    // again, so all task/resource destruction remains on the coordinator, even under cancellation.
    --slot->active;
    if(role==PrepareRole::Coordinator){++m_stats.coordinatorRanges;m_stats.coordinatorNs+=elapsed;}
    else{++m_stats.helperRanges;m_stats.helperNs+=elapsed;}
  }
  m_progress.notify_all();return true;
}
size_t NativeScheduler::commit_ready(uint64_t through) {
  require_owner();size_t count=0;
  while(true) {
    std::unique_ptr<Slot> slot;
    TaskOutcome outcome;
    {
      std::lock_guard lock(m_mutex);
      if(m_committing||m_slots.empty()||m_slots.front()->ticket.sequence>through||m_slots.front()->active||m_slots.front()->next!=m_slots.front()->total||m_slots.front()->dependency>m_stats.lastCommitted)break;
      slot=std::move(m_slots.front());m_slots.pop_front();m_committing=true;
      outcome=slot->cancelled.load(std::memory_order_acquire)?TaskOutcome::Cancelled:slot->failed?TaskOutcome::Failed:TaskOutcome::Ready;
    }
    // RL-NX: Callbacks may use owner-only renderer services, without any scheduler/helper lock.
    slot->task->commit(outcome);slot->task.reset();slot->charge.reset();
    {
      std::lock_guard lock(m_mutex);
      m_stats.lastCommitted=slot->ticket.sequence;--m_stats.liveJobs;++m_stats.committed;
      m_stats.cancelled+=outcome==TaskOutcome::Cancelled;m_stats.failed+=outcome==TaskOutcome::Failed;m_committing=false;
    }
    ++count;m_progress.notify_all();
  }
  return count;
}
bool NativeScheduler::drain_through(SceneTicket ticket) {
  require_owner();
  {
    std::lock_guard lock(m_mutex);
    if(m_committing||ticket.sequence>m_stats.lastSubmitted)return false;
  }
  while(true) {
    commit_ready(ticket.sequence);
    {std::lock_guard lock(m_mutex);if(m_stats.lastCommitted>=ticket.sequence)return true;}
    // RL-NX: The coordinator works while waiting, never holding cache/GPU locks here.
    if(help_one(PrepareRole::Coordinator,ticket.sequence))continue;
    std::unique_lock lock(m_mutex);m_progress.wait_for(lock,std::chrono::milliseconds(1));
  }
}
void NativeScheduler::cancel_through(SceneTicket ticket) {
  std::lock_guard lock(m_mutex);
  for(auto& slot:m_slots)if(slot->ticket.sequence<=ticket.sequence){slot->cancelled.store(true,std::memory_order_release);slot->next=slot->total;}
  m_progress.notify_all();
}
bool NativeScheduler::attach_render_helper() {
  require_owner();std::lock_guard lock(s_helperMutex);
  if(s_helper&&s_helper!=this)return false;
  {std::lock_guard stateLock(m_mutex);if(m_shutdown||!m_accepting)return false;}
  s_helper=this;m_attached=true;s_hasHelper.store(true,std::memory_order_release);return true;
}
void NativeScheduler::shutdown() {
  require_owner();
  // RL-NX: Detach without the queue lock: the render helper takes registry then queue lock.
  {
    std::lock_guard lock(s_helperMutex);
    if(m_attached&&s_helper==this){s_hasHelper.store(false,std::memory_order_release);s_helper=nullptr;m_attached=false;}
  }
  SceneTicket ticket;
  {
    std::lock_guard lock(m_mutex);
    if(m_shutdown)return;
    if(m_committing)std::abort();
    m_accepting=false;ticket={m_stats.lastSubmitted,m_epoch};
    for(auto& slot:m_slots){slot->cancelled.store(true,std::memory_order_release);slot->next=slot->total;}
  }
  drain_through(ticket);
  {std::lock_guard lock(m_mutex);m_shutdown=true;}
}
SchedulerStats NativeScheduler::stats()const {
  std::lock_guard lock(m_mutex);auto result=m_stats;result.chargedBytes=m_budget.used();return result;
}
bool has_render_helper() { return s_hasHelper.load(std::memory_order_acquire); }
bool help_native_scene_once() {
  if(!s_hasHelper.load(std::memory_order_acquire))return false;
  std::lock_guard lock(s_helperMutex);
  return s_helper&&s_helper->help_one(PrepareRole::RenderHelper);
}
} // namespace aurora::gx::scene
