#include "drawcommands.h"
#include <bit>

#include <Tempest/Log>
#if defined(RGDS) && defined(__aarch64__)
#include <arm_neon.h>
#endif

#include "graphics/mesh/submesh/animmesh.h"
#include "graphics/mesh/submesh/staticmesh.h"
#include "graphics/mesh/submesh/packedmesh.h"
#include "graphics/visualobjects.h"
#include "shaders.h"

#include "gothic.h"
#include "utils/workers.h"

using namespace Tempest;

static void usesSsbo(StorageBuffer& b, const size_t desiredSz) {
  if(b.byteSize()<desiredSz || b.byteSize()>=2*desiredSz) {
    Resources::recycle(std::move(b));
    b = Resources::device().ssbo(Tempest::Uninitialized, desiredSz);
    }
  }

bool DrawCommands::DrawCmd::isForwardShading() const {
  return Material::isForwardShading(alpha);
  }

bool DrawCommands::DrawCmd::isShadowmapRequired() const {
  return Material::isShadowmapRequired(alpha);
  }

bool DrawCommands::DrawCmd::isSceneInfoRequired() const {
  return Material::isSceneInfoRequired(alpha);
  }

bool DrawCommands::DrawCmd::isTextureInShadowPass() const {
  return Material::isTextureInShadowPass(alpha);
  }

bool DrawCommands::DrawCmd::isBindless() const {
  return bucketId==uint32_t(-1);
  }

bool DrawCommands::DrawCmd::isMeshShader() const {
  if(!Shaders::options().doMeshShading)
    return false;
  if(Material::isTesselated(alpha) && type==DrawCommands::Landscape && Resources::device().properties().tesselationShader)
    return false;
  return true;
  }


DrawCommands::DrawCommands(VisualObjects& owner, DrawBuckets& buckets, DrawClusters& clusters, const SceneGlobals& scene)
    : owner(owner), buckets(buckets), clusters(clusters), scene(scene), vsmSupported(Shaders::isVsmSupported()) {
  for(uint8_t v=0; v<SceneGlobals::V_Count; ++v) {
    views[v].viewport = SceneGlobals::VisCamera(v);
    }

  if(vsmSupported) {
    Tempest::DispatchIndirectCommand cmd = {2000,1,1};
    vsmIndirectCmd = Resources::device().ssbo(&cmd, sizeof(cmd));
    }
  // vsmSwrImage = Resources::device().image2d(TextureFormat::R16,  4096, 4096);
  // vsmSwrImage = Resources::device().image2d(TextureFormat::R32U, 4096, 4096);
  }

DrawCommands::~DrawCommands() {
  }

bool DrawCommands::isViewEnabled(SceneGlobals::VisCamera viewport) const {
#ifdef RGDS
  if(viewport==SceneGlobals::V_HiZ) return false;
#endif
  if(viewport==SceneGlobals::V_Vsm && !(vsmSupported && scene.vsmEnabled))
    return false;
  if(viewport==SceneGlobals::V_Shadow0 && scene.shadowMap[0]->size()==Size(1,1))
    return false;
  if(viewport==SceneGlobals::V_Shadow1 && scene.shadowMap[1]->size()==Size(1,1))
    return false;
  return true;
  }

