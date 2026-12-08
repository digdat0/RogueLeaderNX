// RL-NX: Stage 29. Measure originals only; no native terrain replacement or guest workers yet.
#include "funcs.h"
#include "runtime.h"
#include "perfmon.h"
#include "terrain_timing.h"
#include "native_terrain.h" // RL-NX: Stage 30 independent native common path.
#include <atomic>
namespace {
std::atomic<bool> enabled{false};
struct Totals {std::atomic<uint64_t> started{0},calls{0},inclusive{0},exclusive{0};} totals[3];
}
extern "C" void rlnxTerrainTimingSet(int on){enabled.store(on!=0,std::memory_order_relaxed);rt::logf("terrain","TERRAIN TIMING %s (R2_TERRAIN_TIMING / - menu TERRAIN TIMING)",on?"on":"off");}
extern "C" int rlnxTerrainTimingOn(){return enabled.load(std::memory_order_relaxed);}
extern "C" RlTerrainTotals rlnxTerrainTotals(){RlTerrainTotals out{};for(unsigned i=0;i<3;++i){
 out.started[i]=totals[i].started.load(std::memory_order_relaxed);out.calls[i]=totals[i].calls.load(std::memory_order_relaxed);
 out.inclusive[i]=totals[i].inclusive.load(std::memory_order_relaxed);out.exclusive[i]=totals[i].exclusive.load(std::memory_order_relaxed);
 }return out;}
namespace rt {
// RL-NX: No retained stack pointers. A guest non-local exit leaves started > completed and no invented duration.
template<unsigned I,void(*Original)(Ctx&)> void measureTerrain(Ctx& c){
 if(!enabled.load(std::memory_order_relaxed)||g_oracleIo){Original(c);return;}
 auto& clock=terrainFiberClock(c);TerrainSample sample(clock,rlPmTick());
 totals[I].started.fetch_add(1,std::memory_order_relaxed);Original(c);
 uint64_t inclusive,exclusive;sample.finish(clock,rlPmTick(),inclusive,exclusive);
 totals[I].inclusive.fetch_add(inclusive,std::memory_order_relaxed);totals[I].exclusive.fetch_add(exclusive,std::memory_order_relaxed);
 totals[I].calls.fetch_add(1,std::memory_order_relaxed);
}
// RL-NX: Oracle probes the selected native path as well as its retained original fallback.
void terrainAdvance(Ctx& c){
#if defined(RL_NX_ORACLE)
 oracleProbe(0x7fcbad28u,c);
#endif
 if(!tryNativeTerrainAdvance(c))f_7FCBAD28_orig(c);
}
void hle_TerrainMeterBAD28(Ctx& c){measureTerrain<0,terrainAdvance>(c);}
void hle_TerrainMeterBC054(Ctx& c){measureTerrain<1,f_7FCBC054_orig>(c);}
void hle_TerrainMeterBB73C(Ctx& c){measureTerrain<2,f_7FCBB73C_orig>(c);}
} // namespace rt
