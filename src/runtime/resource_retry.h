// RL-NX (Stage143). GSWE64 l07/00 only. No longer in the game: resource_repair.h (Stage182) covers every packed file.
// Kept for switch/tools/test_stage143.py. Read from the mounted image.
// Called while 7FD5B1BC still owns the output, before 7FD5B4E0 fixes up offsets.
#pragma once
#include <memory>
#include <new>
#include <zlib.h>

namespace rt {
inline const char* retryResource143(const Ctx& c) {
    constexpr u32 packed=5390848, size=8493712, sum=0x579066EC;
    constexpr u32 offset=0x26010000+26316032; // lvlPack01.dat + lvlPack01.dir entry
    const u32 sp=c.r[1], info=c.r[26], handle=c.r[28];
    const auto ram=[](u32 a,u32 n) { return a-kGuestRamBase<=kGuestRamSize-n; };
    // A descriptor may itself live in a resident VM page. Read only
    // aligned words, with no fault handling or guest pager reentry.
    const auto word=[&](u32 a) -> u32 {
        if (a&3) return 0;
        if (ram(a,4)) return ld32be(g_ram+(a-kGuestRamBase));
        if (isVm(a)) {
            const u8* p=g_vmRead[(a-kVmStart)>>12];
            if (p) return ld32be(p+(a&4095));
        }
        return 0;
    };
    // 7FC236E8 saves LR at caller SP+4 and formats into SP+6C.
    if ((c.lr!=0x7FC23788 && c.lr!=0x7FC237A0) || c.r[3]!=sp+0x6C ||
        !ram(sp,0x900) || word(sp)!=sp+0x880 || word(sp+0x884)!=0x7FD5B4E0 ||
        word(sp+8)!=0x7FDDDCD8) return "unexpected report frame";
    if ((!ram(info,44) && !isVm(info)) || (!ram(handle,16) && !isVm(handle)) ||
        word(handle+8)!=info ||
        word(info+32)!=size || word(info+36)!=packed || word(info+40)!=sum)
        return "unexpected resource descriptor";
    const u32 dest=word(handle+12), produced=word(sp+0x880+0x28);
    logf("resource","dest=%08X total_out=%u computed=%08X expected=%08X",dest,produced,c.r[24],sum);
    // Cross-check the allocation with the live guest z_stream, including
    // partial inflate. Never redirect through a VM alias or touch the stack.
    if (!ram(dest,size) || dest<0x800A0000 || (dest&31) || produced>size ||
        word(sp+0x8A0)!=dest+produced || word(sp+0x8A4)!=size-produced ||
        (dest<sp+0x900 && dest+size>sp) || (dest<info+44 && dest+size>info) ||
        (dest<handle+16 && dest+size>handle)) return "invalid destination";
    std::unique_ptr<u8[]> tmp(new(std::nothrow) u8[packed+size]);
    if (!tmp || !discRead(offset,tmp.get(),packed)) return "retry read failed";
    u8* clean=tmp.get()+packed;
    uLongf n=size;
    if (uncompress(clean,&n,tmp.get(),packed)!=Z_OK || n!=size ||
        adler32(1,clean,size)!=sum) return "retry validation failed";
    u8* out=g_ram+(dest-kGuestRamBase);
    u32 first=0;
    while (first<size && out[first]==clean[first]) ++first;
    if (first==size) return "output already valid";
    logf("resource","first difference at %u old=%02X new=%02X",first,out[first],clean[first]);
    memcpy(out,clean,size);
    return "restored verified l07/00";
}
} // namespace rt