void DrawCommands::setBindings(Tempest::Encoder<CommandBuffer>& cmd, const DrawCmd& cx, SceneGlobals::VisCamera v) {
  static const DrawBuckets::Bucket nullBk;

  const auto  bId = cx.bucketId;
  const auto& bx  = cx.isBindless() ? nullBk : buckets.buckets()[bId];

  cmd.setBinding(L_Scene,    scene.uboGlobal[v]);
#ifdef RGDS
  cmd.setBinding(L_Payload, framePayload[frameId]);
#else
  cmd.setBinding(L_Payload, views[v].visClusters);
#endif
  cmd.setBinding(L_Instance, owner.instanceSsbo());
  cmd.setBinding(L_Bucket,   buckets.ssbo());

  if(cx.isBindless()) {
    cmd.setBinding(L_Ibo, buckets.ibo());
    cmd.setBinding(L_Vbo, buckets.vbo());
    }
  else if(bx.staticMesh!=nullptr) {
#ifndef RGDS
    cmd.setBinding(L_Ibo, bx.staticMesh->ibo8);
#endif
    cmd.setBinding(L_Vbo, bx.staticMesh->vbo);
    }
  else {
#ifndef RGDS
    cmd.setBinding(L_Ibo, bx.animMesh->ibo8);
#endif
    cmd.setBinding(L_Vbo, bx.animMesh->vbo);
    }

  if(v==SceneGlobals::V_Main || cx.isTextureInShadowPass()) {
    if(cx.isBindless()) {
      cmd.setBinding(L_Diffuse, buckets.textures());
      }
    else if(bx.mat.hasFrameAnimation()) {
      uint64_t timeShift = 0;
      auto     frame     = size_t((timeShift+scene.tickCount)/bx.mat.texAniFPSInv);
      auto*    t         = bx.mat.frames[frame%bx.mat.frames.size()];
      cmd.setBinding(L_Diffuse, *t);
      }
    else {
      cmd.setBinding(L_Diffuse, *bx.mat.tex);
      }
    auto smp = SceneGlobals::isShadowView(v) ? Sampler::trillinear() : Sampler::anisotrophy();
    cmd.setBinding(L_Sampler, smp);
    }

  if(v==SceneGlobals::V_Main && cx.isShadowmapRequired()) {
    cmd.setBinding(L_Shadow0, *scene.shadowMap[0], Resources::shadowSampler());
    cmd.setBinding(L_Shadow1, *scene.shadowMap[1], Resources::shadowSampler());
    }

  if(cx.type==Morph && cx.isBindless()) {
    cmd.setBinding(L_MorphId,  buckets.morphId());
    cmd.setBinding(L_Morph,    buckets.morph());
    }
  else if(cx.type==Morph && bx.staticMesh!=nullptr) {
    cmd.setBinding(L_MorphId,  *bx.staticMesh->morph.index);
    cmd.setBinding(L_Morph,    *bx.staticMesh->morph.samples);
    }

  if(v==SceneGlobals::V_Main && cx.isSceneInfoRequired()) {
    cmd.setBinding(L_SceneClr, *scene.sceneColor, Sampler::bilinear(ClampMode::MirroredRepeat));
    cmd.setBinding(L_GDepth,   *scene.sceneDepth, Sampler::nearest (ClampMode::MirroredRepeat));
    }

  if(v==SceneGlobals::V_Vsm) {
    cmd.setBinding(L_CmdOffsets, views[v].indirectCmd);
    cmd.setBinding(L_VsmPages,   *scene.vsmPageList);
    cmd.setBinding(L_Lights,     *scene.lights);
    }
  }

uint16_t DrawCommands::commandId(const Material& m, Type type, uint32_t bucketId) {
  const bool bindlessSys = Shaders::options().doBindless;
  const bool bindless    = bindlessSys && !m.hasFrameAnimation();

  auto pMain    = Shaders::inst().materialPipeline(m, type, Shaders::T_Main,   bindless);
  auto pShadow  = Shaders::inst().materialPipeline(m, type, Shaders::T_Shadow, bindless);
  auto pVsm     = Shaders::inst().materialPipeline(m, type, Shaders::T_Vsm,    bindless);
  auto pHiZ     = Shaders::inst().materialPipeline(m, type, Shaders::T_Depth,  bindless);
  if(pMain==nullptr && pShadow==nullptr && pHiZ==nullptr)
    return uint16_t(-1);

  for(size_t i=0; i<cmd.size(); ++i) {
    if(cmd[i].pMain!=pMain || cmd[i].pShadow!=pShadow || cmd[i].pHiZ!=pHiZ)
      continue;
    if(!bindless && cmd[i].bucketId!=bucketId)
      continue;
    return uint16_t(i);
    }

  auto ret = uint16_t(cmd.size());

  DrawCmd cx;
  cx.pMain       = pMain;
  cx.pShadow     = pShadow;
  cx.pVsm        = pVsm;
  cx.pHiZ        = pHiZ;
  cx.bucketId    = bindless ? 0xFFFFFFFF : bucketId;
  cx.type        = type;
  cx.alpha       = m.alpha;
  cmd.push_back(std::move(cx));
  cmdDurtyBit = true;
  return ret;
  }

