#include "dolphin/gx/GXAurora.h"

#include <algorithm>
#include <limits>

#include "__gx.h"
#include "gx.hpp"
#include "../../window.hpp"

#include "../../gfx/readback/readback.hpp"
#include "../../gx/fifo.hpp"
#include "../../gx/readback.hpp"
#include "../../gx/uber.hpp"

namespace direct=aurora::gx::native; // RL-NX: Stage71 complete semantic API, existing owner only.
static void GXWriteString(const char* label) {
  auto length = strlen(label);

  if (length > std::numeric_limits<u16>::max()) {
    Log.warn("Debug marker size over u16 max, truncating");
    length = std::numeric_limits<u16>::max();
  }

  GX_WRITE_U16(length);
  GX_WRITE_DATA(label, length);
}

void GXPushDebugGroup(const char* label) {
  if(direct::active())direct::synchronize(); // RL-NX: Stage71 owner/producer handoff.

  if(direct::active()){direct::debug(0,label,std::min<size_t>(strlen(label),65535));return;} // RL-NX: Stage71.

  GX_WRITE_AURORA(GX_AURORA_DEBUG_GROUP_PUSH);
  GXWriteString(label);
}

void GXPopDebugGroup() {
  if(direct::active())direct::synchronize(); // RL-NX: Stage71 owner/producer handoff.

  if(direct::active()){direct::debug(1,nullptr,0);return;} // RL-NX: Stage71.
 GX_WRITE_AURORA(GX_AURORA_DEBUG_GROUP_POP); }

void GXInsertDebugMarker(const char* label) {
  if(direct::active())direct::synchronize(); // RL-NX: Stage71 owner/producer handoff.

  if(direct::active()){direct::debug(2,label,std::min<size_t>(strlen(label),65535));return;} // RL-NX: Stage71.

  GX_WRITE_AURORA(GX_AURORA_DEBUG_MARKER_INSERT);
  GXWriteString(label);
}

void AuroraSetViewportPolicy(AuroraViewportPolicy policy) { aurora::gx::set_viewport_policy(policy); }

// These change state the FIFO processor reads: commands already sent are processed first
// (with a worker thread, it may still be busy with them).
void AuroraSetDisplayAspect(float aspect) {
  if(direct::active())direct::synchronize(); // RL-NX: Stage71 owner/producer handoff.

  aurora::gx::fifo::drain();
  aurora::window::set_frame_buffer_display_aspect(aspect);
}

void AuroraSetLetterboxFill(bool fill) {
  if(direct::active())direct::synchronize(); // RL-NX: Stage71 owner/producer handoff.

  aurora::gx::fifo::drain();
  g_gxState.letterboxFill = fill;
}

void AuroraSetForcedAnisotropy(uint16_t level) {
  if(direct::active())direct::synchronize(); // RL-NX: Stage71 owner/producer handoff.

  aurora::gx::fifo::drain();
  aurora::gfx::g_forcedAnisotropy.store(std::clamp<uint16_t>(level, 1, 16), std::memory_order_relaxed);
}

void AuroraSetUberShaders(int mode) {
  if(direct::active())direct::synchronize(); // RL-NX: Stage71 owner/producer handoff.

  aurora::gx::fifo::drain();
#ifdef AURORA_GFX_DEKO3D
  // RL-NX (Stage97): Keep ubershaders off on Switch Deko3D unless R2_UBER explicitly overrides.
  if (!std::getenv("R2_UBER")) mode = 0;
#endif
  aurora::gx::g_uberMode = mode <= 0   ? aurora::gx::UberMode::Off
                           : mode == 1 ? aurora::gx::UberMode::Hybrid
                                       : aurora::gx::UberMode::Exclusive;
  aurora::gx::g_gxState.dirty |= aurora::gx::DirtyPipeline; // the next draw resolves its uber pipeline
}

