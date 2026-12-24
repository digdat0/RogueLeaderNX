#!/usr/bin/env python3
# RL-NX (Stage168): run fastmem_entry.S's fault path instruction by instruction, with a simulated kernel, and check that
# every register survives, that a register lost in the system call is repaired and that the loss is reported.
# RL-NX (Stage169): the way back is a branch through x18 with no system call; x18 is the one register that changes.
# Ryujinx does not deliver guest data aborts, so this is the only test of that path without a console.
import os, random, re, struct, subprocess, tempfile
R=os.path.dirname(os.path.dirname(os.path.dirname(os.path.abspath(__file__))))
B="C:/devkitPro/devkitA64/bin/aarch64-none-elf-"
d=tempfile.mkdtemp(); o=os.path.join(d,"e.o"); env=dict(os.environ,TMP=d,TEMP=d)
subprocess.run([B+"gcc","-c",os.path.join(R,"switch/src/fastmem_entry.S"),"-o",o],check=True,env=env)
dis=subprocess.run([B+"objdump","-dr","--no-show-raw-insn","-j",".text.rl_fm_entry",o],check=True,capture_output=True,text=True,env=env).stdout
code,sym,rel={}, {}, {}; last=0
for l in dis.splitlines():
    if m:=re.match(r"^([0-9a-f]+) <(.+)>:",l): sym[m[2]]=int(m[1],16)
    elif m:=re.match(r"^\s+([0-9a-f]+): (R_\S+)\s+(\S+)",l): rel[last]=(m[2],m[3])
    elif m:=re.match(r"^\s+([0-9a-f]+):\s+(\S+)\s*(.*)$",l): last=int(m[1],16); code[last]=(m[2],m[3].split("//")[0].split("<")[0].strip())
T=0x100000; DATA={"g_rlFmBase":0x5000,"g_rlFmPassPc":0x5100,"g_rlPagesEntry":0x5200}
M64=(1<<64)-1
class Cpu:
    def __init__(s): s.x=[0]*31; s.sp=0; s.q=[bytes(16)]*32; s.mem={}; s.f=(0,0); s.sysr={"fpsr":0,"fpcr":0}
    def rb(s,a,n): return bytes(s.mem.get(a+i,0xEE) for i in range(n))
    def wb(s,a,b):
        for i,c in enumerate(b): s.mem[a+i]=c
def target(sy):
    n,_,k=sy.partition("+"); k=int(k,16) if k else 0
    if n in DATA: return DATA[n]+k
    if n==".text.rl_fm_entry": return T+k
    return T+sym[n]+k
def run(c,pc,svc,slow):
    steps=0
    while True:
        steps+=1; assert steps<3000,"runaway"
        off=pc-T; op,a=code[off]; r=rel.get(off); A=[t.strip() for t in re.split(r",(?![^\[]*\])",a)]
        def g(n):
            if n in("xzr","wzr"): return 0
            if n=="sp": return c.sp
            return c.x[int(n[1:])]&(M64 if n[0]=="x" else 0xffffffff)
        def st(n,v):
            if n in("xzr","wzr"): return
            if n=="sp": c.sp=v&M64
            else: c.x[int(n[1:])]=v&(M64 if n[0]=="x" else 0xffffffff)
        def val(t): return int(t[1:],0) if t[0]=="#" else g(t)
        def addr(i):
            m=re.match(r"\[(\w+)(?:, #(-?\w+))?\](!)?",A[i]); b=g(m[1]); k=int(m[2],0) if m[2] else 0
            if r and "LO12" in r[0]: k=target(r[1])&0xfff
            if i+1<len(A): st(m[1],b+int(A[i+1][1:],0)); return b
            if m[3]: st(m[1],b+k)
            return b+k
        nx=pc+4
        if op in("ldp","stp"):
            p=addr(2)
            n=16 if A[0][0]=="q" else 8
            for i in(0,1):
                if op=="stp": c.wb(p+i*n, c.q[int(A[i][1:])] if n==16 else struct.pack("<Q",g(A[i])))
                elif n==16: c.q[int(A[i][1:])]=c.rb(p+i*n,16)
                else: st(A[i],struct.unpack("<Q",c.rb(p+i*n,8))[0])
        elif op in("ldr","str"):
            p=addr(1); n=8 if A[0][0]=="x" else 4
            if op=="str": c.wb(p,(g(A[0])).to_bytes(n,"little"))
            else: st(A[0],int.from_bytes(c.rb(p,n),"little"))
        elif op=="adrp": st(A[0],target(r[1])&~0xfff)
        elif op in("add","sub"):
            v=val(A[2]);
            if r and "LO12" in r[0]: v=target(r[1])&0xfff
            st(A[0],g(A[1])+(v if op=="add" else -v))
        elif op=="and": st(A[0],g(A[1])&val(A[2]))
        elif op=="lsr": st(A[0],g(A[1])>>val(A[2]))
        elif op=="mov": st(A[0],val(A[1]))
        elif op=="cmp": c.f=(g(A[0])==val(A[1]),)
        elif op=="ccmp": assert A[2:]==["#0x0","eq"]; c.f=(c.f[0] and g(A[0])==val(A[1]),)
        elif op in("b.eq","b.ne"):
            if c.f[0]==(op=="b.eq"): nx=T+int(a,16)
        elif op in("cbz","cbnz"):
            if (g(A[0])==0)==(op=="cbz"): nx=T+int(A[1],16)
        elif op=="b": nx=T+int(a,16)
        elif op=="mrs": st(A[0],c.sysr[A[1]])
        elif op=="msr": c.sysr[A[0]]=g(A[1])
        elif op=="br": return ("br",g(A[0]))
        elif op=="udf": return ("udf",pc)
        elif op=="bl":
            if r[1].startswith("svcReturn"): return ("svc",pc)
            assert r[1].startswith("rl_fm_slow"),r
            slow(c,c.x[0])
            for i in range(1,19): c.x[i]=random.getrandbits(64)     # caller-saved registers and vectors are clobbered
            c.q=[random.randbytes(16) for _ in range(32)]; c.x[30]=nx; c.x[0]=1
        else: raise SystemExit(f"unhandled {op} {a}")
        pc=nx