void DrawCommands::addClusters(uint16_t cmdId, uint32_t meshletCount) {
  cmdDurtyBit = true;
  cmd[cmdId].maxPayload += meshletCount;
  }

#ifdef RGDS
// The frame slot has finished on the GPU before prepareMainView is called.
// Keep depth from the opaque pass, before translucent surfaces and the UI.
void DrawCommands::captureDepth(Encoder<CommandBuffer>& enc) {
  auto& history = depth[frameId];
  const auto& image = *scene.zbuffer;
  if(image.format()!=TextureFormat::Depth32F || image.w()%8!=0 || image.h()%8!=0)
    return;
  const size_t bytes = image.w()*image.h()*sizeof(float);
  if(history.buffer.byteSize()!=bytes)
    history.buffer = Resources::device().ssbo(BufferHeap::Readback,Uninitialized,bytes);
  history.width = image.w();
  history.height = image.h();
  history.view = scene.frustrum[SceneGlobals::V_Main].mat;
  history.origin = scene.originLwc;
  enc.setFramebuffer({});
  enc.copy(image,0,history.buffer,0);
  }

bool DrawCommands::prepareDepth(const Frustrum& frustum) {
  const auto& history = depth[frameId];
  if(history.width!=frustum.width || history.height!=frustum.height || history.width==0)
    return false;
  // Project into the old view, so a turn only exposes new objects near
  // the edge. A camera cut or large translation invalidates the history.
  const float movementSq = (history.origin-scene.originLwc).quadLength();
  if(movementSq>100.f*100.f)
    return false;
  cameraTravel = std::sqrt(movementSq);

  depthPixels.resize(history.width*history.height);
  Resources::device().readBytes(history.buffer,depthPixels.data(),history.buffer.byteSize());
  const uint32_t width = history.width/8, height = history.height/8;
  depthTiles.resize(width*height);
  for(uint32_t y=0; y<height; ++y) {
    for(uint32_t x=0; x<width; ++x) {
      const auto* p = depthPixels.data()+8*(width*8*y+x);
#if defined(__aarch64__)
      auto largest = vdupq_n_f32(0);
      for(uint32_t j=0; j<8; ++j) {
        largest = vmaxq_f32(largest,vmaxq_f32(vld1q_f32(p),vld1q_f32(p+4)));
        p += history.width;
        }
      depthTiles[y*width+x] = vmaxvq_f32(largest);
#else
      float largest = 0;
      for(uint32_t j=0; j<8; ++j) {
        largest = std::max(largest,*std::max_element(p,p+8));
        p += history.width;
        }
      depthTiles[y*width+x] = largest;
#endif
      }
    }
  return true;
  }

bool DrawCommands::occluded(const Vec3& pos, float radius) const {
  const auto& history = depth[frameId];
  float x,y,z,w;
  history.view.project(pos.x,pos.y,pos.z,1,x,y,z,w);
  // Include the swept camera position when checking the previous depth.
  radius += cameraTravel;
  const float closest = w-radius;
  if(closest<600.f || radius>0.45f*w)
    return false;
  const float invW = 1.f/w;
  x *= invW;
  y *= invW;
  const auto& projection = scene.proj;
  // Project the tangent rays of the swept sphere. For each axis the two
  // extrema solve (slope*w - axis)^2 = radius^2*(1 + slope^2).
  const float q = radius*invW;
  const float k = 1.f/(1.f-q*q);
  const auto extent = [&](float center, float focal) {
    return q*k*std::sqrt(center*center+focal*focal*(1.f-q*q));
    };
  const float rx = extent(x,projection[0][0]);
  const float ry = extent(y,projection[1][1]);
  x *= k;
  y *= k;
  // Only use the old depth if the entire expanded rectangle was onscreen.
  // Check partial edge tiles against their pixels to avoid treating a
  // background pixel outside the projected sphere as a visible opening.
  const int width = int(history.width), height = int(history.height);
  const int left = int(std::floor((x-rx+1)*width*0.5f))-3;
  const int right = int((x+rx+1)*width*0.5f)+3;
  const int top = int(std::floor((y-ry+1)*height*0.5f))-3;
  const int bottom = int((y+ry+1)*height*0.5f)+3;
  if(left<0 || top<0 || right>=width || bottom>=height)
    return false;

  const float limit = projection[2][2]+projection[3][2]/(closest-150.f);
  for(int j=top/8; j<=bottom/8; ++j) {
    for(int i=left/8; i<=right/8; ++i) {
      if(depthTiles[j*(width/8)+i]<limit)
        continue;
      const int x0 = std::max(left,i*8), x1 = std::min(right,i*8+7);
      const int y0 = std::max(top,j*8), y1 = std::min(bottom,j*8+7);
      if(x1-x0==7 && y1-y0==7)
        return false;
      for(int py=y0; py<=y1; ++py)
        for(int px=x0; px<=x1; ++px)
          if(!(depthPixels[py*width+px]<limit))
            return false;
      }
    }
  return true;
  }

