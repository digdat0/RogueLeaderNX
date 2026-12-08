// RL-NX (Stage79): The budget outlives its owner while CPU/GPU-retired leases remain charged.
#pragma once
#include <atomic>
#include <cstdint>
#include <memory>
namespace aurora::gx::scene {
class ResourceBudget {
  struct State { const uint64_t limit; std::atomic<uint64_t> used{0}; explicit State(uint64_t limit):limit(limit){} };
  std::shared_ptr<State> m_state;
  struct Charge {
    std::shared_ptr<State> state;uint64_t bytes;
    Charge(std::shared_ptr<State> state,uint64_t bytes):state(std::move(state)),bytes(bytes){}
    ~Charge(){state->used.fetch_sub(bytes,std::memory_order_acq_rel);}
  };
public:
  explicit ResourceBudget(uint64_t limit):m_state(std::make_shared<State>(limit)){}
  std::shared_ptr<const void> acquire(uint64_t bytes) const {
    auto current=m_state->used.load(std::memory_order_acquire);
    do {if(current>m_state->limit || bytes>m_state->limit-current)return {};
    }while(!m_state->used.compare_exchange_weak(current,current+bytes,std::memory_order_acq_rel,std::memory_order_acquire));
    return std::make_shared<const Charge>(m_state,bytes);
  }
  uint64_t used()const noexcept{return m_state->used.load(std::memory_order_acquire);}
  uint64_t limit()const noexcept{return m_state->limit;}
};
struct ResourceIdentity {
  uint64_t asset=0,generation=0,deviceEpoch=0;
  bool operator==(const ResourceIdentity&)const=default;
};
} // namespace aurora::gx::scene