void AuroraSetHudAnchoring(bool anchor) {
  if(direct::active())direct::synchronize(); // RL-NX: Stage71 owner/producer handoff.

  aurora::gx::fifo::drain();
  g_gxState.hudAnchoring = anchor;
}

void AuroraSetWidenedAspects(const float* aspects, u32 count) {
  if(direct::active())direct::synchronize(); // RL-NX: Stage71 owner/producer handoff.

  aurora::gx::fifo::drain();
  count = std::min<u32>(count, static_cast<u32>(g_gxState.widenedAspects.size()));
  for (u32 i = 0; i < count; ++i) {
    g_gxState.widenedAspects[i] = aspects[i];
  }
  g_gxState.widenedAspectCount = count;
}

void AuroraGetRenderSize(u32* width, u32* height) {
  const auto windowSize = aurora::window::get_window_size();
  if (width != nullptr) {
    *width = windowSize.fb_width;
  }
  if (height != nullptr) {
    *height = windowSize.fb_height;
  }
}

void AuroraGXSync() {
  GXFlush();
  aurora::gx::fifo::drain();
}

void AuroraSetDrawsBlocking(bool blocking) {
  if(direct::active())direct::synchronize(); // RL-NX: Stage71 owner/producer handoff.

  if(direct::active()){direct::draws_blocking(blocking);return;} // RL-NX: Stage71.

  GX_WRITE_AURORA(GX_AURORA_SET_DRAWS_BLOCKING);
  GX_WRITE_U8(blocking);
}

void GXSetViewportRender(f32 left, f32 top, f32 wd, f32 ht, f32 nearz, f32 farz) {
  if(direct::active())direct::synchronize(); // RL-NX: Stage71 owner/producer handoff.

  if(direct::active()){direct::viewport(left,top,wd,ht,nearz,farz);return;} // RL-NX: Stage71.

  GX_WRITE_AURORA(GX_AURORA_LOAD_VIEWPORT_RENDER);
  GX_WRITE_F32(left);
  GX_WRITE_F32(top);
  GX_WRITE_F32(wd);
  GX_WRITE_F32(ht);
  GX_WRITE_F32(nearz);
  GX_WRITE_F32(farz);
}

void GXSetScissorRender(u32 left, u32 top, u32 wd, u32 ht) {
  if(direct::active())direct::synchronize(); // RL-NX: Stage71 owner/producer handoff.

  if(direct::active()){direct::scissor(left,top,wd,ht);return;} // RL-NX: Stage71.

  GX_WRITE_AURORA(GX_AURORA_LOAD_SCISSOR_RENDER);
  GX_WRITE_U32(left);
  GX_WRITE_U32(top);
  GX_WRITE_U32(wd);
  GX_WRITE_U32(ht);
}

void GXSetProjectionFull(const void* mtx) {
  if(direct::active())direct::synchronize(); // RL-NX: Stage71 owner/producer handoff.

  if(direct::active()){direct::projection(static_cast<const float*>(mtx));return;} // RL-NX: Stage71.

  const f32* values = reinterpret_cast<const f32*>(mtx);
  GX_WRITE_AURORA(GX_AURORA_LOAD_PROJECTION_FULL);
  for (int i = 0; i < 16; ++i) {
    GX_WRITE_F32(values[i]);
  }
}

void GX2SetPolygonOffset(f32 mFrontOffset, f32 mFrontScale, f32 mBackOffset, f32 mBackScale, f32 mClamp) {
  if(direct::active())direct::synchronize(); // RL-NX: Stage71 owner/producer handoff.

  if(direct::active()){direct::polygon_offset(mFrontOffset,mFrontScale,mBackOffset,mBackScale,mClamp);return;} // RL-NX: Stage71.

  GX_WRITE_AURORA(GX2_SET_POLYGON_OFFSET);
  GX_WRITE_F32(mFrontOffset);
  GX_WRITE_F32(mFrontScale);
  GX_WRITE_F32(mBackOffset);
  GX_WRITE_F32(mBackScale);
  GX_WRITE_F32(mClamp);
}