// The G52 has no bindless material path. Cull on the CPU so that materials
// with no visible instances need neither descriptor updates nor draw calls.
void DrawCommands::prepareMainView(uint8_t fId) {
  frameId = fId;
  if(cmdDurtyBit) {
    for(auto& old:lastPayload)
      old.clear();
    cmdDurtyBit = false;
    ord.resize(cmd.size());
    for(size_t i=0; i<cmd.size(); ++i)
      ord[i] = &cmd[i];
    std::sort(ord.begin(), ord.end(), [](const DrawCmd* a, const DrawCmd* b) {
      return a->alpha < b->alpha;
      });
    }

  for(auto& draw : cmd)
    draw.visibleCount = 0;
  const auto& frustum = scene.frustrum[SceneGlobals::V_Main];
  const bool useDepth = prepareDepth(frustum);
#if defined(__aarch64__)
  // Test the four side planes together. Most clusters fail here, so
  // keep the near/far tests off the hot path for rejected objects.
  const auto sides = vld4q_f32(&frustum.f[0][0]);
  const auto visible = [&](const DrawClusters::Cluster& c) {
    auto d = vfmaq_n_f32(sides.val[3], sides.val[0], c.pos.x);
    d = vfmaq_n_f32(d, sides.val[1], c.pos.y);
    d = vfmaq_n_f32(d, sides.val[2], c.pos.z);
    if(vminvq_f32(d)<=-c.r)
      return false;
    for(size_t i=4; i<6; ++i) {
      const auto& plane = frustum.f[i];
      if(plane[0]*c.pos.x + plane[1]*c.pos.y + plane[2]*c.pos.z + plane[3]<=-c.r)
        return false;
      }
    return true;
    };
#else
  const auto visible = [&](const DrawClusters::Cluster& c) {
    return frustum.testPoint(c.pos, c.r);
    };
#endif
  // Workers only read the world and write to their own lists. Accumulate
  // draw counts on the render thread in the original cluster order.
  const auto& materials = buckets.buckets();
  const size_t parts = clusters.size()<8192 ? 1 : visibleClusters.size();
  Workers::parallelTasks(parts,[&](size_t part) {
    auto& list = visibleClusters[part];
    list.clear();
    const size_t first = clusters.size()*part/parts;
    const size_t last = clusters.size()*(part+1)/parts;
    for(size_t i=first; i<last; ++i) {
      const auto& cluster = clusters[i];
      if(cluster.r<=0 || !visible(cluster)) {
        i += cluster.childCount;
        continue;
        }
      if(cluster.childCount!=0)
        continue;
      const auto type = cmd[cluster.commandId].type;
      if(useDepth && (type==Static || type==Landscape) && occluded(cluster.pos,cluster.r))
        continue;
      // Distant actors may be behind buildings. Expand the sphere to
      // cover pose changes and the two frames of motion since the sample.
      if(useDepth && (type==Animated || type==Movable || type==Morph) &&
         occluded(cluster.pos,cluster.r+100.f))
        continue;
      if(type==Static && cluster.r<100.f && materials[cluster.bucketId].staticMesh->bbox.rConservative<100.f) {
        const float distanceSq = (cluster.pos-scene.originLwc).quadLength();
        if(distanceSq>3000.f*3000.f && cluster.r*cluster.r*100.f*100.f<distanceSq)
          continue;
        }
      list.push_back(uint32_t(i));
      }
    });
  for(size_t part=0; part<parts; ++part) {
    for(auto i:visibleClusters[part]) {
      const auto& cluster = clusters[i];
      cmd[cluster.commandId].visibleCount += cluster.meshletCount;
      }
    }

  maxPayload = 0;
  for(auto& draw : cmd) {
    draw.firstPayload = uint32_t(maxPayload);
    maxPayload += draw.visibleCount;
    draw.visibleCount = 0;
    }
  payload.resize(maxPayload);
  for(size_t part=0; part<parts; ++part)
  for(auto i : visibleClusters[part]) {
    const auto& cluster = clusters[i];
    auto& draw = cmd[cluster.commandId];
    for(uint32_t m=0; m<cluster.meshletCount; ++m) {
      payload[draw.firstPayload + draw.visibleCount] = {
        cluster.instanceId, cluster.firstMeshlet+m, cluster.bucketId, 0
        };
      ++draw.visibleCount;
      }
    }
  if(payload.empty())
    return;
  // Both buffers and the ranges are owned by the completed frame slot.
  // Instance transforms update separately and do not affect the indices.
  if(payload==lastPayload[fId])
    return;
  lastPayload[fId] = payload;
  // A turn can reveal more meshes on every frame. Grow in steps so we
  // don't allocate a Vulkan buffer for each small increase in visibility.
  const size_t capacity = std::bit_ceil(payload.size());
  if(indices.size()<capacity*PackedMesh::MaxInd)
    indices.resize(capacity*PackedMesh::MaxInd);
  uint32_t written = 0;
  for(auto& draw:cmd) {
    if(draw.visibleCount==0)
      continue;
    const auto& bucket = materials[draw.bucketId];
    const auto& src = bucket.staticMesh!=nullptr ? bucket.staticMesh->meshletIndices : bucket.animMesh->meshletIndices;
    auto& range = draw.ranges[fId];
    range.offset = written;
    for(uint32_t i=0; i<draw.visibleCount; ++i) {
      const uint32_t meshlet = payload[draw.firstPayload+i][1];
      const auto* data = src.data()+meshlet*(PackedMesh::MaxInd+1);
      const uint32_t count = data[PackedMesh::MaxInd];
      const uint32_t base = i*PackedMesh::MaxVert;
      auto* dst = indices.data()+written;
      uint32_t j = 0;
#if defined(__aarch64__)
      // Each source meshlet has a full 192 byte slot. The unused tail of
      // the last vector is overwritten by the next meshlet.
      const auto offset = vdupq_n_u32(base);
      for(; j<count; j+=16) {
        const auto bytes = vld1q_u8(data+j);
        const auto lo = vmovl_u8(vget_low_u8(bytes));
        const auto hi = vmovl_high_u8(bytes);
        vst1q_u32(dst+j,    vaddw_u16(offset,vget_low_u16(lo)));
        vst1q_u32(dst+j+4,  vaddw_high_u16(offset,lo));
        vst1q_u32(dst+j+8,  vaddw_u16(offset,vget_low_u16(hi)));
        vst1q_u32(dst+j+12, vaddw_high_u16(offset,hi));
        }
#else
      for(; j<count; ++j)
        dst[j] = base+data[j];
#endif
      written += count;
      }
    range.count = written-range.offset;
    }
  auto& indexBuffer = frameIndices[fId];
  if(indexBuffer.size()<written)
    indexBuffer = Resources::device().ibo(BufferHeap::Upload, indices);
  else
    indexBuffer.update(indices.data(),0,written*sizeof(uint32_t));
  auto& buffer = framePayload[fId];
  if(buffer.byteSize()<payload.size()*sizeof(payload[0]))
    buffer = Resources::device().ssbo(BufferHeap::Upload, Uninitialized, capacity*sizeof(payload[0]));
  buffer.update(payload);
  }