INFO=0x9000; WIN=0x10_0000_0000; ENTRY=T+sym["__libnx_exception_entry"]
def trial(loseIn,seed):
    random.seed(seed); c=Cpu(); c.mem={}
    for s in DATA.values(): c.wb(s,bytes(24))
    c.wb(DATA["g_rlFmBase"],struct.pack("<Q",WIN))
    X=[random.getrandbits(64) for _ in range(31)]; Q=[random.randbytes(16) for _ in range(32)]
    SP=0x800000+16*random.randrange(4096); PC=0x700000; PS=0x60000000; FP=(random.getrandbits(5),0)
    c.x=X[:]; c.q=Q[:]; c.sp=SP; c.sysr={"fpsr":FP[0],"fpcr":FP[1]}
    def enter(pc,pst,typ,far=0):
        c.wb(INFO,b"".join(struct.pack("<Q",v) for v in c.x[:9])+struct.pack("<QQQ",c.x[30],c.sp,pc)+struct.pack("<IIII",pst,0,0,0x92000007)+struct.pack("<Q",far))
        c.x[0]=typ; c.x[1]=INFO; c.sp=0xA000
    def leave():
        for i in range(9): c.x[i]=struct.unpack("<Q",c.rb(INFO+8*i,8))[0]
        lr,sp,pc=struct.unpack("<QQQ",c.rb(INFO+0x48,24)); c.x[30]=lr; c.sp=sp; return pc,struct.unpack("<I",c.rb(INFO+0x60,4))[0]
    enter(PC,PS,0x101,WIN+0x1234); assert run(c,ENTRY,0,None)[0]=="svc"
    pc,_=leave(); assert pc==T+sym["rl_fm_tramp"]; lost=[]
    if loseIn is not None: c.q[loseIn]=random.randbytes(16)
    seen=[]
    def slow(c,rec):
        assert rec==c.sp and rec%16==0 and rec+0x530<=SP
        q=c.rb(rec+0x120,512); assert q==b"".join(Q),"record is not the thread's own registers"
        v=c.rb(rec+0x330,512); seen.append([i for i in range(32) if v[16*i:16*i+16]!=q[16*i:16*i+16]])
        c.wb(rec+8*4,struct.pack("<Q",0xABCD)); c.wb(rec+0x120+16*5,b"L"*16); c.wb(rec+0x100,struct.pack("<Q",PC+4))  # loads into x4 and q5
    k,pc=run(c,pc,0,slow)   # run() returns at any system call, so "br" also proves there is none on the way back
    assert k=="br" and pc==PC+4,(k,hex(pc))
    X[4]=0xABCD; Q[5]=b"L"*16; X[18]=c.x[18]
    assert c.sp==SP and c.sysr["nzcv"]&0xF0000000==PS; assert c.x==X,[i for i in range(31) if c.x[i]!=X[i]]; assert c.q==Q,"vector register not restored"
    assert (c.sysr["fpsr"],c.sysr["fpcr"])==FP
    assert seen==[[loseIn] if loseIn is not None else []],seen
# RL-NX (Stage174): in the copy hbloader loaded, every exception goes on to the running copy's start, with type and block as they came
for typ in (0x100,0x101,0x102,0x106):
    c=Cpu(); [c.wb(v,bytes(24)) for v in DATA.values()]; c.wb(DATA["g_rlPagesEntry"],struct.pack("<Q",0x7_1120_0000)); c.wb(DATA["g_rlFmBase"],struct.pack("<Q",WIN))
    c.x=[random.getrandbits(64) for _ in range(31)]; c.x[0]=typ; c.x[1]=INFO; c.sp=0xA000; was=c.x[:]; mem=dict(c.mem)
    assert run(c,ENTRY,0,None)==("br",0x7_1120_0000) and c.x[:2]==was[:2] and c.x[9:]==was[9:] and c.sp==0xA000 and c.mem==mem
for s in range(20): trial(None,s)
for i in range(32): trial(i,100+i)
print("fault path: 20 clean round trips exact, 32 losses in the system call repaired and reported, no system call on the way back: ok")
