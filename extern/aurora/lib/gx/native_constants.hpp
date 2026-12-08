// RL-NX (Stage79): One checked CPU/WGSL layout for independently reusable constant dependencies.
#pragma once
#include <array>
#include <algorithm>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <string>
#include <string_view>
#include <vector>

namespace aurora::gx::scene {
enum class ConstantBlock : uint8_t { View, Material, Instance, Lights, Draw, Count };
inline constexpr size_t ConstantBlockCount = size_t(ConstantBlock::Count);
// RL-NX: Empty blocks still bind a valid 16-byte dummy; no worker allocates or owns GPU storage.
struct ConstantSpan { uint8_t* data = nullptr; size_t size = 0; };
struct ConstantField {
  std::string name, type;
  uint32_t sourceOffset, offset, size;
  ConstantBlock block;
};
struct ConstantLayout {
  std::vector<ConstantField> fields;
  std::array<uint32_t, ConstantBlockCount> sizes{};
  uint32_t sourceSize = 0;
};
inline uint32_t round_constant(uint32_t n, uint32_t a) { return (n+a-1)/a*a; }
inline std::string_view trim_constant(std::string_view s) {
  const auto a=s.find_first_not_of(" \t\r\n");
  if(a==s.npos)return {};
  return s.substr(a,s.find_last_not_of(" \t\r\n")-a+1);
}
// RL-NX: Reject new/unclassified fields rather than silently assigning the wrong lifetime.
inline ConstantBlock constant_dependency(std::string_view n) {
  if(n=="render_viewport_size"||n=="logical_viewport_size"||n=="proj"||n=="depth_range"||n=="fog")return ConstantBlock::View;
  if(n=="line"||n.starts_with("line_")||n=="zfreeze_plane"||n=="nbt_cache")return ConstantBlock::Draw;
  if(n=="lights"||n.starts_with("lightState")||n=="chans")return ConstantBlock::Lights;
  if(n=="postex_mtx"||n=="nrm_mtx"||n=="postmtx"||n=="tcg_post"||n.starts_with("tevreg")||n=="tevprev"||n=="tev_regs"||n.starts_with("cc")||n=="chan_amb"||n=="chan_mat")return ConstantBlock::Instance;
  if(n.starts_with("kcolor")||n=="texcoord_scale"||n=="ind_mtx"||n=="tex_size_bias"||
     (n.starts_with("tex")&&n.ends_with("_size_bias"))||n=="stages"||n=="tcgs"||n=="attrs"||n=="ind_stages"||n=="counts"||n=="flags")return ConstantBlock::Material;
  std::abort();
}
// RL-NX: These are the actual GX shader types, with WGSL uniform alignment and array stride.
inline std::pair<uint32_t,uint32_t> constant_type(std::string_view t) {
  t=trim_constant(t);
  if(t=="f32"||t=="u32")return {4,4};
  if(t=="vec2f")return {8,8};
  if(t=="vec4f"||t=="vec4u")return {16,16};
  if(t=="mat4x4f")return {16,64};
  if(t=="mat3x4f")return {16,48};
  if(t=="mat2x4f")return {16,32};
  if(t=="Light")return {16,80};
  if(t=="Fog")return {16,80};
  if(t.starts_with("array<")&&t.ends_with(">")) {
    auto inner=t.substr(6,t.size()-7);auto comma=inner.rfind(',');if(comma==inner.npos)std::abort();
    auto element=constant_type(inner.substr(0,comma));auto count=trim_constant(inner.substr(comma+1));
    uint32_t n=0;for(char c:count){if(c<'0'||c>'9')std::abort();n=n*10+uint32_t(c-'0');if(n>4096)std::abort();}
    if(!n)std::abort();return {std::max(16u,element.first),round_constant(element.second,16)*n};
  }
  std::abort();
}
inline ConstantLayout constant_layout(std::string_view source) {
  constexpr std::string_view begin="struct Uniform {";
  auto a=source.find(begin);if(a==source.npos)std::abort();a+=begin.size();
  auto end=source.find("};",a);if(end==source.npos)std::abort();
  ConstantLayout result;uint32_t offset=0;
  while(a<end) {
    auto colon=source.find(':',a);if(colon==source.npos||colon>=end){if(!trim_constant(source.substr(a,end-a)).empty())std::abort();break;}
    auto name=trim_constant(source.substr(a,colon-a));size_t b=colon+1;int depth=0;
    for(;b<end;++b){char c=source[b];if(c=='<')++depth;if(c=='>')--depth;if(c==','&&!depth)break;}
    if(b==end)std::abort();auto type=trim_constant(source.substr(colon+1,b-colon-1));
    const auto [align,size]=constant_type(type);auto block=constant_dependency(name);auto index=size_t(block);
    offset=round_constant(offset,align);result.sizes[index]=round_constant(result.sizes[index],align);
    result.fields.push_back({std::string(name),std::string(type),offset,result.sizes[index],size,block});
    offset+=size;result.sizes[index]+=size;a=b+1;
  }
  if(result.fields.empty())std::abort(); // RL-NX: A missing schema cannot publish an empty draw.
  result.sourceSize=round_constant(offset,16);
  for(auto& size:result.sizes)size=std::max(16u,round_constant(size,16));
  return result;
}
// RL-NX: Transformation happens once during shader compilation, never while recording a draw.
inline std::string split_constant_shader(std::string source) {
  auto layout=constant_layout(source);
  // RL-NX (Stage81): Persistent abuf cannot also address the per-view frame fog LUT.
  constexpr std::string_view attributes="var<storage, read> abuf: array<u32>;";
  auto storage=source.find(attributes);if(storage==source.npos)std::abort();
  source.insert(storage+attributes.size(),"\n@group(0) @binding(2)\nvar<storage, read> sceneFog: array<u32>;");
  constexpr std::string_view fog="abuf[imm.fog_range_base";
  for(auto at=source.find(fog);at!=source.npos;at=source.find(fog,at+8))source.replace(at,4,"sceneFog");
  std::array<std::string,ConstantBlockCount> declarations;
  for(const auto& f:layout.fields)declarations[size_t(f.block)]+="    "+f.name+": "+f.type+",\n";
  std::string structs,bindings;
  for(size_t i=0;i<ConstantBlockCount;++i){
    auto number=std::to_string(i);
    structs+="struct SceneConstants"+number+" {\n"+(declarations[i].empty()?"    unused: vec4u,\n":declarations[i])+"};\n";
    bindings+="@group(1) @binding("+number+")\nvar<uniform> scene"+number+": SceneConstants"+number+";\n";
  }
  auto a=source.find("struct Uniform {");auto b=source.find("};",a)+2;source.replace(a,b-a,structs);
  constexpr std::string_view old="@group(1) @binding(0)\nvar<uniform> ubuf: Uniform;";
  a=source.find(old);if(a==source.npos)std::abort();source.replace(a,old.size(),bindings);
  // RL-NX: Consume the complete identifier, so tevreg1 cannot accidentally match tevreg10.
  for(a=source.find("ubuf.");a!=source.npos;a=source.find("ubuf.",a)) {
    b=a+5;while(b<source.size()&&((source[b]>='a'&&source[b]<='z')||(source[b]>='A'&&source[b]<='Z')||(source[b]>='0'&&source[b]<='9')||source[b]=='_'))++b;
    auto name=source.substr(a+5,b-a-5);auto f=std::find_if(layout.fields.begin(),layout.fields.end(),[&](const auto& f){return f.name==name;});
    if(f==layout.fields.end())std::abort();auto replacement="scene"+std::to_string(size_t(f->block))+"."+name;
    source.replace(a,b-a,replacement);a+=replacement.size();
  }
  return source;
}
// RL-NX: Routes original serializer appends straight to separate reserved spans, without a packed
// intermediate. The same field table controls both CPU offsets and WGSL declarations.
class ConstantWriter {
  const ConstantLayout& m_layout;
  std::array<ConstantSpan,ConstantBlockCount> m_spans;
  size_t m_offset=0,m_field=0;
public:
  ConstantWriter(const ConstantLayout& layout,std::array<ConstantSpan,ConstantBlockCount> spans):m_layout(layout),m_spans(spans) {
    for(size_t i=0;i<ConstantBlockCount;++i){if(!spans[i].data||spans[i].size<layout.sizes[i])std::abort();std::memset(spans[i].data,0,layout.sizes[i]);}
  }
  void reserve_extra(size_t) const noexcept {}
  void append(const void* ptr,size_t bytes) noexcept {
    auto data=static_cast<const uint8_t*>(ptr);
    while(bytes) {
      if(m_field>=m_layout.fields.size())std::abort();const auto& f=m_layout.fields[m_field];
      if(m_offset<f.sourceOffset)std::abort();
      auto within=m_offset-f.sourceOffset;auto count=std::min(bytes,size_t(f.size)-within);
      auto& span=m_spans[size_t(f.block)];std::memcpy(span.data+f.offset+within,data,count);
      bytes-=count;data+=count;m_offset+=count;if(within+count==f.size)++m_field;
    }
  }
  template<class T>void append(const T& v)noexcept{append(&v,sizeof(v));}
  size_t size()const noexcept{return m_offset;}
  void finish()const noexcept {if(m_field!=m_layout.fields.size())std::abort();}
};
} // namespace aurora::gx::scene
