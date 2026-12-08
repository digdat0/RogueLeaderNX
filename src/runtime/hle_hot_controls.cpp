// RL-NX: Stage 48. Persist the requested groups whose bodies await exactness proof.
#include "runtime.h"
#include <atomic>
namespace rt {
bool hotMasterOn();
namespace {std::atomic<bool> terrain{true},large{true};}
void hotOtherGroupsTotals(const char* phase){
    logf("hot-native","%s TERRAIN selected=%d master=%d native_functions=0",phase,terrain.load(),hotMasterOn());
    logf("hot-native","%s LARGE selected=%d master=%d native_functions=0",phase,large.load(),hotMasterOn());
}
void hotOtherGroupsBoot(bool t,bool l){terrain.store(t);large.store(l);}
void setHotTerrain(bool on){terrain.store(on);hotOtherGroupsTotals("terrain");}
void setHotLarge(bool on){large.store(on);hotOtherGroupsTotals("large");}
bool hotTerrainOn(){return terrain.load();}bool hotLargeOn(){return large.load();}
} // namespace rt
