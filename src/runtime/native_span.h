// RL-NX: Resolve a whole resident native operand without invoking the guest pager.
#pragma once
namespace rt {
// RL-NX: The caller must finish all validation before writing or handing spans to a worker.
inline u8* nativeSpan(u32 a,u32 n,bool write) {
    if(!n || a+n<a) [[unlikely]] return nullptr;
    // RL-NX (Stage105B): single-test arena fast path + single-page VM fast path.
    const u32 ramOff = a - 0x80000000u;
    if(ramOff < kGuestRamSize && n <= kGuestRamSize - ramOff) [[likely]] return g_ram + ramOff;
    const u32 vmOff = a - kVmStart;
    if(vmOff < kVmLen && n <= kVmLen - vmOff) [[likely]] {
        auto** table=write?g_vmWrite:g_vmRead;
        const u32 first=vmOff>>12;
        u8* p=table[first];if(!p) [[unlikely]] return nullptr;
        const u32 last=(vmOff+n-1)>>12;
        if(first==last) [[likely]] return p+(a&4095);
        for(u32 page=first+1;page<=last;++page)if(table[page]!=p+(page-first)*4096)return nullptr;
        return p+(a&4095);
    }
    const u32 lcOff = a - kLockedCacheBase;
    if(lcOff < kLockedCacheLen && n <= kLockedCacheLen - lcOff)return lockedCachePtr()+lcOff;
    return nullptr;
}
// RL-NX: Check host overlap as well as guest overlap, since VM pages may alias MEM1.
inline bool nativeOverlap(const void* a,u32 an,const void* b,u32 bn) {
    const auto x=reinterpret_cast<uintptr_t>(a),y=reinterpret_cast<uintptr_t>(b);
    return x<y+bn && y<x+an;
}
} // namespace rt
