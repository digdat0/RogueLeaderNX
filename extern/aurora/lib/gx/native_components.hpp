// RL-NX (Stage81): Pointer-free semantic inputs and independently versioned native constant programs.
#pragma once
#include "gx.hpp"
#include "native_constants.hpp"
#include "native_resource_budget.hpp"
#include <variant>

namespace aurora::gx::scene {
struct ViewComponent {
  gfx::Viewport raster{};gfx::ClipRect scissor{};
  std::array<f32,2> renderSize{},logicalSize{};
  Mat4x4<float> projection{};Vec4<f32> depthRange{};Fog fog{};
  // RL-NX: Owned view-dependent factors; never stored in the immutable geometry attribute buffer.
  std::vector<f32> fogRange;
};
struct MaterialComponent {
  std::array<Vec4<f32>,MaxKColors> kcolors{};
  std::array<Vec4<f32>,MaxTexCoord> scales{};
  std::array<Vec4<f32>,MaxIndTexMtxs*2> indirect{};
  std::array<Vec4<f32>,MaxTextures> textures{};
  u32 numTexGens=0;
  // RL-NX: Texture size/bias was captured for this viewport; reject cross-view stale bias.
  std::array<f32,4> textureViewSizes{};
};
struct InstanceComponent {
  std::array<Mat3x4<float>,MaxPnMtx> positions{},normals{};
  std::array<Mat3x4<float>,MaxTexMtx> textures{};
  std::array<Mat3x4<float>,MaxPTTexMtx> postTextures{};
  std::array<Vec4<f32>,MaxTevRegs> tev{};
  std::array<Vec4<f32>,MaxColorChannels> ambient{},material{};
};
struct LightComponent {std::array<Light,GX::MaxLights> lights{};std::array<u32,4> masks{};};
struct DrawComponent {std::array<f32,3> line{};u32 lineMask=0;Vec4<f32> plane{};std::array<Vec4<f32>,2> nbt{};};
template<class T>struct ComponentVersion {
  const ResourceIdentity identity;
  const T value;
  const std::shared_ptr<const void> charge;
  ComponentVersion(ResourceIdentity identity,T&& value,std::shared_ptr<const void> charge):identity(identity),value(std::move(value)),charge(std::move(charge)){}
};
// RL-NX: Unique ownership is transferred before publication. Reusing an ID with a new object
// cannot alias cached slices: cache keys also retain the actual immutable version object.
template<class T>std::shared_ptr<const ComponentVersion<T>> freeze_component(ResourceIdentity identity,std::unique_ptr<T> value,const ResourceBudget& budget) {
  if(!value||!identity.asset||!identity.generation||!identity.deviceEpoch)return {};
  uint64_t bytes=sizeof(ComponentVersion<T>);
  if constexpr(std::is_same_v<T,ViewComponent>)bytes+=value->fogRange.capacity()*sizeof(f32);
  auto charge=budget.acquire(bytes);if(!charge)return {};
  return std::make_shared<const ComponentVersion<T>>(identity,std::move(*value),std::move(charge));
}
using ViewVersion=ComponentVersion<ViewComponent>;using MaterialVersion=ComponentVersion<MaterialComponent>;
using InstanceVersion=ComponentVersion<InstanceComponent>;using LightVersion=ComponentVersion<LightComponent>;using DrawVersion=ComponentVersion<DrawComponent>;
using ComponentLease=std::variant<std::shared_ptr<const ViewVersion>,std::shared_ptr<const MaterialVersion>,std::shared_ptr<const InstanceVersion>,std::shared_ptr<const LightVersion>,std::shared_ptr<const DrawVersion>>;
enum class ComponentField:u32 {
  Literal,RenderSize,LogicalSize,Projection,Depth,Fog,Line,LineScalar,LineMask,Plane,Nbt,
  PositionTexture,Normal,PostTexture,TcgPost,Tev,TevAll,Ambient,Material,AmbientAll,MaterialAll,
  Lights,LightMask,Channels,Kcolor,KcolorAll,Scales,Indirect,Texture,Textures,Counts
};
struct ComponentWrite {
  ComponentField field{};u32 offset=0,size=0,index=0;std::array<u32,8> selectors{};
  bool operator==(const ComponentWrite&)const=default;
};
struct ComponentProgram {
  ConstantBlock block{};u32 size=0;uint64_t hash=0;
  std::vector<ComponentWrite> writes;
  std::vector<uint8_t> literals;
  bool equivalent(const ComponentProgram& other)const noexcept{return block==other.block&&size==other.size&&hash==other.hash&&writes==other.writes&&literals==other.literals;}
};
using ComponentPrograms=std::array<std::shared_ptr<const ComponentProgram>,ConstantBlockCount>;
ComponentPrograms compile_component_programs(const ConstantLayout& layout,const ShaderConfig& config,const ShaderInfo& info);
// RL-NX: Only this block's data is touched. No whole-GX snapshot, uber scratch block, GPU call,
// allocation, global cache/counter or other component serialization occurs on a worker.
bool write_component(const ComponentProgram& program,const ComponentLease& input,ConstantSpan output)noexcept;
// RL-NX: Canonical compatibility/oracle ingress; native engine adapters can construct these values directly.
struct ComponentCapture {ViewComponent view;MaterialComponent material;InstanceComponent instance;LightComponent lights;DrawComponent draw;};
ComponentCapture capture_scene_components(const GXState& state,const ShaderConfig& config,u32 targetWidth);
} // namespace aurora::gx::scene
