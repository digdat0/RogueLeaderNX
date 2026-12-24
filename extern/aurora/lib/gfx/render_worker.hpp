#pragma once

#include <atomic>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <chrono>
#include <deque>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <thread>
#include <vector>

namespace aurora::gfx::render_worker {

enum class ItemType : uint8_t {
  BeginFrame,
  EncodePass,
  EndFrame,
  Sync,
  Shutdown,
};

using WorkCallback = std::function<void()>;

struct SyncState {
  std::mutex mutex;
  std::condition_variable cv;
  bool complete = false;
};

struct QueueItem {
  ItemType type = ItemType::Sync;
  uint64_t frameId = 0;
  uint32_t passIndex = 0;
  WorkCallback work;
  std::shared_ptr<SyncState> sync;
};

class BoundedQueue {
public:
  explicit BoundedQueue(size_t capacity);

  bool push(QueueItem item);
  std::optional<QueueItem> pop_for(std::chrono::milliseconds timeout, bool& closed);
  void close();
  void reset();
  [[nodiscard]] size_t size() const;

private:
  size_t m_capacity = 0;
  mutable std::mutex m_mutex;
  std::condition_variable m_notEmpty;
  std::condition_variable m_notFull;
  // RL-NX (Stage121): Fixed-capacity ring + waiter flags eliminate deque allocs, empty-poll locks, and spurious notify_one().
  std::vector<QueueItem> m_ring;
  size_t m_head = 0;
  size_t m_tail = 0;
#ifdef __SWITCH__
  // 136D2: one publisher at a time, even when a sync or shutdown producer
  // overlaps FIFO traffic. The consumer never waits on this flag.
  std::atomic_flag m_publishing = ATOMIC_FLAG_INIT;
  void enter_publisher();
#endif
  std::atomic<size_t> m_sizeAtomic{0};
  std::atomic<bool> m_closedAtomic{false};
  std::atomic<bool> m_consumerWaiting{false};
  std::atomic<uint32_t> m_producerWaiters{0};
  bool m_closed = false;
};

class FrameSlotPool {
public:
  // RL-NX (Stage172): takeTurns hands the slots out in order, so the one used longest ago comes next.
  explicit FrameSlotPool(size_t slotCount, bool takeTurns = false);

  size_t acquire();
  std::optional<size_t> try_acquire();
  void release(size_t slot);
  void reset();
  [[nodiscard]] size_t free_count() const;

private:
  mutable std::mutex m_mutex;
  std::condition_variable m_cv;
  std::vector<bool> m_freeSlots;
  const bool m_takeTurns = false; // RL-NX (Stage172)
  size_t m_next = 0;
};

void initialize();
void shutdown();

void enqueue_begin_frame(uint64_t frameId, WorkCallback work);
void enqueue_encode_pass(uint64_t frameId, uint32_t passIndex, WorkCallback work);
void enqueue_end_frame(uint64_t frameId, WorkCallback work);
void enqueue_work(WorkCallback work);
// Runs work on the render worker after all queued items and waits for it to finish.
void run(WorkCallback work);
void synchronize();

bool is_worker_thread() noexcept;
bool is_idle() noexcept;

} // namespace aurora::gfx::render_worker
