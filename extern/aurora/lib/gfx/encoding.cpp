#include "encoding.hpp"

#include "frame.hpp"

#include "clear.hpp"
#include "pipeline_cache.hpp"
#include "readback/gpu.hpp"
#include "resource_cache.hpp" // RL-NX: match GX texture bind-group lookup.
#include "tex_copy_conv.hpp"
#include "tex_palette_conv.hpp"
#include "../gx/gx.hpp"
#include "../gx/pipeline.hpp"
#ifdef AURORA_ENABLE_RMLUI
#include "../rmlui/pipeline.hpp"
#endif
#include "../webgpu/gpu.hpp"
#include "../webgpu/gpu_prof.hpp"

#include <algorithm>
#include <array>
#include <cstdint>
#include <cstring>
#ifdef AURORA_GFX_DEKO3D
#include "direct.h" // RL-NX: record GX passes directly into the deko3d encoder.
#include <cstdlib>
#endif
#include <string>
#include <utility>
#include <vector>

#include <tracy/Tracy.hpp>

namespace aurora::gfx {
using namespace detail;
using webgpu::g_device;
using webgpu::g_queue;

namespace {
constexpr Module Log{"aurora::gfx"};
WGPURenderPipeline g_currentPipeline = nullptr;

void apply_viewport(const wgpu::RenderPassEncoder& pass, const Viewport& vp) {
  // The depth range is applied in the vertex shader (depth_range uniform).
  pass.SetViewport(vp.left, vp.top, vp.width, vp.height, 0.f, 1.f);
}

// RL-NX: Clip WebGPU and native scissors against the same scene attachment.
std::array<uint32_t, 4> clipped_scissor(const ClipRect& sc, const wgpu::Extent3D& size) {
  const auto x = std::clamp(static_cast<uint32_t>(sc.x), 0u, size.width);
  const auto y = std::clamp(static_cast<uint32_t>(sc.y), 0u, size.height);
  const auto w = std::clamp(static_cast<uint32_t>(sc.width), 0u, size.width - x);
  const auto h = std::clamp(static_cast<uint32_t>(sc.height), 0u, size.height - y);
  return {x, y, w, h};
}

// RL-NX: Keep the wrapped path on the shared scissor calculation.
void apply_scissor(const wgpu::RenderPassEncoder& pass, const ClipRect& sc, const wgpu::Extent3D& size) {
  const auto [x, y, w, h] = clipped_scissor(sc, size);
  pass.SetScissorRect(x, y, w, h);
}

DrawContext make_draw_context(const RenderPass& passInfo) {
  auto& res = resources();
  return {
      .device = g_device,
      .queue = g_queue,
      .vertexBuffer = res.vertexBuffer,
      .indexBuffer = res.indexBuffer,
      .uniformBuffer = res.uniformBuffer,
      .storageBuffer = res.storageBuffer,
      .layout = passInfo.target_layout(),
  };
}

void render_custom_draw(const CustomDrawCommand& draw, const wgpu::RenderPassEncoder& pass,
                        const RenderPass& passInfo) {
  const auto drawType = find_runtime_draw_type(draw.type);
  if (!drawType) {
    // Unregistered between record and replay; the command is a no-op.
    return;
  }

  const auto context = make_draw_context(passInfo);
  drawType->draw(context, pass, draw.payload.data(), draw.payloadSize, drawType->userdata);
}

void execute_encoder_task(wgpu::CommandEncoder& cmd, FramePacket& frame, const EncoderTask& task) {
  const auto taskType = find_runtime_encoder_task_type(task.type);
  if (!taskType) {
    // Unregistered between record and encode; the task is a no-op.
    return;
  }

  auto& res = resources();
  const EncoderTaskContext context{
      .device = g_device,
      .queue = g_queue,
      .vertexBuffer = res.vertexBuffer,
      .indexBuffer = res.indexBuffer,
      .uniformBuffer = res.uniformBuffer,
      .storageBuffer = res.storageBuffer,
  };
  taskType->callback(context, cmd, task.payload.data(), task.payloadSize, taskType->userdata);
  if (taskType->afterSubmit != nullptr) {
    const auto payload = task.payload;
    const auto payloadSize = task.payloadSize;
    const auto callback = taskType->afterSubmit;
    const auto userdata = taskType->userdata;
    frame.afterSubmitCallbacks.emplace_back([payload, payloadSize, callback, userdata] {
      const EncoderTaskCompletionContext completionContext{
          .device = g_device,
          .queue = g_queue,
      };
      callback(completionContext, payload.data(), payloadSize, userdata);
    });
  }
}

void render_pass(const wgpu::RenderPassEncoder& pass, FramePacket& frame, RenderPass& passInfo) {
  ZoneScoped;
  g_currentPipeline = nullptr;
#ifdef AURORA_GFX_DEBUG_GROUPS
  std::vector<std::string> lastDebugGroupStack;
#endif
  Viewport currentViewport{};
  ClipRect currentScissor{};
  bool hasViewport = false;
  bool hasScissor = false;

  // Bind bind group for the whole pass
  pass.SetBindGroup(0, resources().staticBindGroup);
  pass.SetBindGroup(2, gx::g_emptyTextureBindGroup);

  for (auto& cmd : passInfo.commands) {
#ifdef AURORA_GFX_DEBUG_GROUPS
    {
      size_t firstDiff = lastDebugGroupStack.size();
      for (size_t i = 0; i < lastDebugGroupStack.size(); ++i) {
        if (i >= cmd.debugGroupStack.size() || cmd.debugGroupStack[i] != lastDebugGroupStack[i]) {
          firstDiff = i;
          break;
        }
      }
      for (size_t i = firstDiff; i < lastDebugGroupStack.size(); ++i) {
        pass.PopDebugGroup();
      }
      for (size_t i = firstDiff; i < cmd.debugGroupStack.size(); ++i) {
        pass.PushDebugGroup(cmd.debugGroupStack[i].c_str());
      }
      lastDebugGroupStack = cmd.debugGroupStack;
    }
#endif
    switch (cmd.type) {
    case CommandType::SetViewport: {
      const auto& vp = cmd.data.setViewport;
      apply_viewport(pass, vp);
      currentViewport = vp;
      hasViewport = true;
    } break;
    case CommandType::SetScissor: {
      const auto& sc = cmd.data.setScissor;
      apply_scissor(pass, sc, passInfo.colorAttachments[SceneColorAttachmentIndex].size);
      currentScissor = sc;
      hasScissor = true;
    } break;
    case CommandType::Draw: {
      auto& draw = cmd.data.draw;
      if (draw.encoder != nullptr) {
        draw.encoder(draw.payload.data(), pass, passInfo);
      }
    } break;
    case CommandType::CustomDraw: {
      render_custom_draw(cmd.data.customDraw, pass, passInfo);
      g_currentPipeline = nullptr;
      pass.SetBindGroup(0, resources().staticBindGroup);
      pass.SetBindGroup(2, gx::g_emptyTextureBindGroup);
      if (hasViewport) {
        apply_viewport(pass, currentViewport);
      }
      if (hasScissor) {
        apply_scissor(pass, currentScissor, passInfo.colorAttachments[SceneColorAttachmentIndex].size);
      }
    } break;
    case CommandType::DebugMarker: {
#if defined(AURORA_GFX_DEBUG_GROUPS)
      pass.InsertDebugMarker(wgpu::StringView(frame.debugMarkers[cmd.data.debugMarkerIndex]));
#endif
    } break;
    }
  }

#ifdef AURORA_GFX_DEBUG_GROUPS
  for (size_t i = 0; i < lastDebugGroupStack.size(); ++i) {
    pass.PopDebugGroup();
  }
#endif
}

// RL-NX: The direct recorder supports one stored color target, optional stored depth, GX draws and their EFB clears.
#ifdef AURORA_GFX_DEKO3D
bool render_native_gx(const wgpu::CommandEncoder& encoder, const wgpu::RenderPassDescriptor& desc,
                      FramePacket& frame, RenderPass& info, const char* label) {
  if (!aurora_direct_renderer() || desc.timestampWrites || !info.hasDraws || info.msaaSamples != 1 ||
      info.colorAttachmentCount != 1 || info.hasStencil) {
    return false;
  }
  // RL-NX: Retain state diagnostics emitted by the wrapped viewport/scissor setters.
  static const bool traceRasterState = std::getenv("R2_DRAW_LOG") || std::getenv("R2_CLEAR_LOG");
  if (traceRasterState) {
    return false;
  }
  const auto supported_load = [](wgpu::LoadOp load) {
    return load == wgpu::LoadOp::Clear || load == wgpu::LoadOp::Load;
  };
  const auto& color = desc.colorAttachments[0];
  const auto* depth = desc.depthStencilAttachment;
  if (!color.view || color.resolveTarget || color.storeOp != wgpu::StoreOp::Store ||
      !supported_load(color.loadOp) ||
      (depth && (!info.hasDepth || depth->depthStoreOp != wgpu::StoreOp::Store ||
                 !supported_load(depth->depthLoadOp)))) {
    return false;
  }
  // RL-NX: Check the entire pass before emitting any commands, so fallback keeps its original ordering.
  bool hasGxDraw = false; // RL-NX: Clear-only passes retain the wrapped path.
  for (const auto& command : info.commands) {
#ifdef AURORA_GFX_DEBUG_GROUPS
    if (!command.debugGroupStack.empty() || command.type == CommandType::DebugMarker) {
      return false;
    }
#endif
    if (command.type == CommandType::CustomDraw) {
      return false;
    }
    if (command.type == CommandType::Draw) {
      const auto& draw = command.data.draw;
      if (is_gx_draw(draw)) {
        hasGxDraw = true;
      } else if (!is_clear_draw(draw)) { // RL-NX: Reject unrecognized draw types before recording.
        return false;
      }
    }
  }
  if (!hasGxDraw) {
    return false;
  }
  const auto& res = resources();
  kd::direct::begin_pass(encoder.Get(), {
      .color = color.view.Get(),
      .depth = depth ? depth->view.Get() : nullptr,
      .clearColor = color.loadOp == wgpu::LoadOp::Clear,
      .clearValue = {float(color.clearValue.r), float(color.clearValue.g),
                     float(color.clearValue.b), float(color.clearValue.a)},
      .clearDepth = depth && depth->depthLoadOp == wgpu::LoadOp::Clear,
      .depthClearValue = depth ? depth->depthClearValue : 1.f,
      .label = label,
  }, {
      .staticGroup = res.staticBindGroup.Get(),
      .sceneTransientGroup = res.sceneTransientGroup.Get(), // RL-NX (Stage94): binding 0:2 for transient scene draws.
      .uniformGroup = res.uniformBindGroup.Get(),
      .sceneConstantGroup = res.sceneConstantGroup.Get(), // RL-NX:
      .emptyTextures = gx::g_emptyTextureBindGroup.Get(),
      .indexBuffer = res.indexBuffer.Get(),
      .directTexSets = frame.directTexSets.table(),
      .directTexSetCount = static_cast<uint32_t>(frame.directTexSets.size()),
  });
  const auto& size = info.colorAttachments[SceneColorAttachmentIndex].size;
  // RL-NX (Stage165): 1-entry PipelineRef MRU avoids get_pipeline_raw() on consecutive same-pipeline draws.
  PipelineRef lastPipeRef = 0;
  const CompiledPipeline* lastPipePtr = nullptr;
  for (auto& command : info.commands) {
    switch (command.type) {
    case CommandType::SetViewport: {
      const auto& vp = command.data.setViewport;
      kd::direct::set_viewport(vp.left, vp.top, vp.width, vp.height, 0.f, 1.f);
    } break;
    case CommandType::SetScissor: {
      const auto [x, y, w, h] = clipped_scissor(command.data.setScissor, size);
      kd::direct::set_scissor(x, y, w, h);
    } break;
    case CommandType::Draw: {
      if (is_clear_draw(command.data.draw)) {
        // RL-NX (Stage124): Mirror clear::render with zero-refcount get_pipeline_raw.
        const auto& data = clear_draw_payload(command.data.draw);
        if (const CompiledPipeline* pipeline = get_pipeline_raw(data.pipeline)) {
          AURORA_ASSERT(!pipeline->prepass, "Clear pipeline cannot have a prepass");
          kd::direct::clear_draw({
              .pipeline = pipeline->main.Get(),
              .color = {float(data.color.r), float(data.color.g), float(data.color.b), float(data.color.a)},
              .viewport = {0.f, 0.f, float(size.width), float(size.height), data.depth, data.depth},
              .scissor = {uint32_t(data.rect.x), uint32_t(data.rect.y),
                          uint32_t(data.rect.width), uint32_t(data.rect.height)},
          });
        }
        break;
      }
      // RL-NX (Stage124/165): Zero-copy gx::DrawData reference (eliminates 144B per-draw copy) + 1-entry PipelineRef MRU.
      const bool scene = is_scene_draw(command.data.draw);
      gx::DrawData sceneCompatStorage;
      const gx::DrawData& data = scene
          ? (sceneCompatStorage = gx::scene_draw_compatibility(scene_draw_payload(command.data.draw)))
          : gx_draw_payload(command.data.draw);
      const CompiledPipeline* pipePtr = nullptr;
      if (scene) [[unlikely]] {
        pipePtr = &scene_draw_payload(command.data.draw).preparedPipeline;
      } else {
        if (data.pipeline == lastPipeRef && lastPipePtr != nullptr) [[likely]] {
          pipePtr = lastPipePtr;
        } else {
          pipePtr = get_pipeline_raw(data.pipeline);
          if (!pipePtr) {
            std::atomic_ref{detail::resources().stats.skippedDraws}.fetch_add(1, std::memory_order_relaxed);
            break;
          }
          lastPipeRef = data.pipeline;
          lastPipePtr = pipePtr;
        }
      }
      const uint32_t directTexId = scene ? 0u : data.bindGroups.directTexSetId;
      const WGPUBindGroup texRaw = scene ? scene_draw_payload(command.data.draw).textureGroup.Get() :
          (directTexId == 0 && data.bindGroups.textureBindGroup) ? find_bind_group_raw(data.bindGroups.textureBindGroup) : nullptr;
      kd::direct::GxDraw native{
          .main = pipePtr->main.Get(),
          .prepass = pipePtr->prepass.Get(),
          .textures = texRaw,
          .directTexSetId = directTexId,
          .bindTextures = scene || (directTexId != 0) || bool(data.bindGroups.textureBindGroup), // RL-NX: Null may still replace group 2.
          .uniformOffset = data.uniformRange.offset,
          .materialOffset = data.uniformRange.material,
          // RL-NX (Stage90): Null geometry on a scene draw binds the pass's default frame ring.
          .storageOverride = (scene && scene_draw_payload(command.data.draw).geometry) ? scene_draw_payload(command.data.draw).geometry->storage_group().Get() : nullptr,
          .indexOverride = (scene && scene_draw_payload(command.data.draw).geometry) ? scene_draw_payload(command.data.draw).geometry->index_buffer().Get() : nullptr,
          .sceneConstants = scene,
          .constantOffsets = scene ? scene_draw_payload(command.data.draw).constantOffsets : std::array<uint32_t,5>{},
          .indexOffset = data.idxRange.offset,
          .immediates = &data.immediateData,
          .immediateBytes = sizeof(data.immediateData),
          .vtxCount = data.vtxCount,
          .indexCount = data.indexCount,
          .instanceCount = data.instanceCount,
          .blendConstant = data.dstAlpha != UINT32_MAX,
          .blendAlpha = data.dstAlpha == UINT32_MAX ? 0.f : data.dstAlpha / 255.f,
      };
      if (!kd::direct::gx_draw(native) || !data.immediateData.tileRecords || scene) break;
      // RL-NX (Stage173): the tile draw's other textures
      for (uint32_t k = 0; k < data.vertRange.size; ++k) {
        const auto& part = frame.drawParts[data.vertRange.offset + k];
        if (part.texSet && !native.prepass) {
          kd::direct::gx_part(part.texSet, part.first, part.count);
          continue;
        }
        native.directTexSetId = part.texSet;
        native.textures = part.texSet ? nullptr : find_bind_group_raw(part.bindGroup);
        native.bindTextures = true;
        native.indexOffset = data.idxRange.offset + part.first * 2u;
        native.indexCount = part.count;
        native.blendConstant = false;
        kd::direct::gx_draw(native);
      }
    } break;
    case CommandType::DebugMarker:
    case CommandType::CustomDraw:
      break; // RL-NX: Custom draws and enabled markers were rejected before begin_pass.
    }
  }
  kd::direct::end_pass();
  return true;
}
#endif

thread_local const FramePacket* g_fallbackEncodingFrame = nullptr;

void render(wgpu::CommandEncoder& cmd, FramePacket& frame, RenderPass& passInfo, uint32_t passIndex) {
  ZoneScoped;
  if (!passInfo.sealed) {
    return;
  }

  for (const auto& conv : passInfo.paletteConvs) {
    tex_palette_conv::run(cmd, conv);
  }
  if (passInfo.discardable) {
    // This pass has no effect and can be safely discarded (e.g. an empty EFB segment between two back-to-back pass
    // breaks, or an unresolved offscreen pass).
    return;
  }

  std::array<wgpu::RenderPassColorAttachment, MaxColorAttachments> attachments{};
  for (uint32_t i = 0; i < passInfo.colorAttachmentCount; ++i) {
    const auto& source = passInfo.colorAttachments[i];
    attachments[i] = {
        .view = source.view,
        .resolveTarget = source.resolveView,
        .loadOp = source.loadOp != wgpu::LoadOp::Undefined ? source.loadOp
                                                           : (source.clear ? wgpu::LoadOp::Clear : wgpu::LoadOp::Load),
        .storeOp = source.storeOp,
        .clearValue =
            {
                .r = source.clearValue.x(),
                .g = source.clearValue.y(),
                .b = source.clearValue.z(),
                .a = source.clearValue.w(),
            },
    };
  }
  wgpu::RenderPassDepthStencilAttachment depthStencilAttachment{};
  const wgpu::RenderPassDepthStencilAttachment* depthStencilAttachmentPtr = nullptr;
  if (passInfo.depthStencilView) {
    depthStencilAttachment = {
        .view = passInfo.depthStencilView,
        .depthLoadOp = passInfo.hasDepth ? (passInfo.depthLoadOp != wgpu::LoadOp::Undefined
                                                ? passInfo.depthLoadOp
                                                : (passInfo.clearDepth ? wgpu::LoadOp::Clear : wgpu::LoadOp::Load))
                                         : wgpu::LoadOp::Undefined,
        .depthStoreOp = passInfo.hasDepth ? passInfo.depthStoreOp : wgpu::StoreOp::Undefined,
        .depthClearValue = passInfo.clearDepthValue,
        .stencilLoadOp = passInfo.hasStencil ? passInfo.stencilLoadOp : wgpu::LoadOp::Undefined,
        .stencilStoreOp = passInfo.hasStencil ? passInfo.stencilStoreOp : wgpu::StoreOp::Undefined,
        .stencilClearValue = passInfo.stencilClearValue,
    };
    depthStencilAttachmentPtr = &depthStencilAttachment;
  }
  const auto label = passInfo.label.empty() ? fmt::format("Render pass {}", passIndex)
                                            : fmt::format("{} {}", passInfo.label, passIndex);
  const wgpu::RenderPassDescriptor renderPassDescriptor{
      .label = label.c_str(),
      .colorAttachmentCount = passInfo.colorAttachmentCount,
      .colorAttachments = attachments.data(),
      .depthStencilAttachment = depthStencilAttachmentPtr,
      .timestampWrites = webgpu::gpu_prof::pass_writes(label),
  };

  // RL-NX: Preserve shared post-pass EFB copies, snapshots and XFB operations.
#ifdef AURORA_GFX_DEKO3D
  if (!render_native_gx(cmd, renderPassDescriptor, frame, passInfo, label.c_str()))
#endif
  {
    g_fallbackEncodingFrame = &frame;
    auto pass = cmd.BeginRenderPass(&renderPassDescriptor);
    render_pass(pass, frame, passInfo);
    pass.End();
    g_fallbackEncodingFrame = nullptr;
  }

  if (passInfo.resolveTarget) {
    const auto& dstRect = passInfo.resolveDstRect;
    const bool partial = dstRect.width > 0 && dstRect.height > 0;
    const auto dstWidth = partial ? static_cast<uint32_t>(dstRect.width) : passInfo.resolveTarget->size.width;
    const auto dstHeight = partial ? static_cast<uint32_t>(dstRect.height) : passInfo.resolveTarget->size.height;
    const bool needsConversion = tex_copy_conv::needs_conversion(passInfo.resolveFormat);
    const bool needsScaling = dstWidth != static_cast<uint32_t>(passInfo.resolveRect.width) ||
                              dstHeight != static_cast<uint32_t>(passInfo.resolveRect.height);
    const bool isDepth = gx::is_depth_format(passInfo.resolveFormat);
    wgpu::TextureView depthView = passInfo.copySourceDepthView;
    if (isDepth && passInfo.msaaSamples > 1) {
      // (sample 0 of each pixel first, as Dolphin's depth copies with MSAA)
      const auto& efbSize = passInfo.colorAttachments[SceneColorAttachmentIndex].size;
      depthView = tex_copy_conv::resolve_depth_ms(cmd, passInfo.copySourceDepthView, efbSize.width, efbSize.height);
      if (!depthView) {
        Log.fatal("Depth tex copies from multisampled EFB targets are not supported");
      }
    }
    const tex_copy_conv::ConvRequest convReq{
        .fmt = passInfo.resolveFormat,
        .srcFmt = passInfo.resolveSourceFormat,
        .srcView = isDepth ? depthView : passInfo.copySourceView,
        .uniformRange = passInfo.resolveUniformRange,
        .dst = passInfo.resolveTarget,
        .sampleFilter = needsScaling ? tex_copy_conv::SampleFilter::Linear : tex_copy_conv::SampleFilter::Nearest,
        .dstRect = dstRect,
    };
    const bool needsOpaqueAlpha = !isDepth && !gx::efb_has_alpha(convReq.srcFmt);
    const bool sameFormat =
        passInfo.resolveTarget->format == passInfo.colorAttachments[SceneColorAttachmentIndex].format;
    if (needsConversion) {
      tex_copy_conv::run(cmd, convReq);
    } else if (needsScaling || needsOpaqueAlpha || !sameFormat) {
      tex_copy_conv::blit(cmd, convReq);
    } else {
      const webgpu::gpu_prof::Zone zone{cmd, "EFB copy"};
      const wgpu::TexelCopyTextureInfo src{
          .texture = passInfo.copySourceTexture,
          .origin =
              wgpu::Origin3D{
                  .x = static_cast<uint32_t>(passInfo.resolveRect.x),
                  .y = static_cast<uint32_t>(passInfo.resolveRect.y),
              },
      };
      const wgpu::TexelCopyTextureInfo dst{
          .texture = passInfo.resolveTarget->texture,
          .origin =
              wgpu::Origin3D{
                  .x = partial ? static_cast<uint32_t>(dstRect.x) : 0,
                  .y = partial ? static_cast<uint32_t>(dstRect.y) : 0,
              },
      };
      const wgpu::Extent3D size{
          .width = static_cast<uint32_t>(passInfo.resolveRect.width),
          .height = static_cast<uint32_t>(passInfo.resolveRect.height),
          .depthOrArrayLayers = 1,
      };
      cmd.CopyTextureToTexture(&src, &dst, &size);
    }
  }

  if (passInfo.snapshotColorDst) {
    const webgpu::gpu_prof::Zone zone{cmd, "Pass snapshot"};
    const wgpu::TexelCopyTextureInfo src{
        .texture = passInfo.copySourceTexture,
    };
    const wgpu::TexelCopyTextureInfo dst{
        .texture = passInfo.snapshotColorDst,
    };
    const wgpu::Extent3D size{
        .width = passInfo.colorAttachments[SceneColorAttachmentIndex].size.width,
        .height = passInfo.colorAttachments[SceneColorAttachmentIndex].size.height,
        .depthOrArrayLayers = 1,
    };
    cmd.CopyTextureToTexture(&src, &dst, &size);
  }
  if (passInfo.snapshotDepthDst) {
    tex_copy_conv::snapshot_depth(cmd, passInfo.copySourceDepthView, passInfo.msaaSamples, passInfo.snapshotDepthDst);
  }
  if (passInfo.snapshotNormalDst) {
    const webgpu::gpu_prof::Zone zone{cmd, "Normal snapshot"};
    const wgpu::TexelCopyTextureInfo src{
        .texture = passInfo.copySourceNormalTexture,
    };
    const wgpu::TexelCopyTextureInfo dst{
        .texture = passInfo.snapshotNormalDst,
    };
    const wgpu::Extent3D size{
        .width = passInfo.colorAttachments[SceneColorAttachmentIndex].size.width,
        .height = passInfo.colorAttachments[SceneColorAttachmentIndex].size.height,
        .depthOrArrayLayers = 1,
    };
    cmd.CopyTextureToTexture(&src, &dst, &size);
  }
  if (passInfo.xfbDst) {
    const webgpu::gpu_prof::Zone zone{cmd, "XFB copy"};
    const wgpu::TexelCopyTextureInfo src{
        .texture = passInfo.copySourceTexture,
        .origin =
            wgpu::Origin3D{
                .x = static_cast<uint32_t>(passInfo.xfbRect.x),
                .y = static_cast<uint32_t>(passInfo.xfbRect.y),
            },
    };
    const wgpu::TexelCopyTextureInfo dst{
        .texture = passInfo.xfbDst,
        .origin = wgpu::Origin3D{.x = 0, .y = passInfo.xfbDstY},
    };
    const wgpu::Extent3D size{
        .width = static_cast<uint32_t>(passInfo.xfbRect.width),
        .height = static_cast<uint32_t>(passInfo.xfbRect.height),
        .depthOrArrayLayers = 1,
    };
    cmd.CopyTextureToTexture(&src, &dst, &size);
  }
}

constexpr uint64_t VertexStagingOffset = 0;
constexpr uint64_t UniformStagingOffset = VertexStagingOffset + VertexBufferSize;
constexpr uint64_t IndexStagingOffset = UniformStagingOffset + UniformBufferSize;
constexpr uint64_t StorageStagingOffset = IndexStagingOffset + IndexBufferSize;
constexpr uint64_t TextureUploadStagingOffset = StorageStagingOffset + StorageBufferSize;

constexpr uint32_t align_down_copy_offset(uint32_t value) noexcept { return value & ~3u; }

void copy_staging_buffer_range(wgpu::CommandEncoder& cmd, const FramePacket& frame, uint32_t& copied,
                               uint32_t highWater, uint64_t stagingOffset, const wgpu::Buffer& dst) {
  if (highWater <= copied) {
    return;
  }
  const uint32_t copyStart = align_down_copy_offset(copied);
  const uint32_t copyEnd = AURORA_ALIGN(highWater, 4);
  cmd.CopyBufferToBuffer(staging_buffer(frame.stagingBuffer), stagingOffset + copyStart, dst, copyStart,
                         copyEnd - copyStart);
  copied = highWater;
}

bool needs_staging_copy(const FramePacket& frame, const FrameOp& op) {
  const auto& highWater = op.highWater;
  if (highWater.verts > frame.copied.verts || highWater.uniforms > frame.copied.uniforms ||
      highWater.indices > frame.copied.indices || highWater.storage > frame.copied.storage) {
    return true;
  }
  if constexpr (UseTextureBuffer) {
    return op.textureUploads.size() > frame.copied.textureUploadCount;
  }
  return false;
}

void copy_staging_to_high_water(wgpu::CommandEncoder& cmd, FramePacket& frame, const FrameOp& op) {
  if (!needs_staging_copy(frame, op)) {
    return;
  }
  const webgpu::gpu_prof::Zone zone{cmd, "Staging copies"};
  const auto& highWater = op.highWater;
  auto& res = resources();
  copy_staging_buffer_range(cmd, frame, frame.copied.verts, highWater.verts, VertexStagingOffset, res.vertexBuffer);
  copy_staging_buffer_range(cmd, frame, frame.copied.uniforms, highWater.uniforms, UniformStagingOffset,
                            res.uniformBuffer);
  copy_staging_buffer_range(cmd, frame, frame.copied.indices, highWater.indices, IndexStagingOffset, res.indexBuffer);
  copy_staging_buffer_range(cmd, frame, frame.copied.storage, highWater.storage, StorageStagingOffset,
                            res.storageBuffer);

  if constexpr (UseTextureBuffer) {
    for (size_t i = frame.copied.textureUploadCount; i < op.textureUploads.size(); ++i) {
      const auto& item = *op.textureUploads[i];
      const wgpu::TexelCopyBufferInfo buf{
          .layout =
              wgpu::TexelCopyBufferLayout{
                  .offset = item.buffer ? item.layout.offset : item.layout.offset + TextureUploadStagingOffset,
                  .bytesPerRow = AURORA_ALIGN(item.layout.bytesPerRow, 256),
                  .rowsPerImage = item.layout.rowsPerImage,
              },
          .buffer = item.buffer ? item.buffer : staging_buffer(frame.stagingBuffer),
      };
      cmd.CopyBufferToTexture(&buf, &item.tex, &item.size);
    }
    frame.copied.textureUpload = highWater.textureUpload;
    frame.copied.textureUploadCount = op.textureUploads.size();
  }
}
} // namespace

// RL-NX (Stage173): a tile draw's further parts (WebGPU path), while its frame is being encoded
TilePart tile_part(uint32_t i) noexcept {
  if (!g_fallbackEncodingFrame || i >= g_fallbackEncodingFrame->drawParts.size()) return {};
  const auto& p = g_fallbackEncodingFrame->drawParts[i];
  return {p.bindGroup, p.texSet, p.first, p.count};
}

#ifdef AURORA_GFX_DEKO3D
const ::kd::direct::DirectTexSet* fallback_direct_tex_set(uint32_t id) noexcept {
  if (!g_fallbackEncodingFrame || id == 0 || id > g_fallbackEncodingFrame->directTexSets.size()) return nullptr;
  return &g_fallbackEncodingFrame->directTexSets[id - 1];
}
#endif

namespace detail {
void encode_op(wgpu::CommandEncoder& cmd, FramePacket& frame, const FrameOp& op) {
  copy_staging_to_high_water(cmd, frame, op);
  switch (op.type) {
  case FrameOpType::RenderPass:
    if (op.renderPass != nullptr) {
      render(cmd, frame, *op.renderPass, op.index);
    }
    break;
  case FrameOpType::TextureCopy:
    if (op.textureCopy != nullptr) {
      const webgpu::gpu_prof::Zone zone{cmd, "Texture copy"};
      cmd.CopyTextureToTexture(&op.textureCopy->src, &op.textureCopy->dst, &op.textureCopy->size);
    }
    break;
  case FrameOpType::EncoderTask:
    if (op.encoderTask != nullptr) {
      execute_encoder_task(cmd, frame, *op.encoderTask);
    }
    break;
  case FrameOpType::Readback:
    if (op.readbackTask != nullptr) {
      readback::gpu::encode_job(cmd, frame, op.readbackTask->job);
    }
    break;
  case FrameOpType::Resample:
    if (op.resampleTask != nullptr) {
      const auto& [source, destination, uniformRange] = *op.resampleTask;
      webgpu::resample(cmd, source, destination, resources().uniformBuffer, uniformRange.offset);
    }
    break;
  }
}
} // namespace detail

void bind_pipeline(const wgpu::RenderPipeline& pipeline, const wgpu::RenderPassEncoder& pass) {
  if (pipeline.Get() == g_currentPipeline) {
    return;
  }
  pass.SetPipeline(pipeline);
  g_currentPipeline = pipeline.Get();
}

bool bind_pipeline(PipelineRef ref, const wgpu::RenderPassEncoder& pass) {
  CompiledPipeline pipeline;
  if (!get_pipeline(ref, pipeline)) {
    return false;
  }
  AURORA_ASSERT(!pipeline.prepass, "Prepass pipelines require individual binding");
  bind_pipeline(pipeline.main, pass);
  return true;
}
} // namespace aurora::gfx