bool DrawCommands::hasVisible(Material::AlphaFunc alpha) const {
  return std::any_of(cmd.begin(),cmd.end(),[alpha](const DrawCmd& draw) {
    return draw.alpha==alpha && draw.visibleCount>0;
    });
  }
#endif

void DrawCommands::commit(Encoder<CommandBuffer>& enc) {
  bool cmdChg = false;
  for(auto& v:views) {
    if(isViewEnabled(v.viewport)) {
      cmdChg |= (v.indirectCmd.byteSize() != sizeof(IndirectCmd)*cmd.size());
      } else {
      Resources::recycle(std::move(v.indirectCmd));
      Resources::recycle(std::move(v.visClusters));
      Resources::recycle(std::move(v.vsmClusters));
      }
    }

  if(!cmdDurtyBit && !cmdChg)
    return;
  cmdDurtyBit = false;

  ord.resize(cmd.size());
  for(size_t i=0; i<cmd.size(); ++i)
    ord[i] = &cmd[i];
  std::sort(ord.begin(), ord.end(), [](const DrawCmd* l, const DrawCmd* r){
    return l->alpha < r->alpha;
    });

  size_t totalPayload = 0;
  bool   layChg       = false;
  for(auto& i:cmd) {
    layChg |= (i.firstPayload != uint32_t(totalPayload));
    i.firstPayload = uint32_t(totalPayload);
    totalPayload  += i.maxPayload;
    }

  totalPayload = (totalPayload + 0xFF) & ~size_t(0xFF);
  this->maxPayload = totalPayload;

  if(!cmdChg && !layChg) {
    return;
    }

  std::vector<IndirectCmd> cx(cmd.size());
  for(size_t i=0; i<cmd.size(); ++i) {
    auto mesh = cmd[i].isMeshShader();

    cx[i].vertexCount   = PackedMesh::MaxInd;
    cx[i].writeOffset   = cmd[i].firstPayload;
    cx[i].firstVertex   = mesh ? 1 : 0;
    cx[i].firstInstance = mesh ? 1 : 0;
    }

  auto& device = Resources::device();
  for(auto& v:views) {
    if(!isViewEnabled(v.viewport))
      continue;
    if(v.indirectCmd.byteSize() != sizeof(IndirectCmd)*cmd.size()) {
      Resources::recycle(std::move(v.indirectCmd));
      v.indirectCmd = device.ssbo(cx.data(), sizeof(IndirectCmd)*cx.size());
      }
    else if(layChg) {
      auto staging = device.ssbo(BufferHeap::Upload, cx.data(), sizeof(IndirectCmd)*cx.size());

      enc.setBinding(0, v.indirectCmd);
      enc.setBinding(1, staging);
      enc.setPipeline(Shaders::inst().copyBuf);
      enc.dispatchThreads(staging.byteSize()/sizeof(uint32_t));

      Resources::recycle(std::move(staging));
      }
    }
  }

