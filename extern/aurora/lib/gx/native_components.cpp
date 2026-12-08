// RL-NX (Stage81): The write program is compiled once per layout/material, then reused per component version.
#include "native_components.hpp"
#include "shader_info.hpp"
#include <bit>
#include <cmath>
#include <cstring>

namespace aurora::gx::scene {
namespace {
bool uber_color_arg_normalized(GXTevColorArg arg, const std::array<bool, MaxTevRegs>& color,
                               const std::array<bool, MaxTevRegs>& alpha) noexcept {
  switch (arg) {
  case GX_CC_CPREV:
    return color[GX_TEVPREV];
  case GX_CC_APREV:
    return alpha[GX_TEVPREV];
  case GX_CC_C0:
    return color[GX_TEVREG0];
  case GX_CC_A0:
    return alpha[GX_TEVREG0];
  case GX_CC_C1:
    return color[GX_TEVREG1];
  case GX_CC_A1:
    return alpha[GX_TEVREG1];
  case GX_CC_C2:
    return color[GX_TEVREG2];
  case GX_CC_A2:
    return alpha[GX_TEVREG2];
  default:
    return true;
  }
}
bool uber_alpha_arg_normalized(GXTevAlphaArg arg, const std::array<bool, MaxTevRegs>& alpha) noexcept {
  switch (arg) {
  case GX_CA_APREV:
    return alpha[GX_TEVPREV];
  case GX_CA_A0:
    return alpha[GX_TEVREG0];
  case GX_CA_A1:
    return alpha[GX_TEVREG1];
  case GX_CA_A2:
    return alpha[GX_TEVREG2];
  default:
    return true;
  }
}
bool uber_stage_samples(const TevStage& stage) noexcept {
  if (stage.texMapId == GX_TEXMAP_NULL) {
    return false;
  }
  const auto& c = stage.colorPass;
  const auto& a = stage.alphaPass;
  return c.a == GX_CC_TEXC || c.a == GX_CC_TEXA || c.b == GX_CC_TEXC || c.b == GX_CC_TEXA || c.c == GX_CC_TEXC ||
         c.c == GX_CC_TEXA || c.d == GX_CC_TEXC || c.d == GX_CC_TEXA || a.a == GX_CA_TEXA || a.b == GX_CA_TEXA ||
         a.c == GX_CA_TEXA || a.d == GX_CA_TEXA;
}
u32 uber_tev_op(const TevOp& o) noexcept {
  return (static_cast<u32>(o.op) & 15) | (static_cast<u32>(o.bias) & 3) << 4 | (static_cast<u32>(o.scale) & 3) << 6 |
         static_cast<u32>(o.clamp) << 8 | (static_cast<u32>(o.outReg) & 3) << 9;
}
Light normalize_light_dir(Light light) {
  const double x = light.dir[0];
  const double y = light.dir[1];
  const double z = light.dir[2];
  const double len = std::sqrt(x * x + y * y + z * z);
  if (!std::isfinite(len)) {
    light.dir = {0.f, 0.f, 0.f};
  } else if (len > 0.0) {
    light.dir = {static_cast<float>(x / len), static_cast<float>(y / len), static_cast<float>(z / len)};
  }
  return light;
}
struct MaterialWords {u32 stages[16][4]{},tcgs[8][4]{},attrs[24]{},chans[4]{},indStages[4]{},counts[4]{},flags[4]{};};
MaterialWords material_words(const ShaderConfig& config,const ShaderInfo& info) {
  MaterialWords u;
  for(u32 c=0;c<4;++c){const auto& cc=config.colorChannels[c];u.chans[c]=u32(cc.lightingEnabled)|(u32(cc.matSrc==GX_SRC_VTX)<<1)|(u32(cc.ambSrc==GX_SRC_VTX)<<2)|((u32(cc.diffFn)&3)<<3)|((u32(cc.attnFn)&3)<<5);}
  // TEV stages (packing: see uber.cpp)
  std::array<bool, MaxTevRegs> colorNormalized{};
  std::array<bool, MaxTevRegs> alphaNormalized{};
  const u32 stageCount = std::min<u32>(config.tevStageCount, MaxTevStages);
  for (u32 i = 0; i < stageCount; ++i) {
    const auto& st = config.tevStages[i];
    const auto& c = st.colorPass;
    const auto& a = st.alphaPass;
    u32* w = u.stages[i];
    w[0] = static_cast<u32>(c.a) | static_cast<u32>(c.b) << 4 | static_cast<u32>(c.c) << 8 |
           static_cast<u32>(c.d) << 12 | static_cast<u32>(a.a) << 16 | static_cast<u32>(a.b) << 19 |
           static_cast<u32>(a.c) << 22 | static_cast<u32>(a.d) << 25;
    w[1] = uber_tev_op(st.colorOp);
    w[1] |= static_cast<u32>(!uber_color_arg_normalized(c.a, colorNormalized, alphaNormalized)) << 11;
    w[1] |= static_cast<u32>(!uber_color_arg_normalized(c.b, colorNormalized, alphaNormalized)) << 12;
    w[1] |= static_cast<u32>(!uber_color_arg_normalized(c.c, colorNormalized, alphaNormalized)) << 13;
    colorNormalized[st.colorOp.outReg & 3] = st.colorOp.clamp;
    w[1] |= uber_tev_op(st.alphaOp) << 16;
    w[1] |= static_cast<u32>(!uber_alpha_arg_normalized(a.a, alphaNormalized)) << 27;
    w[1] |= static_cast<u32>(!uber_alpha_arg_normalized(a.b, alphaNormalized)) << 28;
    w[1] |= static_cast<u32>(!uber_alpha_arg_normalized(a.c, alphaNormalized)) << 29;
    alphaNormalized[st.alphaOp.outReg & 3] = st.alphaOp.clamp;

    const u32 texMap = st.texMapId == GX_TEXMAP_NULL ? 15u : static_cast<u32>(st.texMapId) & 7;
    const u32 texCoord = st.texCoordId == GX_TEXCOORD_NULL ? 15u : static_cast<u32>(st.texCoordId) & 7;
    u32 ras = 2; // zero
    if (st.channelId == GX_ALPHA_BUMP) {
      ras = 3;
    } else if (st.channelId == GX_ALPHA_BUMPN) {
      ras = 4;
    } else if (st.channelId != GX_COLOR_ZERO && st.channelId != GX_COLOR_NULL) {
      ras = color_channel(st.channelId);
    }
    w[2] = (static_cast<u32>(st.kcSel) & 31) | (static_cast<u32>(st.kaSel) & 31) << 5 | texMap << 10 |
           texCoord << 14 | (static_cast<u32>(st.tevSwapTex) & 3) << 18 | (static_cast<u32>(st.tevSwapRas) & 3) << 20 |
           ras << 22 | static_cast<u32>(uber_stage_samples(st)) << 25;

    const bool hasIndStage = st.indTexStage < config.numIndStages;
    const bool needsIndCoord = st.indTexMtxId != GX_ITM_OFF;
    const bool needsTevTexCoord =
        needsIndCoord || st.indTexWrapS != GX_ITW_OFF || st.indTexWrapT != GX_ITW_OFF || st.indTexAddPrev;
    const bool hasBaseTexture = st.texMapId != GX_TEXMAP_NULL;
    const bool hasBaseCoord = st.texCoordId != GX_TEXCOORD_NULL && hasBaseTexture;
    u32 kind = 0;
    u32 mtx = 0;
    if (needsIndCoord && hasIndStage) {
      if (st.indTexMtxId >= GX_ITM_0 && st.indTexMtxId <= GX_ITM_2) {
        kind = 1;
        mtx = st.indTexMtxId - GX_ITM_0;
      } else if (st.indTexMtxId >= GX_ITM_S0 && st.indTexMtxId <= GX_ITM_S2 && hasBaseCoord) {
        kind = 2;
        mtx = st.indTexMtxId - GX_ITM_S0;
      } else if (st.indTexMtxId >= GX_ITM_T0 && st.indTexMtxId <= GX_ITM_T2 && hasBaseCoord) {
        kind = 3;
        mtx = st.indTexMtxId - GX_ITM_T0;
      }
    }
    const bool simple = st.indTexMtxId == GX_ITM_OFF && !st.indTexAddPrev;
    const bool bump = hasIndStage && st.indTexAlphaSel != GX_ITBA_OFF;
    w[3] = (static_cast<u32>(st.indTexStage) & 3) | (static_cast<u32>(st.indTexFormat) & 3) << 2 |
           (static_cast<u32>(st.indTexBiasSel) & 7) << 4 | kind << 9 | mtx << 11 |
           (static_cast<u32>(st.indTexWrapS) & 7) << 13 | (static_cast<u32>(st.indTexWrapT) & 7) << 16 |
           static_cast<u32>(st.indTexAddPrev) << 19 | static_cast<u32>(needsTevTexCoord) << 20 |
           static_cast<u32>(hasBaseCoord) << 22 | static_cast<u32>(simple) << 23 |
           static_cast<u32>(hasBaseTexture) << 24 | static_cast<u32>(bump) << 25 |
           (bump ? (static_cast<u32>(st.indTexAlphaSel) - 1) & 3 : 0u) << 26;
  }

  // texgens
  for (u32 i = 0; i < MaxTexCoord; ++i) {
    const auto& t = config.tcgs[i];
    u32 kind = 3; // SRTG
    if (t.type == GX_TG_MTX3x4) {
      kind = 0;
    } else if (t.type == GX_TG_MTX2x4) {
      kind = 1;
    } else if (t.type >= GX_TG_BUMP0 && t.type <= GX_TG_BUMP7) {
      kind = 2;
    }
    u32 matrix = 0; // identity
    if (info.indexAttr.test(GX_VA_TEX0MTXIDX + i)) {
      matrix = 2; // per vertex
    } else if (t.mtx != GX_IDENTITY) {
      matrix = 1 | (static_cast<u32>(t.mtx) / 3) << 4;
    }
    const bool post = t.postMtx != GX_PTIDENTITY;
    u.tcgs[i][0] = kind | (kind == 2 ? static_cast<u32>(t.type - GX_TG_BUMP0) << 4 : 0u);
    u.tcgs[i][1] = static_cast<u32>(t.src);
    u.tcgs[i][2] = matrix;
    u.tcgs[i][3] = static_cast<u32>(t.normalize) | static_cast<u32>(post) << 1 | (static_cast<u32>(t.embossSrc) & 7) << 4;
  }

  // vertex format
  for (u32 a = GX_VA_PNMTXIDX; a <= GX_VA_TEX7; ++a) {
    const auto& m = config.attrs[a];
    if (m.attrType == GX_NONE) {
      continue;
    }
    u.attrs[a] = (static_cast<u32>(m.attrType) & 3) | (static_cast<u32>(m.cnt) & 15) << 2 |
                 (static_cast<u32>(m.compType) & 7) << 6 | static_cast<u32>(m.le) << 9 | static_cast<u32>(m.nbt3) << 10 |
                 (static_cast<u32>(m.frac) & 31) << 11 | static_cast<u32>(m.offset) << 16 |
                 static_cast<u32>(m.stride) << 24;
  }

  for (u32 i = 0; i < MaxIndStages; ++i) {
    const auto& s = config.indStages[i];
    u.indStages[i] = (static_cast<u32>(s.texCoordId) & 15) | (static_cast<u32>(s.texMapId) & 15) << 4 |
                     (static_cast<u32>(s.scaleS) & 15) << 8 | (static_cast<u32>(s.scaleT) & 15) << 12 |
                     static_cast<u32>(info.usedIndStages.test(i)) << 16;
  }

  u.counts[0] = stageCount;
  u.counts[1] = 0;
  u.counts[2] = config.numIndStages;
  u.counts[3] = config.vtxStride;
  const auto& ac = config.alphaCompare;
  u.flags[0] = (static_cast<u32>(ac.comp0) & 7) | (static_cast<u32>(ac.op) & 3) << 3 |
               (static_cast<u32>(ac.comp1) & 7) << 5 | (ac.ref0 & 0xFF) << 8 | (ac.ref1 & 0xFF) << 16;
  u.flags[1] = (static_cast<u32>(config.fogType) & 15) | static_cast<u32>(config.fogRangeEnabled) << 4;
  for (u32 e = 0; e < MaxTevSwap; ++e) {
    const auto& sw = config.tevSwapTable[e];
    u.flags[2] |= ((static_cast<u32>(sw.red) & 3) | (static_cast<u32>(sw.green) & 3) << 2 |
                   (static_cast<u32>(sw.blue) & 3) << 4 | (static_cast<u32>(sw.alpha) & 3) << 6)
                  << (e * 8);
  }
  if (stageCount != 0) {
    const auto& last = config.tevStages[stageCount - 1];
    const u32 lastColor = static_cast<u32>(last.colorOp.outReg) & 3;
    const u32 lastAlpha = static_cast<u32>(last.alphaOp.outReg) & 3;
    u.flags[3] = static_cast<u32>(!colorNormalized[lastColor]) << 1 | static_cast<u32>(!alphaNormalized[lastAlpha]) << 2 |
                 lastColor << 3 | lastAlpha << 5;
  }
  u.flags[3] |= static_cast<u32>(info.usedIndStages.any());
  u.flags[3] |= static_cast<u32>(config.attrs[GX_VA_NRM].attrType != GX_NONE) << 7;

  return u;
}
u32 digit(std::string_view name,size_t position,u32 limit) {
  if(position>=name.size()||name[position]<'0'||name[position]>'9'||u32(name[position]-'0')>=limit)std::abort();return u32(name[position]-'0');
}
ComponentWrite operation(const ConstantField& f,const ShaderConfig& config,const ShaderInfo& info,const MaterialWords& words,std::vector<uint8_t>& literals) {
  ComponentWrite op;op.offset=f.offset;op.size=f.size;const auto n=std::string_view(f.name);
  const auto literal=[&](const void* bytes,size_t size){if(size!=f.size)std::abort();op.field=ComponentField::Literal;op.index=u32(literals.size());auto first=static_cast<const uint8_t*>(bytes);literals.insert(literals.end(),first,first+size);};
  if(n=="render_viewport_size")op.field=ComponentField::RenderSize;
  else if(n=="logical_viewport_size")op.field=ComponentField::LogicalSize;
  else if(n=="proj")op.field=ComponentField::Projection;
  else if(n=="depth_range")op.field=ComponentField::Depth;
  else if(n=="fog")op.field=ComponentField::Fog;
  else if(n=="line")op.field=ComponentField::Line;
  else if(n=="line_texcoord_mask")op.field=ComponentField::LineMask;
  else if(n.starts_with("line_")){op.field=ComponentField::LineScalar;op.index=n=="line_width"?0:n=="line_aspect_y"?1:n=="line_tex_offset"?2:3;if(op.index==3)std::abort();}
  else if(n=="zfreeze_plane")op.field=ComponentField::Plane;
  else if(n=="nbt_cache")op.field=ComponentField::Nbt;
  else if(n=="postex_mtx")op.field=ComponentField::PositionTexture;
  else if(n=="nrm_mtx")op.field=ComponentField::Normal;
  else if(n=="postmtx")op.field=ComponentField::PostTexture;
  else if(n=="tcg_post"){
    op.field=ComponentField::TcgPost;for(u32 i=0;i<8;++i){auto post=config.tcgs[i].postMtx;op.selectors[i]=post==GX_PTIDENTITY?UINT32_MAX:((post-GX_PTTEXMTX0)/3)%MaxPTTexMtx;}
  }
  else if(n=="tev_regs")op.field=ComponentField::TevAll;
  else if(n=="tevprev"||n.starts_with("tevreg")){op.field=ComponentField::Tev;op.index=n=="tevprev"?0:digit(n,6,3)+1;}
  else if(n=="chan_amb")op.field=ComponentField::AmbientAll;
  else if(n=="chan_mat")op.field=ComponentField::MaterialAll;
  else if(n.starts_with("cc")){op.field=n.ends_with("_amb")?ComponentField::Ambient:ComponentField::Material;op.index=digit(n,2,2)+(n[3]=='a'?GX_ALPHA0:0);}
  else if(n=="lights")op.field=ComponentField::Lights;
  else if(n=="chans"){op.field=ComponentField::Channels;std::copy_n(words.chans,4,op.selectors.begin());}
  else if(n.starts_with("lightState")){op.field=ComponentField::LightMask;op.index=digit(n,10,2)+(n.ends_with("a")?2:0);}
  else if(n=="kcolors")op.field=ComponentField::KcolorAll;
  else if(n.starts_with("kcolor")){op.field=ComponentField::Kcolor;op.index=digit(n,6,4);}
  else if(n=="texcoord_scale")op.field=ComponentField::Scales;
  else if(n=="ind_mtx")op.field=ComponentField::Indirect;
  else if(n=="tex_size_bias"){op.field=ComponentField::Textures;op.selectors[0]=u32(info.sampledTextures.to_ulong());}
  else if(n.starts_with("tex")&&n.ends_with("_size_bias")){op.field=ComponentField::Texture;op.index=digit(n,3,8);}
  else if(n=="stages")literal(words.stages,sizeof(words.stages));
  else if(n=="tcgs")literal(words.tcgs,sizeof(words.tcgs));
  else if(n=="attrs")literal(words.attrs,sizeof(words.attrs));
  else if(n=="ind_stages")literal(words.indStages,sizeof(words.indStages));
  else if(n=="flags")literal(words.flags,sizeof(words.flags));
  else if(n=="counts"){op.field=ComponentField::Counts;std::copy_n(words.counts,4,op.selectors.begin());}
  else std::abort();
  return op;
}
uint64_t program_hash(const ComponentProgram& p) {
  uint64_t hash=1469598103934665603ull;auto word=[&](u32 v){for(int i=0;i<4;++i){hash=(hash^uint8_t(v))*1099511628211ull;v>>=8;}};
  word(u32(p.block));word(p.size);for(const auto& op:p.writes){word(u32(op.field));word(op.offset);word(op.size);word(op.index);for(auto v:op.selectors)word(v);}for(auto v:p.literals)hash=(hash^v)*1099511628211ull;return hash;
}
template<class T>const T& input_value(const ComponentLease& lease)noexcept {return std::get<std::shared_ptr<const ComponentVersion<T>>>(lease)->value;}
}
ComponentPrograms compile_component_programs(const ConstantLayout& layout,const ShaderConfig& config,const ShaderInfo& info) {
  const auto words=material_words(config,info);ComponentPrograms result;
  for(size_t i=0;i<5;++i){auto p=std::make_shared<ComponentProgram>();p->block=ConstantBlock(i);p->size=layout.sizes[i];
    for(const auto& field:layout.fields)if(size_t(field.block)==i)p->writes.push_back(operation(field,config,info,words,p->literals));
    p->hash=program_hash(*p);result[i]=std::move(p);
  }return result;
}
bool write_component(const ComponentProgram& p,const ComponentLease& input,ConstantSpan output)noexcept {
  if(input.index()!=size_t(p.block)||!output.data||output.size<p.size)return false;
  if(!std::visit([](const auto& ref){return bool(ref);},input))return false;
  std::memset(output.data,0,p.size);
  for(const auto& op:p.writes){
    if(uint64_t(op.offset)+op.size>p.size)return false;auto* dst=output.data+op.offset;
    const auto put=[&](const auto& value){if(sizeof(value)!=op.size)std::abort();std::memcpy(dst,&value,sizeof(value));};
    switch(op.field){
    case ComponentField::Literal:if(uint64_t(op.index)+op.size>p.literals.size())return false;std::memcpy(dst,p.literals.data()+op.index,op.size);break;
    case ComponentField::RenderSize:put(input_value<ViewComponent>(input).renderSize);break;
    case ComponentField::LogicalSize:put(input_value<ViewComponent>(input).logicalSize);break;
    case ComponentField::Projection:put(input_value<ViewComponent>(input).projection);break;
    case ComponentField::Depth:put(input_value<ViewComponent>(input).depthRange);break;
    case ComponentField::Fog:put(input_value<ViewComponent>(input).fog);break;
    case ComponentField::Line:{const auto& d=input_value<DrawComponent>(input);std::memcpy(dst,d.line.data(),12);std::memcpy(dst+12,&d.lineMask,4);break;}
    case ComponentField::LineScalar:put(input_value<DrawComponent>(input).line[op.index]);break;
    case ComponentField::LineMask:put(input_value<DrawComponent>(input).lineMask);break;
    case ComponentField::Plane:put(input_value<DrawComponent>(input).plane);break;
    case ComponentField::Nbt:put(input_value<DrawComponent>(input).nbt);break;
    case ComponentField::PositionTexture:{const auto& d=input_value<InstanceComponent>(input);auto bytes=sizeof(d.positions);std::memcpy(dst,d.positions.data(),bytes);std::memcpy(dst+bytes,d.textures.data(),sizeof(d.textures));const Mat3x4<float> identity{{1,0,0,0},{0,1,0,0},{0,0,1,0}};std::memcpy(dst+bytes+sizeof(d.textures),&identity,sizeof(identity));break;}
    case ComponentField::Normal:put(input_value<InstanceComponent>(input).normals);break;
    case ComponentField::PostTexture:put(input_value<InstanceComponent>(input).postTextures);break;
    case ComponentField::TcgPost:{const auto& d=input_value<InstanceComponent>(input);for(u32 i=0;i<8;++i)if(op.selectors[i]!=UINT32_MAX)std::memcpy(dst+i*sizeof(Mat3x4<float>),&d.postTextures[op.selectors[i]],sizeof(Mat3x4<float>));break;}
    case ComponentField::Tev:put(input_value<InstanceComponent>(input).tev[op.index]);break;
    case ComponentField::TevAll:put(input_value<InstanceComponent>(input).tev);break;
    case ComponentField::Ambient:put(input_value<InstanceComponent>(input).ambient[op.index]);break;
    case ComponentField::Material:put(input_value<InstanceComponent>(input).material[op.index]);break;
    case ComponentField::AmbientAll:put(input_value<InstanceComponent>(input).ambient);break;
    case ComponentField::MaterialAll:put(input_value<InstanceComponent>(input).material);break;
    case ComponentField::Lights:{const auto& d=input_value<LightComponent>(input);for(u32 i=0;i<GX::MaxLights;++i){const auto light=normalize_light_dir(d.lights[i]);std::memcpy(dst+i*sizeof(Light),&light,sizeof(Light));}break;}
    case ComponentField::LightMask:put(input_value<LightComponent>(input).masks[op.index]);break;
    case ComponentField::Channels:{const auto& d=input_value<LightComponent>(input);std::array<u32,4> channels;for(u32 i=0;i<4;++i)channels[i]=op.selectors[i]|((d.masks[i]&255)<<8);put(channels);break;}
    case ComponentField::Kcolor:put(input_value<MaterialComponent>(input).kcolors[op.index]);break;
    case ComponentField::KcolorAll:put(input_value<MaterialComponent>(input).kcolors);break;
    case ComponentField::Scales:put(input_value<MaterialComponent>(input).scales);break;
    case ComponentField::Indirect:put(input_value<MaterialComponent>(input).indirect);break;
    case ComponentField::Texture:put(input_value<MaterialComponent>(input).textures[op.index]);break;
    case ComponentField::Textures:{const auto& d=input_value<MaterialComponent>(input);for(u32 i=0;i<8;++i)if(op.selectors[0]&(1u<<i))std::memcpy(dst+i*16,&d.textures[i],16);break;}
    case ComponentField::Counts:{std::array<u32,4> counts;std::copy_n(op.selectors.begin(),4,counts.begin());counts[1]=input_value<MaterialComponent>(input).numTexGens;put(counts);break;}
    }
  }return true;
}
} // namespace aurora::gx::scene
