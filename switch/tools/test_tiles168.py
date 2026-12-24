"""RL-NX (Stage168): the tile order (8-byte keys) against the old order (whole records), on the production text."""
from pathlib import Path
import subprocess, tempfile
R = Path(__file__).resolve().parents[2]
s = (R / 'src/runtime/hle_hot_culling.cpp').read_text(encoding='utf-8')
a = s.index('                static_assert(sizeof(keys)')
sort = s[a:s.index('            // RL-NX (Stage160/162): Terrain Strip Direct Offload', a)]
sort = sort[:sort.rindex('}')]  # the closing brace of `if (count > 1)`
bucket = next(l for l in s.splitlines() if 'const u64 matBucket =' in l)
key = '(matBucket << 32) | (u64(y) << 16) | u64(x)'
assert key in s
code = r'''
#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <random>
using u8=uint8_t;using u16=uint16_t;using u32=uint32_t;using u64=uint64_t;
struct T {u64 sortKey;u32 id;};
int main(){
  std::mt19937 rng(168);u64 tiles=0;
  for(int round=0;round<400000;++round){
    const unsigned count=1+rng()%64;T batch[64];u64 keys[64];u8 order[64];
    const u32 curMat=(round&1)?65535u:rng()%6;const bool wide=rng()&1;
    for(unsigned i=0;i<count;++i){
      const u32 material=wide?rng()&65535u:(rng()%6?rng()%6:65535u),x=wide?rng()&32767u:rng()%9,y=wide?rng()&32767u:rng()%9;
      BUCKET
      batch[i]={KEY,i};order[i]=u8(i);
    }
    if(count>1){
SORT
    }
    T want[64];std::copy(batch,batch+count,want);
    std::stable_sort(want,want+count,[](const T&a,const T&b){return a.sortKey<b.sortKey;});
    for(unsigned i=0;i<count;++i)if(order[i]>=count||want[i].id!=batch[order[i]].id){std::printf("round %d position %u differs\n",round,i);return 1;}
    tiles+=count;
  }
  std::printf("tile order: %llu tiles in 400000 batches exact: ok\n",(unsigned long long)tiles);
}
'''.replace('BUCKET', bucket).replace('KEY', key).replace('SORT', sort)
with tempfile.TemporaryDirectory(ignore_cleanup_errors=True) as d:
    p = Path(d) / 't.cpp'; p.write_text(code)
    subprocess.run(['g++', '-std=c++20', '-O2', str(p), '-o', str(p.with_suffix('.exe'))], check=True)
    subprocess.run([str(p.with_suffix('.exe'))], check=True)
