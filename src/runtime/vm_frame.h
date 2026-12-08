// RL-NX: Stage 16l. Match the register restore in the game's DSI epilogue.
#pragma once
namespace rt {
// RL-NX: Device SPRs and host continuation bookkeeping belong to the completed handler.
// The DSI frame saves GPRs, CR/LR/CTR/XER and the FP/GQR state, not the entire Ctx.
template<class Context> inline void restoreVmFrame(Context& c, const Context& saved) {
    for (int i=0;i<32;++i) { c.r[i]=saved.r[i]; c.f[i]=saved.f[i]; c.ps1[i]=saved.ps1[i]; }
    for (int i=0;i<8;++i) { c.cr[i]=saved.cr[i]; c.gqr[i]=saved.gqr[i]; }
    c.lr=saved.lr; c.ctr=saved.ctr;
    c.so=saved.so; c.ov=saved.ov; c.ca=saved.ca; c.xerBytes=saved.xerBytes;
    c.fpscr=saved.fpscr; c.msr=saved.msr;
    c.srr0=saved.curFn; c.srr1=saved.msr;
}
} // namespace rt
