// RL-NX: Stage 29. Inclusive elapsed spans on the active guest fiber, not scheduled CPU time.
#pragma once
#include <stdint.h>
struct RlTerrainTotals { uint64_t started[3],calls[3],inclusive[3],exclusive[3]; };
extern "C" void rlnxTerrainTimingSet(int);
extern "C" int rlnxTerrainTimingOn();
extern "C" RlTerrainTotals rlnxTerrainTotals();
namespace rt {
// RL-NX: The serial fiber switch pauses this clock; other fibers and root work are excluded.
struct TerrainClock {
 uint64_t elapsed=0,start=0,exclusive=0;
 void resume(uint64_t now){start=now;}
 void pause(uint64_t now){elapsed+=now-start;}
 uint64_t read(uint64_t now)const{return elapsed+now-start;}
};
// RL-NX: Descendant exclusive time partitions nested terrain spans, including recursive calls.
struct TerrainSample {
 uint64_t begin,children;
 explicit TerrainSample(const TerrainClock& clock,uint64_t now):begin(clock.read(now)),children(clock.exclusive){}
 void finish(TerrainClock& clock,uint64_t now,uint64_t& inclusive,uint64_t& exclusive)const {
  inclusive=clock.read(now)-begin;const auto nested=clock.exclusive-children;
  exclusive=inclusive>=nested?inclusive-nested:0;clock.exclusive+=exclusive;
 }
};
struct Ctx;
TerrainClock& terrainFiberClock(Ctx&);
} // namespace rt
