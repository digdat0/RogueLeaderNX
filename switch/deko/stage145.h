// RL-NX (Stage145). Independent streams on the serialized guest and GX
// producers. Only sampled work reads the clock. Durations include preemption.
#pragma once
#include "stage136.h"
namespace s145 {
inline std::atomic<bool> enabled{false};
enum Metric { Tiles, TileTicks, Grids, GridTicks, Draws, Arrays, Pipeline,
              Textures, Uniform, Command, Frames, Vert, Index, Storage, Ubo,
              Reused, Sent, Candidate, GridVert, GridIndex, Count };
inline std::atomic<uint64_t> totals[Count]{};
inline void add(Metric i,uint64_t value) {
    totals[i].fetch_add(value,std::memory_order_relaxed);
}
// Jitter the interval to avoid locking to recurring strips/materials.
// One writer per tag, same serialization as the respective GX/guest state.
template<Metric Tag> inline uint64_t start() {
    static uint32_t remaining=37+Tag,seed=0x542938abU+Tag;
    if (--remaining) return 0;
    seed=seed*1664525U+1013904223U;
    remaining=1+(seed>>24);
    return enabled.load(std::memory_order_relaxed) ? s136::tick() : 0;
}
inline void finish(uint64_t stamp,Metric count,Metric ticks) {
    if (stamp) {
        const auto elapsed=s136::tick()-stamp;
        add(count,1);
        add(ticks,elapsed);
    }
}
// Indexed array misses only. Same size and three existing probes at a
// different address are leads for offline analysis, never reuse authority.
struct Traffic {
    struct Entry { uint64_t a,b,c; uintptr_t addr; uint32_t size,frame; };
    Entry seen[512]{};
    uint64_t reused=0,sent=0,candidate=0,vertices=0,indices=0;
    void miss(uint32_t frame,uintptr_t addr,uint32_t size,uint64_t a,uint64_t b,uint64_t c) {
        sent+=size;
        // RL-NX (Stage167): the candidate lookup answered its question (2% of bytes) and cost Core 0 about
        // 0.15 ms/frame whenever PERF LOG was on. Kept for an explicit diagnostic build.
#ifndef RL_NX_TRAFFIC_CANDIDATES
        (void)frame; (void)addr; (void)a; (void)b; (void)c;
#else
        if (size<24) return;
        uint64_t h=a^(b>>7)^(c<<5)^size;
        auto& e=seen[((h^(h>>32))*0x9e3779b97f4a7c15ULL)>>55];
        if (e.frame==frame && e.size==size && e.addr!=addr && e.a==a && e.b==b && e.c==c)
            candidate+=size;
        e={a,b,c,addr,size,frame};
#endif
    }
    void publish(uint64_t v,uint64_t i,uint64_t s,uint64_t u) {
        if (enabled.load(std::memory_order_relaxed)) {
            add(Frames,1); add(Vert,v); add(Index,i); add(Storage,s); add(Ubo,u);
            add(Reused,reused); add(Sent,sent); add(Candidate,candidate);
            add(GridVert,vertices); add(GridIndex,indices);
        }
        reused=sent=candidate=vertices=indices=0;
    }
};
inline Traffic traffic;
}
