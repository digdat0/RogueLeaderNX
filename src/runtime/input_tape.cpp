// RL-NX: Stage 36 exact post-mapping SI input tape. All mutation is on the serial guest thread.
#include "input_tape.h"
#include "input_tape_codec.h"
#include "hw/gx_fifo.h"
#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <dirent.h>
#include <fcntl.h>
#include <memory>
#include <new>
#include <sys/stat.h>
#include <unistd.h>
namespace rt { void logf(const char*,const char*,...); }
#ifdef __SWITCH__
extern "C" const char rl_nx_version_label[]; // RL-NX: build provenance, independent of compiler timestamp.
#endif
namespace rt::input {
namespace {
using namespace tape;
enum State { Idle, Record, Replay, Unsaved, Error, Done };
std::atomic<int> state{Idle};
std::unique_ptr<Sample[]> samples;
uint32_t count=0, cursor=0;
bool rateWarned=false;
// RL-NX (Stage145). The game-thread reporter snapshots replay progress at
// frame boundaries. Zero is live input, including aborted/completed tapes.
uint32_t replayId=0;
constexpr const char* directory="sdmc:/switch/RogueLeader-NX/logs";
// RL-NX: scan only our versioned names; no deletion or replacement of previous recordings.
unsigned latest() {
    unsigned best=0;
    if(auto* d=opendir(directory)) {
        while(auto* e=readdir(d)) {
            unsigned n=0; int end=0;
            if(sscanf(e->d_name,"input-%u.r2i%n",&n,&end)==1 && end>0 && !e->d_name[end] && n>best)best=n;
        }
        closedir(d);
    }
    return best;
}
bool allocate() {
    if(!samples) samples.reset(new(std::nothrow) Sample[maxSamples]);
    if(!samples) {state=Error;logf("input-tape","RAM allocation failed");return false;}
    return true;
}
void save() {
    state=Unsaved;
    if(!count) {state=Idle;logf("input-tape","empty recording discarded (no file created)");return;}
    mkdir(directory,0777);
    char path[192]; const auto id=latest();
    if(id==~0u) {logf("input-tape","file ID exhausted; recording retained in RAM");return;}
    snprintf(path,sizeof path,"%s/input-%06u.r2i",directory,id+1);
    int fd=open(path,O_WRONLY|O_CREAT|O_EXCL,0666);
    if(fd<0) {logf("input-tape","save failed; RAM retained; A on RECORD retries");return;}
    std::array<uint8_t,headerBytes> h{};
    const uint8_t magic[8]={'R','L','N','X','I','N','P',1}; memcpy(h.data(),magic,8);
    put32(h.data()+8,sampleBytes); put32(h.data()+12,count);
    const auto checksum=crc(reinterpret_cast<const uint8_t*>(samples.get()),count*sampleBytes);
    put32(h.data()+16,checksum); put32(h.data()+20,0x47535745u);
    // RL-NX: bind recording metadata to the running NRO, while permitting cross-build A/B replay.
#ifdef __SWITCH__
    snprintf(reinterpret_cast<char*>(h.data()+24),64,"GSWE64 %s %s %s",rl_nx_version_label,__DATE__,__TIME__);
#else
    snprintf(reinterpret_cast<char*>(h.data()+24),64,"GSWE64 host-test %s %s",__DATE__,__TIME__);
#endif
    FILE* f=fdopen(fd,"wb");
    if(!f) {close(fd);logf("input-tape","fdopen failed; RAM retained");return;}
    bool ok=fwrite(h.data(),1,h.size(),f)==h.size();
    if(ok)ok=fwrite(samples.get(),sampleBytes,count,f)==count;
    if(fflush(f)!=0)ok=false;
    if(fclose(f)!=0)ok=false;
    if(!ok) {logf("input-tape","incomplete %s; RAM retained, retry creates a new file",path);return;}
    state=Idle;
    logf("input-tape","saved %s samples=%u crc=%08X; sample-index replay, not world-state replay",path,count,checksum);
}
void load() {
    if(!allocate())return;
    char path[192];snprintf(path,sizeof path,"%s/input-%06u.r2i",directory,latest());
    FILE* f=fopen(path,"rb"); if(!f){state=Error;logf("input-tape","no recording: %s",path);return;}
    std::array<uint8_t,headerBytes> h{};
    bool ok=fread(h.data(),1,h.size(),f)==h.size();
    uint32_t n=ok?get32(h.data()+12):0;
    ok=ok && n && n<=maxSamples;
    if(ok)ok=fread(samples.get(),sampleBytes,n,f)==n && fgetc(f)==EOF && !ferror(f);
    fclose(f);
    if(ok)ok=valid(h.data(),headerBytes+std::size_t(n)*sampleBytes,reinterpret_cast<const uint8_t*>(samples.get()));
    if(!ok){state=Error;logf("input-tape","invalid/truncated recording rejected: %s",path);return;}
    count=n;cursor=0;rateWarned=false;state=Replay;
    ++replayId;
    logf("input-tape","armed replay %s samples=%u crc=%08X id=%u source=%.64s",path,count,get32(h.data()+16),replayId,h.data()+24);
}
}
extern "C" uint64_t rlReplayProgress145() {
    if (state.load(std::memory_order_relaxed)!=Replay || !cursor || rateWarned) return 0;
    return (uint64_t(replayId)<<32)|cursor;
}
void tapeAction(bool replay) {
    // RL-NX: called only by menu actions, so allocation/file I/O stays outside measured gameplay.
    const int s=state.load();
    if(s==Unsaved || s==Record) {save();return;}
    if(s==Replay) {state=Idle;logf("input-tape","replay aborted at sample %u/%u",cursor,count);return;}
    if(replay)load();
    else if(allocate()){count=cursor=0;state=Record;logf("input-tape","armed recording; maximum %zu input polls; starts after menu release",maxSamples);}
}
const char* tapeStatus(bool replay) {
    switch(state.load()) {
    case Record:return replay?"BUSY":"REC/STOP";
    case Replay:return replay?"PLAY/STOP":"BUSY";
    case Unsaved:return "SAVE!";
    case Error:return "ERROR";
    case Done:return replay?"DONE":"READY";
    default:return replay?"A: LAST":"A: REC";
    }
}
void tapePoll(bool blocked,double hz) {
    if(blocked)return;
    const int s=state.load(std::memory_order_relaxed);
    if(s==Record) {
        auto& v=samples[count];
        for(int i=0;i<4;++i)encodePad(v.data()+i*9,padState(i));
        put32(v.data()+36,uint32_t(hz*1000.0+0.5));
        if(++count==maxSamples){state=Unsaved;logf("input-tape","buffer full; open minus and press RECORD to save");}
    } else if(s==Replay) {
        const auto& v=samples[cursor];
        if(!rateWarned && get32(v.data()+36)!=uint32_t(hz*1000.0+0.5)) {
            rateWarned=true;logf("input-tape","VI rate differs at sample %u; route comparison requires review",cursor);
        }
        for(int i=0;i<4;++i)decodePad(v.data()+i*9,padState(i));
        if(++cursor==count) {state=Done;logf("input-tape","replay complete samples=%u; live input resumes next poll",count);}
    }
}
}
