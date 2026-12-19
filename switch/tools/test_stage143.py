"""Host replay of Stage 143 loader and FIFO against a local GSWE64 image."""
from pathlib import Path
import subprocess
import sys
import tempfile

fifo = Path('src/runtime/hw/gx_fifo.cpp').read_text(encoding='utf8')
small = fifo[fifo.index('__attribute__((always_inline)) static inline void copySmall32'):].split('\n}')[0]+'\n}'
append = fifo[fifo.index('void gxNativeFifoAppend('):fifo.index('    // RL-NX (Stage100/127/130): stream aligned')]
code = r"""
#include <cassert>
#include <cstdio>
#include <cstdint>
#include <cstring>
#include <vector>
using u8=uint8_t;
using u32=uint32_t;
constexpr u32 kGuestRamBase=0x80000000,kGuestRamSize=1<<24,kVmStart=0x7e000000;
u8 g_ram[kGuestRamSize],*g_vmRead[8192];
bool isVm(u32 a){return a-kVmStart<0x2000000;}
u32 ld32be(const u8* p){u32 x; memcpy(&x,p,4);return __builtin_bswap32(x);}
void put(u32 a,u32 v){v=__builtin_bswap32(v);memcpy(g_ram+(a-kGuestRamBase),&v,4);}
struct Ctx{u32 r[32]{},lr;};
template<typename... T> void logf(const char*,const char*,T...){}
bool bad=false;
std::vector<u8> disk;
bool discRead(u32 off,u8* dst,u32 n){
 assert(off==0x27928d00 && n==disk.size());
 memcpy(dst,disk.data(),n);
 if(bad)dst[0]^=1;
 return true;
}
#include "resource_retry.h"
u8 s_gp[64],*g_gpCur,raw[128];
struct {u8 *cur,*limit;u32 len,wrLocal;} g_rlnxRawFast;
struct {u32 bytes;} s_stats;
constexpr u32 CR_LINK=1,CR_READ=2,CR_BP=4;
u32 s_piWp,s_piBase=64,s_piEnd=128,s_cpCr,s_cpWp,s_cpRp,s_cpEnd=128,s_cpBase=64,s_cpBp;
bool g_oracleIo=false,s_gpAsync=true,s_gpRaw=true,s_chunkSink=true;
void copy32xN(u8*d,const u8*s,u32 n){memcpy(d,s,n);}
void copy32xN_dual(u8*d,u8*r,const u8*s,u32 n){memcpy(d,s,n);memcpy(r,s,n);}
bool fallback;
void burst(){fallback=true;}
""" + small + append + r"""
 assert(false);
}
int main(){
 constexpr u32 base=0x80200000, size=8493712, sp=0x800A2000, h=0x80010000, i=h+64;
 disk.resize(5390848);
 FILE* f=fopen("input.bin","rb"); assert(f && fread(disk.data(),1,disk.size(),f)==disk.size());fclose(f);
 Ctx c{};
 c.r[1]=sp;c.r[3]=sp+108;c.lr=0x7FC23788;c.r[26]=i;c.r[28]=h;
 put(sp,sp+0x880);put(sp+0x884,0x7FD5B4E0);put(sp+8,0x7FDDDCD8);
 put(h+8,i);put(h+12,base);put(i+32,size);put(i+36,disk.size());put(i+40,0x579066ec);
 auto progress=[](u32 n){put(sp+0x8a0,base+n);put(sp+0x8a4,size-n);put(sp+0x8a8,n);};
 progress(321);
 u8* out=g_ram+(base-kGuestRamBase);
 memset(out,0x73,size);
 auto reject=[&](){assert(!strstr(rt::retryResource143(c),"restored"));for(u32 j=0;j<size;j++)assert(out[j]==0x73);};
 bad=true;reject();bad=false;
 for(u32 a:{sp,sp+8,sp+0x884,h+8,h+12,i+32,i+36,i+40,sp+0x8a0,sp+0x8a4,sp+0x8a8}){
   u32 v=ld32be(g_ram+(a-kGuestRamBase));put(a,~v);reject();put(a,v);
 }
 assert(strstr(rt::retryResource143(c),"restored"));
 assert(adler32(1,out,size)==0x579066ec && ld32be(out+size-4)==0x3690);
 assert(strstr(rt::retryResource143(c),"already valid"));
 c.lr=0x7FC237A0;progress(size);out[size-1]^=1;
 assert(strstr(rt::retryResource143(c),"restored"));
 assert(adler32(1,out,size)==0x579066ec);
 u8 seq[64];for(u32 i=0;i<64;i++)seq[i]=i*17+3;
 for(u32 mode=0;mode<5;mode++)for(u32 k=0;k<32;k++)for(u32 n=0;n<=32;n++){
    memset(g_ram,0,256);memcpy(s_gp,seq,k);g_gpCur=s_gp+k;
    s_cpCr=mode==1?3:mode==2?7:mode==3?1:0;
    u32 wp=mode==4?128:64;s_piWp=wp|0x20000000;
    s_cpWp=s_cpRp=s_cpBp=wp;s_stats.bytes=0;fallback=false;
    g_rlnxRawFast={raw,raw+128,0,0};
    gxNativeFifoAppend(seq+k,n);
    bool full=k+n>=32;
    assert(fallback==(full && mode!=1));
    assert(g_gpCur==s_gp+((k+n)&31) && !memcmp(s_gp,seq+(full?32:0),(k+n)&31));
    assert(s_stats.bytes==(full?32:0));
    if(full && mode==1){
        assert(!memcmp(g_ram+wp,seq,32) && s_piWp==0x20000060);
        assert(s_cpWp==wp+32*mode && s_cpRp==s_cpWp);
        assert(g_rlnxRawFast.len==mode*32 && (!mode || !memcmp(raw,seq,32)));
    }
 }
 puts("Verified partial/full recovery, 12 rejection cases, 5280 FIFO cases");
}
"""
with tempfile.TemporaryDirectory(dir="build-switch/tmp") as tmp:
    path=Path(tmp).resolve()
    with open(sys.argv[1],"rb") as iso:
        iso.seek(0x27928d00)
        (path/"input.bin").write_bytes(iso.read(5390848))
    (path/"test.cpp").write_text(code)
    (path/"resource_retry.h").write_bytes(Path("src/runtime/resource_retry.h").read_bytes())
    subprocess.run(["g++","-O2","-std=c++20","test.cpp","-lz","-o","test.exe"],cwd=path,check=True)
    subprocess.run([path/"test.exe"],cwd=path,check=True)