void DrawCommands::visibilityPass(Encoder<CommandBuffer>& cmd, int pass) {
  static bool freeze = false;
  if(freeze)
    return;

  cmd.setFramebuffer({});
  if(pass==0) {
    for(auto& v:views) {
      if(this->cmd.empty())
        continue;
      if(!isViewEnabled(v.viewport))
        continue;
      const uint32_t isMeshShader = (Shaders::options().doMeshShading ? 1 : 0);
      cmd.setBinding(T_Indirect, v.indirectCmd);
      cmd.setPushData(&isMeshShader, sizeof(isMeshShader));
      cmd.setPipeline(Shaders::inst().clusterInit);
      cmd.dispatchThreads(this->cmd.size());
      }
    }

  for(uint8_t v=0; v<SceneGlobals::V_Count; ++v) {
    const auto viewport = SceneGlobals::VisCamera(v);
    if(viewport==SceneGlobals::V_HiZ && pass!=0)
      continue;
    if(viewport!=SceneGlobals::V_HiZ && pass==0)
      continue;
    if(viewport==SceneGlobals::V_Vsm)
      continue;
    if(!isViewEnabled(viewport))
      continue;

    auto& view = views[viewport];

    const size_t visClustersSz = maxPayload*sizeof(uint32_t)*4;
    usesSsbo(view.visClusters, visClustersSz);

    struct Push { uint32_t firstMeshlet; uint32_t meshletCount; float znear; } push = {};
    push.firstMeshlet = 0;
    push.meshletCount = uint32_t(clusters.size());
    push.znear        = scene.znear;

    auto* pso = &Shaders::inst().visibilityPassSh;
#ifndef RGDS
    if(viewport==SceneGlobals::V_Main)
      pso = &Shaders::inst().visibilityPassHiZ;
    else if(viewport==SceneGlobals::V_HiZ)
      pso = &Shaders::inst().visibilityPassHiZCr;
#endif

    cmd.setBinding(T_Scene,    scene.uboGlobal[viewport]);
    cmd.setBinding(T_Payload,  view.visClusters);
    cmd.setBinding(T_Instance, owner.instanceSsbo());
    cmd.setBinding(T_Bucket,   buckets.ssbo());
    cmd.setBinding(T_Indirect, view.indirectCmd);
    cmd.setBinding(T_Clusters, clusters.ssbo());
    cmd.setBinding(T_HiZ,      *scene.hiZ);
    cmd.setPushData(push);
    cmd.setPipeline(*pso);
    cmd.dispatchThreads(push.meshletCount);
    }
  }