void GXCreateFrameBuffer(u32 width, u32 height) {
  if(direct::active())direct::synchronize(); // RL-NX: Stage71 owner/producer handoff.

  if(direct::active()){direct::offscreen(width,height,true);return;} // RL-NX: Stage71.

  GX_WRITE_AURORA(GX_AURORA_BEGIN_OFFSCREEN);
  GX_WRITE_U32(width);
  GX_WRITE_U32(height);
  aurora::gx::fifo::publish();
}

void GXRestoreFrameBuffer() {
  if(direct::active())direct::synchronize(); // RL-NX: Stage71 owner/producer handoff.

  if(direct::active()){direct::offscreen(0,0,false);return;} // RL-NX: Stage71.

  GX_WRITE_AURORA(GX_AURORA_END_OFFSCREEN);
  aurora::gx::fifo::publish();
}

static void GXWriteClear(bool wholeTarget, GXBool color, GXBool alpha, GXBool depth, GXColor clearColor, u32 clearZ,
                         u32 left, u32 top, u32 width, u32 height) {
  if(direct::active())direct::synchronize(); // RL-NX: Stage71 owner/producer handoff.

  if(direct::active()){direct::clear((color?1:0)|(alpha?2:0)|(depth?4:0)|(wholeTarget?8:0),left,top,width,height,clearColor.r,clearColor.g,clearColor.b,clearColor.a,clearZ);return;} // RL-NX: Stage71.

  GX_WRITE_AURORA(GX_AURORA_CLEAR);
  GX_WRITE_U8((color ? 0x01 : 0) | (alpha ? 0x02 : 0) | (depth ? 0x04 : 0) | (wholeTarget ? 0x08 : 0));
  GX_WRITE_U32(left);
  GX_WRITE_U32(top);
  GX_WRITE_U32(width);
  GX_WRITE_U32(height);
  GX_WRITE_U8(clearColor.r);
  GX_WRITE_U8(clearColor.g);
  GX_WRITE_U8(clearColor.b);
  GX_WRITE_U8(clearColor.a);
  GX_WRITE_U32(clearZ);
}

void GXClear(GXBool color, GXBool alpha, GXBool depth, GXColor clearColor, u32 clearZ) {
  GXWriteClear(true, color, alpha, depth, clearColor, clearZ, 0, 0, 0, 0);
}

void GXClearSubrect(GXBool color, GXBool alpha, GXBool depth, GXColor clearColor, u32 clearZ, u32 left, u32 top,
                    u32 width, u32 height) {
  GXWriteClear(false, color, alpha, depth, clearColor, clearZ, left, top, width, height);
}

AuroraReadbackStream AuroraReadbackCreateStream() { return aurora::gfx::readback::create_stream(); }

void AuroraReadbackDestroyStream(AuroraReadbackStream stream) { aurora::gfx::readback::destroy_stream(stream); }

GXBool AuroraReadbackCapturePeeks(AuroraReadbackStream stream, const AuroraReadbackPeekRequest* requests, u32 count) {
  return aurora::gx::readback::capture_peeks(stream, requests, count, __gx->alphaRead);
}

GXBool AuroraReadbackCaptureCopies(AuroraReadbackStream stream, const AuroraReadbackCopySrc* srcs, u32 count) {
  return aurora::gx::readback::capture_copies(stream, srcs, count);
}

GXBool AuroraReadbackCaptureColor(AuroraReadbackStream stream, u64 key, u32* width, u32* height) {
  return aurora::gfx::readback::capture_color(stream, key, width, height) ? GX_TRUE : GX_FALSE;
}

GXBool AuroraReadbackGet(AuroraReadbackStream stream, AuroraReadbackDest* dests, u32 count) {
  return aurora::gx::readback::get(stream, dests, count);
}
