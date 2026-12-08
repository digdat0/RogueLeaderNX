// RL-NX (Stage81): Helpers serialize only missed immutable components; owner publishes whole ordered batches.
#include "native_coordinator.hpp"
#include "native_scene_runtime.hpp" // RL-NX (Stage87): Flush/shutdown Core 0 runtime.
#include <algorithm>
#include <cstdlib>
#include <cstring>

namespace aurora::gx::scene {
namespace {
thread_local SceneCoordinator* s_coordinator=nullptr;
constexpr Module Log{"aurora::gx::scene"}; // RL-NX: Explicit activation evidence; no default native mode.
const void* component_pointer(const ComponentLease& c){return std::visit([](const auto& p)->const void*{return p.get();},c);}
bool same_target(const gfx::RenderTargetLayout& a,const gfx::RenderTargetLayout& b){
  if(a.key!=b.key||a.colorAttachmentCount!=b.colorAttachmentCount||a.depthStencilFormat!=b.depthStencilFormat||a.sampleCount!=b.sampleCount)return false;
  for(size_t i=0;i<a.colorAttachmentCount;++i){const auto& x=a.colorAttachments[i];const auto& y=b.colorAttachments[i];if(x.semantic!=y.semantic||x.format!=y.format||x.width!=y.width||x.height!=y.height)return false;}return true;
}
uint64_t component_epoch(const ComponentLease& c){return std::visit([](const auto& p){return p?p->identity.deviceEpoch:0;},c);}
}
struct SceneCoordinator::Slice {
  ComponentLease input;
  std::shared_ptr<const ComponentProgram> program;
  std::shared_ptr<const void> charge;
  gfx::Range range{};ConstantSpan output{};
  std::atomic<int> state{0}; // RL-NX: 0 pending, 1 ready, -1 failed; acquire before publication.
};
struct SceneCoordinator::FogSlice {
  std::shared_ptr<const ViewVersion> view;
  std::shared_ptr<const void> charge;
  gfx::Range range{};
};
struct SceneCoordinator::Task final:SceneTask {
  SceneCoordinator& owner;
  uint64_t frame=0,bytes=0;
  std::shared_ptr<const void> charge;
  std::vector<std::shared_ptr<Slice>> writes,dependencies;
  std::vector<std::shared_ptr<FogSlice>> fog;
  std::vector<std::shared_ptr<const ResolvedMaterial>> materials;
  struct Run {std::shared_ptr<const ViewVersion> view;std::unique_ptr<std::vector<SceneDrawData>> draws;};
  std::vector<Run> runs;
  explicit Task(SceneCoordinator& owner):owner(owner){}
  u32 units()const noexcept override{return u32(writes.size());}
  u32 grain()const noexcept override{return owner.m_limits.grain;}
  uint64_t retained_bytes()const noexcept override{return bytes;}
  bool prepare(u32 begin,u32 end,const std::atomic<bool>& cancelled)noexcept override {
    for(u32 i=begin;i<end;++i){auto& s=*writes[i];
      if(cancelled.load(std::memory_order_acquire))return false;
      const bool ok=write_component(*s.program,s.input,s.output);
      s.state.store(ok?1:-1,std::memory_order_release);if(!ok)return false;
    }return true;
  }
  void commit(TaskOutcome outcome)noexcept override {
    // RL-NX: No partial batch for preparation/validation failures. A failed accepted batch is fatal
    // to this coordinator; adapters must stop, never re-enter original guest emission after effects.
    if(outcome!=TaskOutcome::Ready||owner.m_failed||gfx::scene_recording_id()!=frame){owner.m_failed=true;return;}
    for(const auto& s:dependencies)if(s->state.load(std::memory_order_acquire)!=1){owner.m_failed=true;return;}
    for(const auto& run:runs)if(!gfx::validate_scene_batch(*run.draws)){owner.m_failed=true;return;}
    owner.m_publishing=true;
    for(auto& run:runs){auto vp=run.view->value.raster;vp.znear=0;vp.zfar=1;
      gfx::set_viewport(vp);gfx::set_scissor(run.view->value.scissor);
      if(!gfx::push_scene_batch(std::move(run.draws)))std::abort();
    }
    owner.m_publishing=false;
  }
};
void SceneCoordinator::require_owner()const noexcept{if(std::this_thread::get_id()!=m_owner)std::abort();}
SceneCoordinator::SceneCoordinator(uint64_t epoch,CoordinatorLimits limits):m_deviceEpoch(epoch),m_limits(limits),m_metadata(limits.metadataBytes),m_scheduler(limits.jobs,limits.jobBytes){
  if(!epoch||!limits.jobs||!limits.draws||limits.draws>UINT32_MAX/5||!limits.cacheEntries||!limits.grain||s_coordinator)std::abort();
  if(!m_scheduler.attach_render_helper())std::abort();s_coordinator=this;
  Log.info("native scene coordinator epoch {}: jobs {}, draws {}, cache {}, grain {}",epoch,limits.jobs,limits.draws,limits.cacheEntries,limits.grain);
}
SceneCoordinator::~SceneCoordinator(){require_owner();shutdown();}
MaterialResult SceneCoordinator::resolve_material(ResourceIdentity id,std::unique_ptr<SceneMaterialPlan>& plan,const wgpu::BindGroup& textures,bool blocking){
  require_owner();if(!id.asset||!id.generation||id.deviceEpoch!=m_deviceEpoch||!plan||!textures||!gfx::scene_recording_id())return {MaterialStatus::Invalid,{}};
  auto target=gfx::get_render_target_layout();gfx::CompiledPipeline pipeline;
  auto ref=gfx::find_pipeline(plan->material.pipeline,target,blocking);bool uber=false;
  if(!gfx::get_pipeline(ref,pipeline)){uber=true;ref=gfx::find_pipeline(plan->uberPipeline,target,blocking);if(!gfx::get_pipeline(ref,pipeline))return {MaterialStatus::Pending,{}};}
  uint64_t bytes=sizeof(ResolvedMaterial)+sizeof(SceneMaterialPlan);
  for(const auto* programs:{&plan->specializedPrograms,&plan->uberPrograms})for(const auto& p:*programs){
    if(!p)return {MaterialStatus::Invalid,{}};bytes+=sizeof(ComponentProgram)+p->writes.capacity()*sizeof(ComponentWrite)+p->literals.capacity();
  }
  for(const auto* layout:{&plan->specializedConstants,&plan->uberConstants}){
    bytes+=layout->fields.capacity()*sizeof(ConstantField);for(const auto& f:layout->fields)bytes+=f.name.capacity()+f.type.capacity();
  }
  auto charge=m_metadata.acquire(bytes);if(!charge)return {MaterialStatus::Pressure,{}};
  auto v=std::make_shared<ResolvedMaterial>();v->identity=id;v->target=target;v->pipeline=std::move(pipeline);v->textures=textures;v->uber=uber;v->charge=std::move(charge);v->plan=std::move(plan);
  return {MaterialStatus::Ready,std::move(v)};
}
BatchStatus SceneCoordinator::submit(std::unique_ptr<SceneBatch>& batch){
  require_owner();if(m_failed)return BatchStatus::Failed;
  const auto frame=gfx::scene_recording_id();
  if(!batch||!frame||batch->frame!=frame||batch->draws.empty()||batch->draws.size()>m_limits.draws)return BatchStatus::Invalid;
  if(m_frame&&m_frame!=frame){frame_end();if(m_failed)return BatchStatus::Failed;}
  const auto target=gfx::get_render_target_layout();const auto width=gfx::get_render_target_size().x;
  auto task=std::make_unique<Task>(*this);task->frame=frame;
  std::vector<u32> sizes,fogSizes;
  std::vector<std::shared_ptr<FogSlice>> newFog;
  uint64_t hits=0;
  for(const auto& d:batch->draws){
    // RL-NX (Stage90): geometry==nullptr denotes a frame-transient immediate draw bound to the frame ring.
    if(!d.material||!d.instances||d.material->identity.deviceEpoch!=m_deviceEpoch||!same_target(d.material->target,target))return BatchStatus::Invalid;
    if(d.geometry){
      if(d.geometry->source().identity.deviceEpoch!=m_deviceEpoch)return BatchStatus::Invalid;
      const auto indexBytes=d.geometry->source().indices.size();
      if(d.indexCount&&((d.indices.offset&1)||d.indices.offset>indexBytes||uint64_t(d.indexCount)*2>d.indices.size||d.indices.size>indexBytes-d.indices.offset))return BatchStatus::Invalid;
    }else if(d.indexCount&&((d.indices.offset&1)||uint64_t(d.indexCount)*2>d.indices.size))return BatchStatus::Invalid;
    const auto& material=*d.material;const auto& plan=*material.plan;
    const auto& programs=material.uber?plan.uberPrograms:plan.specializedPrograms;
    SceneDrawData out{};out.geometry=d.geometry;out.textureGroup=material.textures;out.preparedPipeline=material.pipeline;
    out.immediateData=d.immediate;out.idxRange=d.indices;out.vtxCount=d.vertices;out.indexCount=d.indexCount;out.instanceCount=d.instances;out.dstAlpha=plan.material.pipeline.dstAlpha;
    std::shared_ptr<const ViewVersion> view;
    for(size_t i=0;i<5;++i){
      const auto& input=d.components[i];const auto& p=programs[i];
      if(input.index()!=i||!component_pointer(input)||component_epoch(input)!=m_deviceEpoch||!p||size_t(p->block)!=i||p->size<16||p->size>MaxUniformSize)return BatchStatus::Invalid;
      if(i==0)view=std::get<0>(input);
      std::shared_ptr<Slice> slice;
      // RL-NX (Stage91): O(1) hash lookup on (component_pointer, program*) then reverse-scan current batch.
      const void* cp=component_pointer(input);
      const ComponentProgram* pp=p.get();
      const size_t h=(reinterpret_cast<uintptr_t>(cp)*11400714819323198485ull^reinterpret_cast<uintptr_t>(pp)*14029467366897019727ull)>>53;
      for(size_t probe=0;probe<8;++probe){
        const auto& he=m_sliceHash[(h+probe)&kSliceHashMask];
        if(he.generation!=m_sliceHashGen)break;
        if(he.compPtr==cp&&he.progPtr==pp&&he.cacheIdx<m_cache.size()){
          const auto& e=m_cache[he.cacheIdx];
          if(e&&component_pointer(e->input)==cp&&e->program.get()==pp&&e->state.load(std::memory_order_acquire)>=0){slice=e;break;}
        }
      }
      if(!slice){
        for(auto it=task->writes.rbegin();it!=task->writes.rend();++it){
          const auto& e=*it;
          if(component_pointer(e->input)==cp&&(e->program.get()==pp||e->program->equivalent(*p))&&e->state.load(std::memory_order_acquire)>=0){slice=e;break;}
        }
      }
      if(slice)++hits;
      else{auto charge=m_metadata.acquire(sizeof(Slice));if(!charge)return BatchStatus::Pressure;
        slice=std::make_shared<Slice>();slice->charge=std::move(charge);slice->input=input;slice->program=p;task->writes.push_back(slice);sizes.push_back(p->size);
      }
      task->dependencies.push_back(std::move(slice));
    }
    const auto& v=view->value;const auto& mv=std::get<1>(d.components[1])->value;
    if(mv.textureViewSizes!=std::array<f32,4>{v.renderSize[0],v.renderSize[1],v.logicalSize[0],v.logicalSize[1]})return BatchStatus::Invalid;
    if(plan.material.pipeline.shaderConfig.fogRangeEnabled&&plan.material.shader.usesFog){
      if(view->value.fogRange.size()!=width)return BatchStatus::Invalid;
      std::shared_ptr<FogSlice> fog;
      for(const auto& f:m_fog)if(f->view==view){fog=f;break;}
      if(!fog)for(const auto& f:newFog)if(f->view==view){fog=f;break;}
      if(!fog){auto charge=m_metadata.acquire(sizeof(FogSlice));if(!charge)return BatchStatus::Pressure;
        fog=std::make_shared<FogSlice>();fog->charge=std::move(charge);fog->view=view;newFog.push_back(fog);fogSizes.push_back(u32(width*sizeof(f32)));
      }task->fog.push_back(fog);
    }else task->fog.push_back({});
    task->materials.push_back(d.material);
    if(task->runs.empty()||task->runs.back().view!=view)task->runs.push_back({view,std::make_unique<std::vector<SceneDrawData>>()});
    task->runs.back().draws->push_back(std::move(out));
  }
  if(task->writes.size()>m_limits.cacheEntries||newFog.size()>m_limits.cacheEntries)return BatchStatus::Pressure;
  task->bytes=sizeof(Task)+task->writes.capacity()*sizeof(std::shared_ptr<Slice>)+task->dependencies.capacity()*sizeof(std::shared_ptr<Slice>)+task->fog.capacity()*sizeof(std::shared_ptr<FogSlice>)+task->materials.capacity()*sizeof(std::shared_ptr<const ResolvedMaterial>)+task->runs.capacity()*sizeof(Task::Run);
  for(const auto& run:task->runs)task->bytes+=sizeof(std::vector<SceneDrawData>)+run.draws->capacity()*sizeof(SceneDrawData);
  task->charge=m_metadata.acquire(task->bytes);if(!task->charge)return BatchStatus::Pressure;
  std::vector<gfx::Range> ranges,fogRanges;std::vector<ConstantSpan> spans,fogSpans;
  // RL-NX: One preflight before any mapped output/cache mutation. Never grow mapped frame buffers.
  if(!gfx::reserve_scene_blocks(sizes,fogSizes,ranges,spans,fogRanges,fogSpans))return BatchStatus::Pressure;
  m_frame=frame;
  for(size_t i=0;i<ranges.size();++i){auto& s=task->writes[i];s->range=ranges[i];s->output=spans[i];}
  for(size_t i=0;i<fogRanges.size();++i){newFog[i]->range=fogRanges[i];std::memcpy(fogSpans[i].data,newFog[i]->view->value.fogRange.data(),fogSpans[i].size);}
  size_t n=0;for(auto& run:task->runs)for(auto& out:*run.draws){for(size_t i=0;i<5;++i){const auto& s=task->dependencies[n*5+i];out.constantOffsets[i]=s->range.offset;out.constantSizes[i]=s->range.size;}if(task->fog[n])out.immediateData.fogRangeBase=task->fog[n]->range.offset/4;++n;}
  // RL-NX (Stage91): O(1) circular ring + hash index (zero vector::erase(begin()) shifts).
  for(const auto& s:task->writes){
    size_t slotIdx;
    if(m_cache.size()<m_limits.cacheEntries){slotIdx=m_cache.size();m_cache.push_back(s);}
    else{slotIdx=m_cacheCursor;m_cache[slotIdx]=s;m_cacheCursor=(m_cacheCursor+1)%m_limits.cacheEntries;}
    const void* cp=component_pointer(s->input);
    const ComponentProgram* pp=s->program.get();
    const size_t h=(reinterpret_cast<uintptr_t>(cp)*11400714819323198485ull^reinterpret_cast<uintptr_t>(pp)*14029467366897019727ull)>>53;
    size_t ins=h&kSliceHashMask;
    for(size_t probe=0;probe<8;++probe){
      const size_t idx=(h+probe)&kSliceHashMask;
      if(m_sliceHash[idx].generation!=m_sliceHashGen||(m_sliceHash[idx].compPtr==cp&&m_sliceHash[idx].progPtr==pp)){ins=idx;break;}
    }
    m_sliceHash[ins]=SliceHashEntry{cp,pp,slotIdx,m_sliceHashGen};
  }
  for(const auto& f:newFog){if(m_fog.size()==m_limits.cacheEntries)m_fog.erase(m_fog.begin());m_fog.push_back(f);}
  ++m_stats.batches;m_stats.draws+=n;m_stats.writes+=task->writes.size();m_stats.reused+=hits;m_stats.fogUploads+=newFog.size();
  batch.reset();std::unique_ptr<SceneTask> work=std::move(task);
  const auto result=m_scheduler.try_submit(work,frame);
  if(result.status==SubmitStatus::Accepted)m_last=result.ticket;
  else if(result.status==SubmitStatus::Pressure){
    // RL-NX: Drain earlier accepted work, then pure CPU native preparation on core0. No GX replay.
    if(!barrier())return BatchStatus::Failed;
    std::atomic<bool> cancel{false};bool ok=true;
    for(u32 i=0;i<work->units()&&ok;){const auto end=i+std::min(work->grain(),work->units()-i);ok=work->prepare(i,end,cancel);i=end;}
    work->commit(ok?TaskOutcome::Ready:TaskOutcome::Failed);++m_stats.synchronous;
  }else{m_failed=true;return BatchStatus::Failed;}
  return m_failed?BatchStatus::Failed:BatchStatus::Accepted;
}
bool SceneCoordinator::barrier()noexcept{require_owner();if(m_publishing)return !m_failed;if(!m_scheduler.drain_through(m_last))m_failed=true;return !m_failed;}
bool SceneCoordinator::trim_cache()noexcept{require_owner();if(!barrier())return false;m_cache.clear();m_cacheCursor=0;if(++m_sliceHashGen==0){m_sliceHash.fill({});m_sliceHashGen=1;}m_fog.clear();return true;}
void SceneCoordinator::frame_end()noexcept{require_owner();if(m_publishing)std::abort();barrier();if(m_frame)m_scheduler.close_epoch(m_frame);m_cache.clear();m_cacheCursor=0;if(++m_sliceHashGen==0){m_sliceHash.fill({});m_sliceHashGen=1;}m_fog.clear();m_frame=0;}
void SceneCoordinator::shutdown()noexcept{
  require_owner();if(m_publishing)std::abort();
  if(s_coordinator==this)s_coordinator=nullptr;
  m_scheduler.shutdown();m_cache.clear();m_cacheCursor=0;if(++m_sliceHashGen==0){m_sliceHash.fill({});m_sliceHashGen=1;}m_fog.clear();m_frame=0;m_failed=true;
}
void native_scene_shutdown()noexcept{if(NativeSceneRuntime::get())NativeSceneRuntime::on_shutdown();else if(s_coordinator)s_coordinator->shutdown();}
void native_scene_barrier()noexcept{if(NativeSceneRuntime::get())NativeSceneRuntime::on_barrier();else if(s_coordinator&&!s_coordinator->barrier())std::abort();}
void native_scene_frame_end()noexcept{if(NativeSceneRuntime::get())NativeSceneRuntime::on_frame_end();else if(s_coordinator){s_coordinator->frame_end();if(s_coordinator->failed())std::abort();}}
} // namespace aurora::gx::scene