void DrawCommands::visibilityVsm(Encoder<CommandBuffer>& cmd) {
  auto& shaders = Shaders::inst();

  auto& view = views[SceneGlobals::V_Vsm];
  const size_t vsmMax = 1024*1024*4*4; // arbitrary: ~1k clusters per page
  const size_t visClustersSz = vsmMax*sizeof(uint32_t)*4;

  usesSsbo(view.vsmClusters, visClustersSz);
  usesSsbo(view.visClusters, visClustersSz);

  struct Push { uint32_t meshletCount; } push = {};
  push.meshletCount = uint32_t(clusters.size());

  cmd.setBinding(T_Scene,    scene.uboGlobal[SceneGlobals::V_Vsm]);
  cmd.setBinding(T_Payload,  view.vsmClusters); //unsorted clusters
  cmd.setBinding(T_Instance, owner.instanceSsbo());
  cmd.setBinding(T_Bucket,   buckets.ssbo());
  cmd.setBinding(T_Indirect, view.indirectCmd);
  cmd.setBinding(T_Clusters, clusters.ssbo());
  cmd.setBinding(T_Lights,   *scene.lights);
  cmd.setBinding(T_HiZ,      *scene.vsmPageHiZ);
  cmd.setBinding(T_VsmPages, *scene.vsmPageList);
  cmd.setBinding(9,          scene.vsmDbg);
  cmd.setPushData(&push, sizeof(push));
  cmd.setPipeline(shaders.vsmVisibilityPass);
  cmd.dispatchThreads(push.meshletCount, size_t(scene.vsmPageTbl->d() + 1));

  cmd.setBinding(1, view.vsmClusters);
  cmd.setBinding(2, view.visClusters);
  cmd.setBinding(3, view.indirectCmd);
  cmd.setBinding(4, *scene.vsmPageList);
  cmd.setBinding(5, vsmIndirectCmd);
  cmd.setPipeline(shaders.vsmPackDraw0);
  cmd.dispatch(1);

  cmd.setBinding(1, view.vsmClusters);
  cmd.setBinding(2, view.visClusters);
  cmd.setBinding(3, view.indirectCmd);
  cmd.setBinding(4, *scene.vsmPageList);
  cmd.setPipeline(shaders.vsmPackDraw1);
  cmd.dispatch(8096); // TODO: indirect
  // cmd.dispatchIndirect(vsmIndirectCmd, 0);
  }

void DrawCommands::drawVsm(Tempest::Encoder<Tempest::CommandBuffer>& cmd) {
  // return;
  struct Push { uint32_t commandId; } push = {};

  auto  viewId = SceneGlobals::V_Vsm;
  auto& view   = views[viewId];

  for(size_t i=0; i<ord.size(); ++i) {
    auto& cx = *ord[i];
    if(cx.alpha!=Material::Solid && cx.alpha!=Material::AlphaTest)
      continue;
    if(cx.pVsm==nullptr)
      continue;

    auto id  = size_t(std::distance(this->cmd.data(), &cx));
    push.commandId = uint32_t(id);

    // cmd.setUniforms(*cx.pVsm, desc[viewId], &push, sizeof(push));
    setBindings(cmd, cx, viewId);
    cmd.setPushData(push);
    cmd.setPipeline(*cx.pVsm);
    if(cx.isMeshShader())
      cmd.dispatchMeshIndirect(view.indirectCmd, sizeof(IndirectCmd)*id + sizeof(uint32_t)); else
      cmd.drawIndirect(view.indirectCmd, sizeof(IndirectCmd)*id);
    }

  if(false) {
    struct Push { uint32_t meshletCount; } push = {};
    push.meshletCount = uint32_t(clusters.size());

    cmd.setFramebuffer({});
    cmd.setBinding(0, *scene.vsmPageData);
    cmd.setBinding(1, scene.uboGlobal[SceneGlobals::V_Vsm]);
    cmd.setBinding(2, *scene.vsmPageList);
    cmd.setBinding(3, clusters.ssbo());
    cmd.setBinding(4, owner.instanceSsbo());
    cmd.setBinding(5, buckets.ibo());
    cmd.setBinding(6, buckets.vbo());
    cmd.setBinding(7, buckets.textures());
    cmd.setBinding(8, Sampler::bilinear());
    cmd.setPushData(&push, sizeof(push));
    cmd.setPipeline(Shaders::inst().vsmRendering);
    // const auto sz = Shaders::inst().vsmRendering.workGroupSize();
    cmd.dispatch(1024u);
    }
  }

