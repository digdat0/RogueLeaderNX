// RL-NX (Stage136): optional hardware experiments.
#ifdef __SWITCH__
#include "stage136.h"
#endif
#include "render_worker.hpp"

#include "../thread.hpp"
#include "../gx/native_scheduler.hpp" // RL-NX (Stage80): Render has priority over pure scene preparation.

#include <algorithm>
#include <atomic>
#include <chrono>

#include <tracy/Tracy.hpp>

namespace aurora::gfx::render_worker {
namespace {
constexpr size_t QueueCapacity = 256;
constexpr auto IdlePumpInterval = std::chrono::milliseconds{1};

BoundedQueue g_queue{QueueCapacity};
thread::Thread g_thread;
std::atomic_bool g_running = false;
std::atomic_size_t g_pendingItems = 0;
std::thread::id g_workerThreadId;

void complete_sync(const std::shared_ptr<SyncState>& sync) {
  if (!sync) {
    return;
  }
  ZoneScoped;
  {
    std::lock_guard lock{sync->mutex};
    sync->complete = true;
  }
  sync->cv.notify_all();
}

void worker_main(std::stop_token token) {
  g_workerThreadId = std::this_thread::get_id();

  while (true) {
    bool closed = false;
    // RL-NX: Check rendering first before every bounded helper range, with no extra core2 thread.
    auto item = g_queue.pop_for(std::chrono::milliseconds(0), closed);
    if (!item && !closed && !token.stop_requested() && gx::scene::help_native_scene_once()) continue;
#ifdef __SWITCH__
    if (!item && !closed && !token.stop_requested() &&
        (s136::on(s136::EventWake) || s136::on(s136::FastQueue))) {
      // Signal-before-wait is safe: announce, then recheck the same seq_cst
      // occupancy published before notifyWorker(). Never park with a mutex.
      s136::armWorker();
      if (g_queue.size() == 0 && !token.stop_requested()) {
        const bool wake = s136::on(s136::EventWake) && !gx::scene::has_render_helper();
        s136::waitWorker(wake ? 50'000'000ull : 1'000'000ull);
      } else {
        s136::cancelArm();
      }
      continue;
    }
#endif
    if (!item && !closed) item = g_queue.pop_for(IdlePumpInterval, closed);
    if (!item) {
      if (closed || token.stop_requested()) {
        break;
      }
      continue;
    }

#ifdef __SWITCH__
    if (s136::on(s136::Queue)) {
      const unsigned core=s136::currentCore();
      if (core<3) s136::queueAdd(static_cast<s136::QueueMetric>(s136::Render0+core));
    }
#endif
    if (item->work) {
      ZoneScopedN("QueueItem work");
#ifdef __SWITCH__
      const auto start136 = s136::on(s136::Detail) ? s136::tick() : 0;
#endif
      item->work();
#ifdef __SWITCH__
      if (start136) s136::add(s136::RenderBusy,s136::tick()-start136);
#endif
    }
    complete_sync(item->sync);
    g_pendingItems.fetch_sub(1, std::memory_order_acq_rel);
    if (item->type == ItemType::Shutdown) {
      break;
    }
  }

  g_workerThreadId = {};
}

void enqueue(QueueItem item) {
  ZoneScoped;
  if (is_worker_thread()) {
    if (item.work) {
      item.work();
    }
    complete_sync(item.sync);
    return;
  }

  if (!g_running.load(std::memory_order_acquire)) {
    if (item.work) {
      item.work();
    }
    complete_sync(item.sync);
    return;
  }

  g_pendingItems.fetch_add(1, std::memory_order_acq_rel);
  if (!g_queue.push(std::move(item))) {
    g_pendingItems.fetch_sub(1, std::memory_order_acq_rel);
  }
}
} // namespace

BoundedQueue::BoundedQueue(size_t capacity) : m_capacity(capacity), m_ring(capacity) {}

#ifdef __SWITCH__
void BoundedQueue::enter_publisher() {
  // Slow producers hold m_mutex. Only a short, nonblocking FIFO publication
  // can be in progress here. Yield to it without pinning a higher priority CPU.
  while (m_publishing.test_and_set(std::memory_order_acquire))
    std::this_thread::sleep_for(std::chrono::microseconds(1));
}
#endif

bool BoundedQueue::push(QueueItem item) {
  ZoneScoped;
  std::unique_lock lock{m_mutex,std::defer_lock};
#ifdef __SWITCH__
  using namespace s136;
  const auto kind = item.type;
  const bool timed = on(Queue);
  const bool eligible = on(FastQueue) &&
      (kind==ItemType::BeginFrame || kind==ItemType::EncodePass || kind==ItemType::EndFrame) &&
      fifoProducer();
  // Single-producer publication bypasses the consumer mutex. Keep sync,
  // shutdown, alternate producers and capacity waits on the locked path.
  bool fast = eligible && !m_publishing.test_and_set(std::memory_order_acquire);
  if (fast && (m_closed || m_sizeAtomic.load(std::memory_order_acquire)>=m_capacity ||
               m_consumerWaiting.load(std::memory_order_seq_cst))) {
    m_publishing.clear(std::memory_order_release);
    fast = false;
  }
  uint64_t blocked=0, ticks=0, held=0, start=0, cpuStart=0, cpuEnd=0;
  bool contended=false;
  if (!fast) {
    if (timed) {
      cpuStart=cpuTicks();
      start=tick();
      contended=!lock.try_lock();
      if (contended) lock.lock();
      held=tick();
      ticks=held-start;
      cpuEnd=cpuTicks();
    } else lock.lock();
#else
  {
    lock.lock();
#endif
    for (;;) {
      if (m_closed) return false;
#ifdef __SWITCH__
      enter_publisher();
#endif
      if (m_sizeAtomic.load(std::memory_order_acquire)<m_capacity) break;
#ifdef __SWITCH__
      m_publishing.clear(std::memory_order_release);
      const auto fullStart=(timed || on(Detail)) ? tick() : 0;
#endif
      m_producerWaiters.fetch_add(1,std::memory_order_relaxed);
      m_notFull.wait(lock,[&]{return m_closed || m_sizeAtomic.load(std::memory_order_acquire)<m_capacity;});
      m_producerWaiters.fetch_sub(1,std::memory_order_relaxed);
#ifdef __SWITCH__
      if (fullStart) blocked+=tick()-fullStart;
#endif
    }
  }
  m_ring[m_tail]=std::move(item);
  if (++m_tail==m_capacity) m_tail=0;
  // Count publishes the slot and synchronizes with pop's release of its slot.
  [[maybe_unused]] const size_t depth=m_sizeAtomic.fetch_add(1,std::memory_order_seq_cst)+1;
#ifdef __SWITCH__
  m_publishing.clear(std::memory_order_release);
  const auto hold=held ? tick()-held : 0;
#endif
  const bool wakeConsumer=m_consumerWaiting.load(std::memory_order_seq_cst);
  if (lock.owns_lock()) lock.unlock();
  if (wakeConsumer) m_notEmpty.notify_one();
#ifdef __SWITCH__
  notifyWorker();
  if (blocked) add(RenderWait,blocked);
  if (timed) {
    queueAdd(Pushes);
    if (fast) queueAdd(FastPush);
    else {
      if (eligible) queueAdd(Fallback);
      queueAdd(contended ? Contended : Immediate);
      if (contended) queueAdd(ContendedTicks,ticks);
      queueAdd(PushHold,hold>blocked ? hold-blocked : 0);
      if (cpuStart && cpuEnd>=cpuStart) {
        auto cpu=std::min<uint64_t>(cpuEnd-cpuStart,ticks);
        queueAdd(CpuSamples);
        queueAdd(PushCpu,cpu);
        queueAdd(PushOffCpu,ticks-cpu);
      }
    }
    queueAdd(PushTicks,ticks);
    queueMax(PeakPush,ticks);
    if (ticks>=192) queueAdd(SlowPush);
    if (kind==ItemType::BeginFrame) queueAdd(BeginTicks,ticks);
    if (kind==ItemType::EncodePass) queueAdd(EncodeTicks,ticks);
    if (kind==ItemType::EndFrame) queueAdd(EndTicks,ticks);
    if (blocked) { queueAdd(Full); queueAdd(FullTicks,blocked); }
    queueAdd(Depth,depth);
    queueMax(MaxDepth,depth);
  }
#endif
  return true;
}

std::optional<QueueItem> BoundedQueue::pop_for(std::chrono::milliseconds timeout, bool& closed) {
  // RL-NX (Stage121): Lock-free fast-exit for zero-timeout polls (worker_main helper check).
  if (timeout.count() == 0 && m_sizeAtomic.load(std::memory_order_acquire) == 0 &&
      !m_closedAtomic.load(std::memory_order_acquire)) {
    closed = false;
    return std::nullopt;
  }
#ifdef __SWITCH__
  const auto start = s136::on(s136::Queue) ? s136::tick() : 0;
  uint64_t emptyTicks = 0;
#endif
  std::unique_lock lock{m_mutex,std::defer_lock};
#ifdef __SWITCH__
  const bool contended=start && !lock.try_lock();
  if (!start || contended) lock.lock();
  const auto acquired = start ? s136::tick() : 0;
  uint64_t released=0;
#else
  lock.lock();
#endif
  if (m_sizeAtomic.load()==0 && !m_closed && timeout.count() > 0) {
    m_consumerWaiting.store(true, std::memory_order_seq_cst);
#ifdef __SWITCH__
    // A live mode change may race a fast submission. Finish any admitted
    // publisher before checking the CV predicate. New ones see the waiter.
    enter_publisher();
    m_publishing.clear(std::memory_order_release);
    const auto emptyStart = start ? s136::tick() : 0;
#endif
    m_notEmpty.wait_for(lock, timeout, [&] { return m_closed || m_sizeAtomic.load()>0; });
#ifdef __SWITCH__
    if (start) emptyTicks = s136::tick()-emptyStart;
#endif
    m_consumerWaiting.store(false, std::memory_order_relaxed);
  }
#ifdef __SWITCH__
  auto reportPop = [&] {
    if (!start) return;
    using namespace s136;
    queueAdd(Pops);
    queueAdd(contended ? PopContended : PopImmediate);
    if (contended) queueAdd(PopContendedTicks,acquired-start);
    const auto hold=released-acquired;
    queueAdd(PopHold,hold>emptyTicks ? hold-emptyTicks : 0);
    queueAdd(PopTicks,acquired-start);
    queueMax(PeakPop,acquired-start);
    if (emptyTicks) { queueAdd(Empty); queueAdd(EmptyTicks,emptyTicks); }
  };
#endif
  const bool empty=m_sizeAtomic.load(std::memory_order_acquire)==0;
  closed = m_closed && empty;
  if (empty) {
#ifdef __SWITCH__
    if (start) released=s136::tick();
    lock.unlock();
    reportPop();
#endif
    return std::nullopt;
  }
  auto item = std::move(m_ring[m_head]);
  m_ring[m_head] = {};
  if (++m_head == m_capacity) m_head = 0;
  m_sizeAtomic.fetch_sub(1,std::memory_order_release);
#ifdef __SWITCH__
  if (start) released=s136::tick();
#endif
  const bool wakeProducer = m_producerWaiters.load(std::memory_order_relaxed) != 0;
  lock.unlock();
  if (wakeProducer) {
    m_notFull.notify_one();
  }
#ifdef __SWITCH__
  reportPop();
#endif
  return item;
}

void BoundedQueue::close() {
  {
    std::lock_guard lock{m_mutex};
#ifdef __SWITCH__
    enter_publisher();
#endif
    m_closed = true;
    m_closedAtomic.store(true, std::memory_order_release);
#ifdef __SWITCH__
    m_publishing.clear(std::memory_order_release);
#endif
  }
#ifdef __SWITCH__
  s136::notifyWorker();
#endif
  m_notEmpty.notify_all();
  m_notFull.notify_all();
}

void BoundedQueue::reset() {
  {
    std::lock_guard lock{m_mutex};
#ifdef __SWITCH__
    enter_publisher();
#endif
    for (auto& slot : m_ring) slot = {};
    m_head = 0;
    m_tail = 0;
    m_sizeAtomic.store(0, std::memory_order_release);
    m_closed = false;
    m_closedAtomic.store(false, std::memory_order_release);
#ifdef __SWITCH__
    m_publishing.clear(std::memory_order_release);
#endif
  }
  m_notFull.notify_all();
}

size_t BoundedQueue::size() const {
  return m_sizeAtomic.load(std::memory_order_seq_cst);
}

FrameSlotPool::FrameSlotPool(size_t slotCount, bool takeTurns) : m_freeSlots(slotCount, true), m_takeTurns(takeTurns) {}

size_t FrameSlotPool::acquire() {
  std::unique_lock lock{m_mutex};
  m_cv.wait(lock, [&] {
    for (const bool free : m_freeSlots) {
      if (free) {
        return true;
      }
    }
    return false;
  });
  for (size_t i = 0; i < m_freeSlots.size(); ++i) {
    if (m_freeSlots[i]) {
      m_freeSlots[i] = false;
      return i;
    }
  }
  return 0;
}

std::optional<size_t> FrameSlotPool::try_acquire() {
  std::lock_guard lock{m_mutex};
  const size_t n = m_freeSlots.size(), first = m_takeTurns ? m_next : 0; // RL-NX (Stage172)
  for (size_t k = 0; k < n; ++k) {
    const size_t i = (first + k) % n;
    if (m_freeSlots[i]) {
      m_freeSlots[i] = false;
      m_next = (i + 1) % n;
      return i;
    }
  }
  return std::nullopt;
}

void FrameSlotPool::release(size_t slot) {
  {
    std::lock_guard lock{m_mutex};
    if (slot < m_freeSlots.size()) {
      m_freeSlots[slot] = true;
    }
  }
  m_cv.notify_one();
}

void FrameSlotPool::reset() {
  {
    std::lock_guard lock{m_mutex};
    std::fill(m_freeSlots.begin(), m_freeSlots.end(), true);
  }
  m_cv.notify_all();
}

size_t FrameSlotPool::free_count() const {
  std::lock_guard lock{m_mutex};
  return static_cast<size_t>(std::ranges::count(m_freeSlots, true));
}

void initialize() {
  if (g_running.exchange(true, std::memory_order_acq_rel)) {
    return;
  }
  g_queue.reset();
#ifdef __SWITCH__
  s136::initWake();
#endif
  g_pendingItems.store(0, std::memory_order_release);
  g_thread = thread::Thread{{
                                .name = "Aurora render worker",
                                .affinity = thread::Affinity::SharedCache,
                            },
                            worker_main};
}

void shutdown() {
  if (!g_running.load(std::memory_order_acquire)) {
    return;
  }
  enqueue({
      .type = ItemType::Shutdown,
  });
  if (g_thread.joinable()) {
    g_thread.join();
  }
  g_running.store(false, std::memory_order_release);
  g_queue.close();
  g_queue.reset();
  g_pendingItems.store(0, std::memory_order_release);
}

void enqueue_begin_frame(uint64_t frameId, WorkCallback work) {
  enqueue({
      .type = ItemType::BeginFrame,
      .frameId = frameId,
      .work = std::move(work),
  });
}

void enqueue_encode_pass(uint64_t frameId, uint32_t passIndex, WorkCallback work) {
  enqueue({
      .type = ItemType::EncodePass,
      .frameId = frameId,
      .passIndex = passIndex,
      .work = std::move(work),
  });
}

void enqueue_end_frame(uint64_t frameId, WorkCallback work) {
  enqueue({
      .type = ItemType::EndFrame,
      .frameId = frameId,
      .work = std::move(work),
  });
}

void enqueue_work(WorkCallback work) {
  enqueue({
      .type = ItemType::Sync,
      .work = std::move(work),
  });
}

void run(WorkCallback work) {
  if (is_worker_thread()) {
    work();
    return;
  }

  ZoneScoped;
  auto sync = std::make_shared<SyncState>();
  enqueue({
      .type = ItemType::Sync,
      .work = std::move(work),
      .sync = sync,
  });
  std::unique_lock lock{sync->mutex};
  sync->cv.wait(lock, [&] { return sync->complete; });
}

void synchronize() {
  if (is_worker_thread()) {
    return;
  }

  ZoneScoped;
  auto sync = std::make_shared<SyncState>();
  enqueue({
      .type = ItemType::Sync,
      .sync = sync,
  });
  std::unique_lock lock{sync->mutex};
  sync->cv.wait(lock, [&] { return sync->complete; });
}

bool is_worker_thread() noexcept { return g_workerThreadId == std::this_thread::get_id(); }

bool is_idle() noexcept { return g_pendingItems.load(std::memory_order_acquire) == 0; }

} // namespace aurora::gfx::render_worker
