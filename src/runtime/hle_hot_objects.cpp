// RL-NX: Stage 45 resident object helpers and original fallbacks.
#ifdef __SWITCH__
#include "../../switch/deko/stage136.h"
#endif
#include "funcs.h"
#include "runtime.h"
#include "native_span.h"
#include <array>
#include <atomic>
namespace rt {
extern std::atomic<bool> g_hotMaster;
bool hotMasterOn();bool hotFunctionDisabled(u32);
namespace {
std::atomic<bool> groupOn{true};
// RL-NX: Stage 45/115 BE halfword accessor using single rev16.
inline u16 hotHalf(const u8* p) { u16 v; std::memcpy(&v, p, 2); return __builtin_bswap16(v); }
// RL-NX (Stage109/115/131/164): Inline MEM1 + single-page VM fast path with hoisted memBase().
inline const u8* fastReadSpanM(u8* M, u32 a, u32 n) {
    if (inArenaN(a, n)) [[likely]] return arenaPtrM(M, a);
    const u32 o = a - kVmStart;
    if (o < kVmLen && (o & 0xFFFu) + n <= 0x1000u) [[likely]] {
        if (const u8* pg = g_vmRead[o >> 12]) [[likely]] return pg + (o & 0xFFFu);
    }
    return nativeSpan(a, n, false);
}
inline u8* fastWriteSpanM(u8* M, u32 a, u32 n) {
    if (inArenaN(a, n)) [[likely]] return arenaPtrM(M, a);
    const u32 o = a - kVmStart;
    if (o < kVmLen && (o & 0xFFFu) + n <= 0x1000u) [[likely]] {
        if (u8* pg = g_vmWrite[o >> 12]) [[likely]] return pg + (o & 0xFFFu);
    }
    return nativeSpan(a, n, true);
}
// RL-NX (Stage164): Direct VM-first helper for 0x7FDE9AB4 (always in VM, avoids wasted inArenaN check).
inline const u8* fastVmReadSpan(u32 a, u32 n) {
    const u32 o = a - kVmStart;
    if (o < kVmLen && (o & 0xFFFu) + n <= 0x1000u) [[likely]] {
        if (const u8* pg = g_vmRead[o >> 12]) [[likely]] return pg + (o & 0xFFFu);
    }
    return nativeSpan(a, n, false);
}
// RL-NX: Stage 45/164. Resident handle lookup, preserving r4 on every return.
bool objectHandle(Ctx& c) {
    if (g_trace || RT_WATCHING() || (g_irqPending && !g_oracleIo)) return false;
    const u32 handle=c.r[3], index=handle&0xffffu;
    u32 arg4=0x7fdf0000u, result=0;
    constexpr u32 state=0x7fde9840u;
    if (index!=0xffffu) {
        const u8* globals=fastVmReadSpan(state+628,20);
        if (!globals) return false;
        u8* const M = memBase();
        arg4=ld32be(globals+16);
        const u8* serial=fastReadSpanM(M, arg4+2*index,2);
        if (!serial) return false;
        if (hotHalf(serial)==handle>>16) {
            const u8* entry=fastReadSpanM(M, ld32be(globals+12)+8*index+4,4);
            if (!entry) return false;
            const u32 objectId=ld32be(entry);
            arg4=objectId;
            const u8* slot=fastReadSpanM(M, ld32be(globals)+4*(objectId&0x3fffu),4);
            if (!slot) return false;
            result=ld32be(slot);
            if (result) {
                const u8* generation=fastReadSpanM(M, ld32be(globals+8)+2*(objectId&0x3fffu),2);
                if (!generation) return false;
                arg4=rotl(objectId,18)&0x3ffffu;
                if (arg4!=hotHalf(generation)) result=0;
            }
        }
    }
    c.r[3]=result;c.r[4]=arg4;
    return true;
}

// RL-NX: Resolve the linked list once. No guest mutation occurs until a live
// entry or list end is established, so a pending loop IRQ can use the original.
bool nextLiveObject(Ctx& c) {
    if (g_trace || RT_WATCHING() || (g_irqPending && !g_oracleIo)) return false;
    u8* const M = memBase();
    u8* cursor=fastWriteSpanM(M, c.r[3],2);
    if (!cursor) return false;
    const u32 index=hotHalf(cursor);
    if (index==0xffffu) { c.r[3]=~0u;return true; }
    constexpr u32 state=0x7fde984cu;
    const u8* globals=fastVmReadSpan(state+616,20); // RL-NX (Stage168): 20, the serial table pointer is the fifth word
    if (!globals) return false;
    const u32 links=ld32be(globals+12),objects=ld32be(globals);
    // RL-NX (Stage115/164): Hoist contiguous MEM1 table base checks + memBase() out of the linked-list loop.
    const u8* linksBase = inArenaN(links, 0x80000u) ? arenaPtrM(M, links) : nullptr;
    const u8* objectsBase = inArenaN(objects, 0x10000u) ? arenaPtrM(M, objects) : nullptr;
    const u8* first=linksBase ? (linksBase + 8*index) : fastReadSpanM(M, links+8*index,2);
    if (!first) return false;
    u32 next=hotHalf(first),arg4=state,result=~0u;
    unsigned visited=0;
    const bool oracle = g_oracleIo;
    // RL-NX (Stage117/134/164): Fast MEM1-resident inner loop without per-call s136 atomic counter.
    if (linksBase && objectsBase && !oracle) [[likely]] {
        while (next!=0xffffu) {
            if (((++visited & 7u) == 0u) && (g_irqPending || visited>65536)) [[unlikely]] return false;
            const u8* node = linksBase + 8u * (next & 0xffffu);
            const u32 nextLink = hotHalf(node);
            if (nextLink != 0xffffu) __builtin_prefetch(linksBase + 8u * nextLink, 0, 1);
            const u32 handle = ld32be(node + 4);
            if (handle != 0xffffffffu) {
                arg4 = 8u * (handle & 0xffffu);
                // Self-referencing handles already have their complete entry in registers.
                const u32 id = ((handle & 0xffffu) == next) ? handle : ld32be(linksBase + arg4 + 4);
                const u32 objOff = 4u * (id & 0x3fffu);
                arg4 = ld32be(objectsBase + objOff);
                const u8* flag = inArenaN(arg4 + 122u,2) ? arenaPtrM(M, arg4 + 122u) : fastReadSpanM(M, arg4 + 122u, 2);
                if (!flag) [[unlikely]] return false;
                if (hotHalf(flag) == 0) {
                    result = handle;
                    // RL-NX (Stage167): warm the object the next call will test while the caller works on this one
                    // (that flag load stalled 0.144 ms/frame). Both table reads are bounds-proven above.
                    if (nextLink != 0xffffu) {
                        const u32 nh = ld32be(linksBase + 8u * nextLink + 4u);
                        if (nh != 0xffffffffu) {
                            const u32 object = ld32be(objectsBase + 4u * (nh & 0x3fffu));
                            __builtin_prefetch(M + object + 122u, 0, 3);
                            // RL-NX (Stage168): hints only, what the caller reads next: objectHandle's two tables
                            // (serial by index, generation by id), then the object's flags (+0) and its vtable and
                            // position (+0x80, +0xA8). A hint to an unmapped address is ignored.
                            __builtin_prefetch(M + object, 0, 3);
                            __builtin_prefetch(M + object + 0x80u, 0, 3);
                            __builtin_prefetch(M + ld32be(globals + 16) + 2u * (nh & 0xffffu), 0, 3);
                            __builtin_prefetch(M + ld32be(globals + 8) + 2u * (nh & 0x3fffu), 0, 3);
                        }
                    }
                    break;
                }
            }
            next = nextLink;
        }
    } else {
        while (next!=0xffffu) {
            if ((g_irqPending && !oracle) || ++visited>65536) return false;
            if(g_irqPending && oracle)oracleSafepoint(); // RL-NX: Stage 45 muted reference edge.
            const u8* node=linksBase ? (linksBase + 8*(next&0xffffu)) : fastReadSpanM(M, links+8*(next&0xffffu),8);
            if (!node) return false;
            const u32 handle=ld32be(node+4);
            if (handle!=0xffffffffu) {
                arg4=8*(handle&0xffffu);
                const u8* indirect=linksBase ? (linksBase + arg4 + 4) : fastReadSpanM(M, links+arg4+4,4);
                if (!indirect) return false;
                const u32 objOff = 4*(ld32be(indirect)&0x3fffu);
                const u8* pointer=objectsBase ? (objectsBase + objOff) : fastReadSpanM(M, objects+objOff,4);
                if (!pointer) return false;
                arg4=ld32be(pointer);
                const u8* flag=fastReadSpanM(M, arg4+122,2);
                if (!flag) return false;
                if (hotHalf(flag)==0) { result=handle;break; }
            }
            next=hotHalf(node);
        }
    }
    cursor[0]=u8(next>>8);cursor[1]=u8(next);
    c.r[3]=result;c.r[4]=arg4;
    return true;
}

// RL-NX: Stage 45/164. A valid position cache only needs the optional vec4 copy.
bool cachedObjectPosition(Ctx& c) {
    if(g_trace || RT_WATCHING() || (g_irqPending && !g_oracleIo)) return false;
    const u32 sp = c.r[1];
    if(sp<0x80000028u || sp>=0x90000000u || !inArenaN(sp-40u,48u)) return false;
    u8* const M = memBase();
    u8* const stack = arenaPtrM(M, sp-40u);
    const u8* object=fastReadSpanM(M, c.r[4],530);
    if(!object || !object[529] || nativeOverlap(stack,48,object,530)) return false;
    u8* output=c.r[5]?fastWriteSpanM(M, c.r[5],16):nullptr;
    if(c.r[5] && (!output || nativeOverlap(output,16,object,530) || nativeOverlap(output,16,stack,48))) return false;
    st32be(stack+44,c.lr);
    if(output)std::memcpy(output,object+440,16);
    c.r[3]=c.r[4]+440;
    return true;
}
struct Entry {
    u32 address;bool (*native)(Ctx&);void (*translated)(Ctx&);
    bool disabled=false;u64 calls=0,fallbacks=0;
};
Entry entries[]={
{0x7fc0ce48u,nextLiveObject,f_7FC0CE48_orig},
{0x7fc0dc60u,objectHandle,f_7FC0DC60_orig},
{0x7fc12734u,cachedObjectPosition,f_7FC12734_orig}
};
inline bool enabled(const Entry& entry){return g_hotMaster.load(std::memory_order_relaxed) && groupOn.load(std::memory_order_relaxed) && !entry.disabled;}
void note(const char* phase,const Entry& entry){
    logf("hot-native","%s %08X enabled=%d calls=%llu fallback=%llu",phase,entry.address,enabled(entry),
         (unsigned long long)entry.calls,(unsigned long long)entry.fallbacks);
}
template<bool (*Native)(Ctx&), void (*Orig)(Ctx&)>
__attribute__((always_inline)) inline void runDirect(Entry& entry, Ctx& c) {
#if defined(RL_NX_ORACLE)
    oracleProbe(entry.address,c);
#endif
    if(enabled(entry) && Native(c)) [[likely]] {
#if defined(RL_NX_ORACLE)
        if(g_oracleIo) [[unlikely]] { logf("hot-oracle","%08X ran native",entry.address); return; }
#endif
        if(++entry.calls == 1u) [[unlikely]] note("first native",entry);
        return;
    }
#if defined(RL_NX_ORACLE)
    if(!g_oracleIo)
#endif
        ++entry.fallbacks;
    Orig(c);
}
} // namespace
void hotObjectsTotals(const char* phase){for(const auto& entry:entries)note(phase,entry);}
void hotObjectsBoot(bool on){for(auto& entry:entries)entry.disabled=hotFunctionDisabled(entry.address);groupOn.store(on);}
void setHotObjects(bool on){groupOn.store(on);hotObjectsTotals("objects");}
bool hotObjectsOn(){return groupOn.load();}
void hle_NextLiveObjectHot(Ctx& c){runDirect<nextLiveObject,f_7FC0CE48_orig>(entries[0],c);}
void hle_ObjectHandleHot(Ctx& c){runDirect<objectHandle,f_7FC0DC60_orig>(entries[1],c);}
void hle_CachedPositionHot(Ctx& c){runDirect<cachedObjectPosition,f_7FC12734_orig>(entries[2],c);}

#if defined(RL_NX_ORACLE)
bool hotObjectsFixtureActive=false;
void hotObjectsOracleFrame(const Ctx& saved){
    if(!hotMasterOn() || !groupOn.load())return;
    constexpr u32 base=0x8f060000,state=0x7fde9840u,page=(0x7fde9000u-kVmStart)>>12;
    static std::array<u8,0xa000> prior;
    memcpy(prior.data(),arenaPtr(base),prior.size());memset(arenaPtr(base),0,prior.size());
    u8* priorRead=g_vmRead[page];u8* priorWrite=g_vmWrite[page];
    g_vmRead[page]=g_vmWrite[page]=arenaPtr(base+0x8000);
    const u32 serial=base+0x1000,links=base+0x2000,pointers=base+0x3000,generations=base+0x3800;
    const u32 object=base+0x4000,output=base+0x6000;
    wr32(state+644,serial);wr32(state+640,links);wr32(state+628,pointers);wr32(state+636,generations);
    wr16(serial+2,0x1234);wr32(links+12,0x4002);wr32(pointers+8,object);wr16(generations+4,1);
    hotObjectsFixtureActive=true;
    for(auto& entry:entries){
        Ctx fixture=saved;fixture.r[1]=base+0x7000;fixture.r[2]=0x8009ea20;fixture.r[13]=0x8009ada0;fixture.lr=0x7fc12340;
        fixture.r[3]=0x12340001;fixture.r[4]=object;fixture.r[5]=output;
        if(entry.address==0x7fc0ce48){
            fixture.r[3]=output;wr16(output,0);wr16(links,1);wr16(links+8,0xffff);wr32(links+12,1);
            wr32(pointers+4,object);wr16(object+122,0);
        }else if(entry.address==0x7fc0dc60){wr32(links+12,0x4002);}
        else{
            fixture.r[3]=base+0x5000;wr8(object+529,1);
            for(unsigned i=0;i<4;++i)wr32(object+440+4*i,fbits(float(i)+1));
        }
        oracleProbe(entry.address,fixture);
    }
    hotObjectsFixtureActive=false;
    g_vmRead[page]=priorRead;g_vmWrite[page]=priorWrite;memcpy(arenaPtr(base),prior.data(),prior.size());
}
#endif
} // namespace rt