void DrawCommands::drawHiZ(Tempest::Encoder<Tempest::CommandBuffer>& cmd) {
  // return;
  struct Push { uint32_t firstMeshlet; uint32_t meshletCount; } push = {};

  auto  viewId = SceneGlobals::V_HiZ;
  auto& view   = views[viewId];

  for(size_t i=0; i<ord.size(); ++i) {
    auto& cx = *ord[i];
    if(cx.alpha!=Material::Solid && cx.alpha!=Material::AlphaTest)
      continue;
    if(cx.type!=Landscape && cx.type!=Static)
      continue;
    if(cx.pHiZ==nullptr)
      continue;

    auto id  = size_t(std::distance(this->cmd.data(), &cx));
    push.firstMeshlet = cx.firstPayload;
    push.meshletCount = cx.maxPayload;

    setBindings(cmd, cx, viewId);
    cmd.setPushData(push);
    cmd.setPipeline(*cx.pHiZ);
    if(cx.isMeshShader())
      cmd.dispatchMeshIndirect(view.indirectCmd, sizeof(IndirectCmd)*id + sizeof(uint32_t)); else
      cmd.drawIndirect(view.indirectCmd, sizeof(IndirectCmd)*id);
    }
  }

void DrawCommands::drawCommon(Tempest::Encoder<Tempest::CommandBuffer>& cmd, SceneGlobals::VisCamera viewId, Material::AlphaFunc func) {
  struct Push { uint32_t firstMeshlet; uint32_t meshletCount; } push = {};

  auto b = std::lower_bound(ord.begin(), ord.end(), func, [](const DrawCmd* l, Material::AlphaFunc f){
    return l->alpha < f;
    });
  auto e = std::upper_bound(ord.begin(), ord.end(), func, [](Material::AlphaFunc f, const DrawCmd* r){
    return f < r->alpha;
    });

#ifndef RGDS
  auto& view = views[viewId];
#endif
  for(auto i=b; i!=e; ++i) {
    auto& cx = **i;
    if(cx.alpha!=func)
      continue;

#ifdef RGDS
    if(cx.visibleCount==0)
      continue;
#else
    if(cx.maxPayload==0)
      continue;
#endif

    const RenderPipeline* pso = nullptr;
    switch(viewId) {
      case SceneGlobals::V_Shadow0:
      case SceneGlobals::V_Shadow1:
      case SceneGlobals::V_Vsm:
        pso = cx.pShadow;
        break;
      case SceneGlobals::V_Main:
        pso = cx.pMain;
        break;
      case SceneGlobals::V_HiZ:
      case SceneGlobals::V_Count:
        break;
      }
    if(pso==nullptr)
      continue;

    push.firstMeshlet = cx.firstPayload;
    push.meshletCount = cx.maxPayload;

    setBindings(cmd, cx, viewId);
    cmd.setPushData(push);
    cmd.setPipeline(*pso);
#ifdef RGDS
    const auto& range = cx.ranges[frameId];
    cmd.draw(nullptr, frameIndices[frameId], range.offset, range.count);
#else
    auto id = size_t(std::distance(this->cmd.data(), &cx));
    if(cx.isMeshShader())
      cmd.dispatchMeshIndirect(view.indirectCmd, sizeof(IndirectCmd)*id + sizeof(uint32_t)); else
      cmd.drawIndirect(view.indirectCmd, sizeof(IndirectCmd)*id);
#endif
    }
  }
