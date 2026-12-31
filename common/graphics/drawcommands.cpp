#include "drawcommands.h"
#if defined(RGDS)
#include "qa.h"
#include "depthtiles.h"
namespace Qa = Rgds::Qa;
#endif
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
#if defined(RGDS_QA)
    else if((Qa::current.mode==Qa::Mode::Swatch && cx.alpha==Material::Solid) ||
            (Qa::current.mode==Qa::Mode::Texel && cx.qaOpaque)) {
      cmd.setBinding(L_Diffuse, Resources::fallbackTexture());
      }
#endif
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
#if defined(RGDS_QA)
    if(Qa::current.mode==Qa::Mode::Trilinear)
      smp = Sampler::trillinear();
    if(Qa::current.mode==Qa::Mode::Bilinear)
      smp = Sampler::bilinear();
    if(Qa::current.mode==Qa::Mode::Nearest)
      smp = Sampler::nearest();
#endif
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
#if defined(RGDS)
  const bool regular = (m.alpha==Material::Solid || m.alpha==Material::AlphaTest) && type!=Pfx && !m.isGhost;
#if defined(RGDS_QA)
  if(regular)
    cx.pSimple = Shaders::inst().materialPipeline(m, type, Shaders::T_Simple, bindless);
#endif
  // Use early depth tests only when all source texels are fully opaque.
  if((Qa::enabled("inspect") || Qa::enabled("early")) && regular && !bindless && !m.hasFrameAnimation())
    cx.qaOpaque = Resources::qaOpaque(m.tex);
  // The same texture and alpha test apply. Only constant UV offsets and
  // alpha weights can bypass the material load in the fragment stage.
  if(regular && !bindless && !m.hasUvAnimation() && m.alphaWeight==1.f &&
     !(type==Landscape && m.alpha==Material::Solid))
    cx.pPlain = Shaders::inst().materialPipeline(m, type, Shaders::T_Plain, false);
  if(cx.pPlain && cx.qaOpaque && m.alpha==Material::AlphaTest && !m.isTesselated()) {
    cx.pEarly = Shaders::inst().materialPipeline(m, type, Shaders::T_Early, false);
    if(type!=Landscape)
      cx.pEarlyRows = Shaders::inst().materialPipeline(m, type, Shaders::T_EarlyRows, false);
    }
  if(regular && !bindless && !m.isTesselated()) {
    if(type!=Landscape) {
      cx.pRows = Shaders::inst().materialPipeline(m, type, Shaders::T_Rows, false);
      if(cx.pPlain)
        cx.pRowsPlain = Shaders::inst().materialPipeline(m, type, Shaders::T_RowsPlain, false);
      }
    }
  if(m.alpha==Material::Water && type==Landscape) {
    cx.pShift = Shaders::inst().materialPipeline(m, type, Shaders::T_Shift, bindless);
    cx.pClip = Shaders::inst().materialPipeline(m, type, Shaders::T_Clip, bindless);
    cx.pEdge  = Shaders::inst().materialPipeline(m, type, Shaders::T_Edge, bindless);
    }
#endif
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

void DrawCommands::prefetchDepth(uint8_t fId) {
  if(depth[fId].width!=0 && !frozenDepth)
    depthReader.start(fId, [this](int id) { buildDepth(depth[id]); });
  }

bool DrawCommands::prepareDepth(const Frustrum& frustum) {
  const auto& history = depth[frameId];
  const auto prepared = depthReader.wait();
  if(frozenDepth)
    return true;
  if(history.width!=frustum.width || history.height!=frustum.height || history.width==0)
    return false;
  // Project into the old view, so a turn only exposes new objects near
  // the edge. A camera cut or large translation invalidates the history.
  const float movementSq = (history.origin-scene.originLwc).quadLength();
  if(movementSq>100.f*100.f)
    return false;
  cameraTravel = std::sqrt(movementSq);

#if defined(RGDS_QA)
  // Freeze only after all depth slots contain the same camera.
  frozenDepth = Qa::current.sample>=0;
#endif
  if(prepared!=frameId)
    buildDepth(history);
#if defined(RGDS_QA)
  Qa::current.depthRead = depthRead;
  Qa::current.depthReduce = depthReduce;
  Qa::current.depthAsync = prepared==frameId;
#endif
  return true;
  }

void DrawCommands::buildDepth(const DepthHistory& history) {
#if defined(RGDS_QA)
  const auto begin = Qa::micros();
#endif
  const uint32_t width = history.width/8, height = history.height/8;
  depthPixels.resize(history.width*history.height);
  depthTiles.resize(width*height);
  static const bool copy  = Qa::enabled("depthcopy");
  static const bool scan  = Qa::enabled("depthrow");
  static const bool check = Qa::enabled("check_depth");
  bool reduced = false;
  if(copy && history.width%32==0) {
    Qa::DepthCopy active(depthPixels.data(), depthTiles.data(), history.width, history.height, check);
    Resources::device().readBytes(history.buffer,depthPixels.data(),history.buffer.byteSize());
    reduced = active.done;
    } else {
    Resources::device().readBytes(history.buffer,depthPixels.data(),history.buffer.byteSize());
    }
#if defined(RGDS_QA)
  const auto read = Qa::micros();
  depthRead = read-begin;
#endif
  if(scan && !reduced && history.width%32==0) {
    Qa::scanDepth<false>(depthPixels.data(), nullptr, depthTiles.data(), history.width, history.height);
    reduced = true;
    }
  std::vector<float> comparison;
  if(reduced) {
#if defined(RGDS_QA)
    depthReduce = Qa::micros()-read;
#endif
    if(!check)
      return;
    comparison = depthTiles;
    } else if(check) {
    throw std::logic_error("QA depth path inactive");
    }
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
#if defined(RGDS_QA)
  depthReduce = Qa::micros()-read;
#endif
  if(check && comparison!=depthTiles)
    throw std::logic_error("QA depth tile mismatch");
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
  static const bool active = Qa::enabled("active");
  if(cmdDurtyBit) {
    haveKeys = false;
    for(auto& old:lastPayload)
      old.clear();
    cmdDurtyBit = false;
    ord.resize(cmd.size());
    for(size_t i=0; i<cmd.size(); ++i)
      ord[i] = &cmd[i];
    std::sort(ord.begin(), ord.end(), [](const DrawCmd* a, const DrawCmd* b) {
      return a->alpha < b->alpha;
      });
    if(active) {
      visibleIds.clear();
      for(auto& history:prior)
        history.clear();
      for(size_t i=0; i<ord.size(); ++i) {
        ord[i]->order = uint16_t(i);
        ord[i]->visibleCount = 0;
        }
      }
    }

  if(!active)
    for(auto& draw : cmd)
      draw.visibleCount = 0;
  const auto& frustum = scene.frustrum[SceneGlobals::V_Main];
  auto&      q     = Qa::current;
#if defined(RGDS_QA)
  const auto start = Qa::micros();
  q.clusters = Qa::Us(clusters.size());
#endif
  static const bool regional = Qa::enabled("regions");
  static const bool skin     = Qa::enabled("skin");
  static const bool onDemand = skin && Qa::enabled("ondemand");
  const bool useDepth = prepareDepth(frustum);
#if defined(RGDS_QA)
  const auto cullStart = Qa::micros();
  q.depth = cullStart-start;
  q.depthUsed = useDepth;
#endif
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
  static const bool balance = Qa::enabled("balance");
  const size_t lanes = clusters.size()<8192 ? 1 : 4;
  const size_t parts = (balance && lanes>1) ? visibleClusters.size() : lanes;
  // Keep a conservative envelope for the four side planes. Each end of
  // the interval uses the same FMA order as visible(). The upper endpoint
  // for a negative coordinate uses the lower plane coefficient. A node
  // rejected here stays outside while the planes stay in this envelope.
  static const bool guard = Qa::enabled("guard");
  static const bool catalog = Qa::enabled("catalog");
  const bool remember = active && catalog && parts>lanes && q.mode==Qa::Mode::Base;
  std::array<bool,64> identical = {};
#if defined(RGDS_QA)
  std::array<size_t,64> skipped = {};
#endif
  bool bounded = false;
  float32x4x4_t lo = {}, hi = {};
  if(guard) {
    clusters.takeChanged(changedBounds);
    const auto center = vld4q_f32(&priorPlanes[0][0]);
    bounded = parts>lanes;
    for(size_t k=0; k<4; ++k) {
      const auto range = vdupq_n_f32(k==3 ? 640.f : 0.03125f);
      lo.val[k] = vsubq_f32(center.val[k],range);
      hi.val[k] = vaddq_f32(center.val[k],range);
      const auto inside = vandq_u32(vcgeq_f32(sides.val[k],lo.val[k]),vcleq_f32(sides.val[k],hi.val[k]));
      bounded &= vminvq_u32(inside)!=0;
      }
    if(!bounded) {
      std::memcpy(priorPlanes,frustum.f,sizeof(priorPlanes));
      for(auto& c:candidates)
        c.valid = false;
      }
    }
  const auto possible = [&](const DrawClusters::Cluster& c) {
    auto d = vfmaq_n_f32(hi.val[3],c.pos.x<0 ? lo.val[0] : hi.val[0],c.pos.x);
    d = vfmaq_n_f32(d,c.pos.y<0 ? lo.val[1] : hi.val[1],c.pos.y);
    d = vfmaq_n_f32(d,c.pos.z<0 ? lo.val[2] : hi.val[2],c.pos.z);
    return !(vminvq_f32(d)<=-c.r);
    };
  const auto scan = [&](size_t first, size_t last, std::vector<uint32_t>& list, size_t part = size_t(-1)) {
    list.clear();
    const std::vector<uint32_t>* source = nullptr;
    if(bounded && part<parts) {
      auto& c = candidates[part];
      if(last==first) {
        c.valid = false;
        return;
        }
      const auto a = changedBounds.begin()+first/32;
      const auto b = changedBounds.begin()+(last+31)/32;
      if(std::any_of(a,b,[](uint32_t bits) {return bits!=0;})) {
        c.valid = false;
        } else {
        if(!c.valid || first!=c.first || last!=c.last) {
          c.first = first;
          c.last = last;
          c.leaves.clear();
          for(size_t i=first; i<last; ++i) {
            const auto& item = clusters[i];
            if(item.r<=0 || !possible(item))
              i += item.childCount;
            else
              c.leaves.push_back(uint32_t(i));
            }
          c.valid = true;
          } else {
#if defined(RGDS_QA)
          skipped[part] = last-first-c.leaves.size();
#endif
          }
        source = &c.leaves;
        }
      }
    for(size_t at=source ? 0 : first, end=source ? source->size() : last; at<end; ++at) {
      const auto i = source ? size_t((*source)[at]) : at;
      const auto& cluster = clusters[i];
      if(cluster.r<=0 || !visible(cluster)) {
        if(!source)
          at += cluster.childCount;
        else if(cluster.childCount)
          while(at+1<end && (*source)[at+1]<=i+cluster.childCount)
            ++at;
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
    };

  std::array<size_t, std::tuple_size_v<decltype(visibleClusters)>+1> cuts;
  const size_t stride = parts/lanes;
  for(size_t i=0; i<=parts; ++i) {
    const auto cut = clusters.size()*i/parts;
    // Keep the four original boundaries. An extra cut may not separate
    // a parent from children skipped when that parent is outside the view.
    if(i%stride==0) {
      cuts[i] = cut;
      } else {
      const auto end = clusters.size()*(i/stride+1)/lanes;
      cuts[i] = std::min(clusters.splitAfter(cut),end);
      }
    }
  std::atomic<size_t> next{0};
  Workers::parallelTasks(lanes,[&](size_t lane) {
#if defined(RGDS_QA)
    const auto startLane = Qa::micros();
#endif
    if(parts==lanes) {
      scan(cuts[lane],cuts[lane+1],visibleClusters[lane]);
      } else {
      for(;;) {
        const auto part = next.fetch_add(1,std::memory_order_relaxed);
        if(part>=parts)
          break;
        auto& list = visibleClusters[part];
        scan(cuts[part],cuts[part+1],list,part);
        if(remember) {
          // Each worker owns its range and compares the order as well as
          // the count. A changed source meshlet or material must miss.
          auto& next = nextKeys[part];
          auto& prev = visibleKeys[part];
          next.clear();
          for(auto i:list) {
            const auto& c = clusters[i];
            next.push_back({(uint32_t(c.commandId)<<16)|c.bucketId,c.instanceId,c.firstMeshlet,c.meshletCount});
            }
          identical[part] = next.size()==prev.size() &&
                            (next.empty() || std::memcmp(next.data(),prev.data(),next.size()*sizeof(VisibleEntry))==0);
          next.swap(prev);
          }
        }
      }
#if defined(RGDS_QA)
    q.parts[lane] = Qa::micros()-startLane;
#endif
    });
#if defined(RGDS_QA)
  for(size_t part=0; part<parts; ++part)
    q.savedCull += Qa::Us(skipped[part]);
  static const bool verify = Qa::enabled("check_balance");
  if(verify && parts!=lanes) {
    std::vector<uint32_t> reference;
    for(size_t lane=0; lane<lanes; ++lane) {
      scan(cuts[lane*stride],cuts[(lane+1)*stride],reference);
      size_t j = 0;
      for(size_t part=lane*stride; part<(lane+1)*stride; ++part)
        for(auto id:visibleClusters[part])
          if(reference.at(j++)!=id)
            throw std::logic_error("QA cluster order changed");
      if(reference.size()!=j)
        throw std::logic_error("QA missing visible cluster");
      }
    }
#endif
#if defined(RGDS_QA)
  q.workers = Qa::micros()-cullStart;
#endif
  const bool sameLayout = remember && haveKeys && std::all_of(identical.begin(),identical.end(),[](bool v){ return v; });
  haveKeys = remember;
  static const bool checkLayout = Qa::enabled("check_active");
  const bool reuseLayout = sameLayout && !checkLayout;
  auto expectedLayout = sameLayout && checkLayout ? payload : decltype(payload){};
  if(active && !reuseLayout) {
    for(auto draw:visibleIds)
      draw->visibleCount = 0;
    idMask.assign((cmd.size()+63)/64,0);
    alphaMask.assign(idMask.size(),0);
    }
#if defined(RGDS_QA)
  q.commands = Qa::Us(cmd.size());
  q.sameLayout = sameLayout;
#endif
  for(size_t part=0; part<parts; ++part) {
    for(auto i:visibleClusters[part]) {
      const auto& cluster = clusters[i];
      if(!reuseLayout)
        cmd[cluster.commandId].visibleCount += cluster.meshletCount;
      if(active && !reuseLayout && cluster.meshletCount) {
        const auto id = cluster.commandId;
        const auto sort = cmd[id].order;
        idMask[id/64] |= uint64_t(1)<<(id%64);
        alphaMask[sort/64] |= uint64_t(1)<<(sort%64);
        }
#if defined(RGDS_QA)
      ++q.visible;
#endif
      // Static and movable pieces can share a command and material.
      const auto type = cmd[cluster.commandId].type;
      if(onDemand && type!=Landscape && type!=Pfx)
        owner.showObject(cluster.instanceId);
      if(type==Animated) {
#if defined(RGDS_QA)
        q.actors += cluster.meshletCount;
#endif
        if(skin)
          owner.showPose(cluster.instanceId);
        }
      }
    }

  size_t entries = visibleIds.size();
  const auto at = [&](size_t j) -> DrawCmd& { return active ? *visibleIds[j] : cmd[j]; };
  const auto rebuildLayout = [&] {
  maxPayload = 0;
  if(active) {
    visibleIds.clear();
    visibleOrder.clear();
    for(size_t i=0; i<idMask.size(); ++i) {
      for(auto m=idMask[i]; m; m &= m-1)
        visibleIds.push_back(&cmd[i*64+size_t(std::countr_zero(m))]);
      for(auto m=alphaMask[i]; m; m &= m-1)
        visibleOrder.push_back(ord[i*64+size_t(std::countr_zero(m))]);
      }
    static const bool check = Qa::enabled("check_active");
    if(check) {
      size_t j = 0, k = 0;
      for(auto& draw:cmd)
        if(draw.visibleCount && &draw!=visibleIds.at(j++))
          throw std::logic_error("QA payload order changed");
      for(auto draw:ord)
        if(draw->visibleCount && draw!=visibleOrder.at(k++))
          throw std::logic_error("QA alpha order changed");
      if(j!=visibleIds.size() || k!=visibleOrder.size())
        throw std::logic_error("QA visible commands missed");
      }
    }
  entries = active ? visibleIds.size() : cmd.size();
  for(size_t j=0; j<entries; ++j) {
    auto& draw = at(j);
    draw.firstPayload = uint32_t(maxPayload);
    maxPayload += draw.visibleCount;
    draw.visibleCount = 0;
    }
  payload.resize(maxPayload);
#if defined(RGDS_QA)
  if(q.mode==Qa::Mode::Lod)
    reduced.resize(clusters.size());
#endif
  for(size_t part=0; part<parts; ++part)
  for(auto i : visibleClusters[part]) {
    const auto& cluster = clusters[i];
    auto& draw = cmd[cluster.commandId];
    uint32_t level = 0;
#if defined(RGDS_QA)
    if(regional && draw.region==16 && (draw.type==Static || draw.type==Landscape)) {
      // Each static batch stays in its first 32 m cell. Hash collisions only
      // cause extra rebuilds. Dynamic batches always use their own region.
      const auto x = int32_t(std::floor(cluster.pos.x/3200.f));
      const auto z = int32_t(std::floor(cluster.pos.z/3200.f));
      draw.region = uint8_t((x & 3) + 4*(z & 3));
      }
    if(q.mode==Qa::Mode::Lod && draw.type==Animated) {
      const auto& c = cluster.pos;
      const Vec3 hero  = {float(q.x), float(q.y), float(q.z)};
      const Vec3 focus = {q.focus[0], q.focus[1], q.focus[2]};
      float x, y, z, w;
      frustum.mat.project(c.x, c.y, c.z, 1.f, x, y, z, w);
      const float extent = std::abs(scene.proj[1][1])*float(frustum.height)*cluster.r;
      const float limit = reduced[i] ? 140.f : 112.f;
      reduced[i] = uint8_t((c-hero).quadLength()>1300.f*1300.f &&
                           (!q.hasFocus || (c-focus).quadLength()>350.f*350.f) &&
                           w>cluster.r && extent<limit*(w-cluster.r));
      level = reduced[i];
      q.lod += level*cluster.meshletCount;
      }
#endif
    for(uint32_t m=0; m<cluster.meshletCount; ++m) {
      payload[draw.firstPayload + draw.visibleCount] = {
        cluster.instanceId, cluster.firstMeshlet+m, cluster.bucketId, level
        };
      ++draw.visibleCount;
      }
    }
    };
  if(!reuseLayout)
    rebuildLayout();
  if(sameLayout && checkLayout && expectedLayout!=payload)
    throw std::logic_error("QA visible payload changed");
#if defined(RGDS_QA)
  const auto indexStart = Qa::micros();
  q.visibility = indexStart-cullStart;
  q.meshlets = Qa::Us(maxPayload);
#endif
  if(payload.empty())
    return;
  // Both buffers and the ranges are owned by the completed frame slot.
  // Instance transforms update separately and do not affect the indices.
  if(payload==lastPayload[fId]) {
    q.hit = 1;
    return;
    }
  // A turn can reveal more meshes on every frame. Grow in steps so we
  // don't allocate a Vulkan buffer for each small increase in visibility.
  const size_t capacity = std::bit_ceil(payload.size());
  auto& indexBuffer = frameIndices[fId];
  uint32_t written = 0;
  static_assert(PackedMesh::MaxInd==Qa::IndexUpload::maxInd);
  bool schedule = false;
  const auto append = [&](DrawCmd& draw, uint32_t first = 0, uint32_t* ends = nullptr, uint32_t kept = 0) {
    const auto& bucket = materials[draw.bucketId];
    const auto& src = bucket.staticMesh!=nullptr ? bucket.staticMesh->meshletIndices : bucket.animMesh->meshletIndices;
    auto& range = draw.ranges[fId];
    range.offset = written;
    const bool borrowed = schedule && indexUpload.borrow(src);
    for(uint32_t i=first; i<draw.visibleCount; ++i) {
      const uint32_t meshlet = payload[draw.firstPayload+i][1];
      const auto* data = src.data()+meshlet*(PackedMesh::MaxInd+1);
#if defined(RGDS_QA)
      if(payload[draw.firstPayload+i][3]!=0 && bucket.animMesh!=nullptr && !bucket.animMesh->coarse.empty())
        data = bucket.animMesh->coarse.data()+meshlet*(PackedMesh::MaxInd+1);
#endif
      const uint32_t count = borrowed ? src.count(meshlet) : data[PackedMesh::MaxInd];
      const uint32_t base = i*PackedMesh::MaxVert;
      if(schedule) {
        indexUpload.add(data,base,count);
        written += count;
        if(ends)
          ends[i] = kept+written;
        continue;
        }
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
      if(ends)
        ends[i] = kept+written;
      }
    range.count = written-range.offset;
    };
  static const bool partial = Qa::enabled("partial");
  if(partial) {
    // Indices within each draw are relative to its first payload. A
    // different draw gaining a meshlet need not invalidate this range.
    const auto& old = lastPayload[fId];
    auto& cursor = nextIndex[fId];
    uint32_t extra = 0;
    if(active) {
      // An absent draw must not compare against a slot in a later payload.
      // The previous list follows lastPayload, including whole-frame hits.
      for(auto d:prior[fId])
        if(d->visibleCount==0)
          d->ranges[fId].meshlets = 0;
      prior[fId] = visibleIds;
      }
    for(size_t j=0; j<entries; ++j) {
      auto& draw = at(j);
      const auto& prev = draw.ranges[fId];
      if(draw.visibleCount>prev.capacity)
        extra += std::bit_ceil(draw.visibleCount);
      }
    const auto slots = indexBuffer.size()/PackedMesh::MaxInd;
    if(old.empty() || cursor+extra>slots) {
      // Repack only the visible commands when the per-frame arena fills.
      cursor = 0;
      uint32_t needed = 0;
      for(auto& draw:cmd) {
        draw.ranges[fId] = {};
        if(draw.visibleCount)
          needed += std::bit_ceil(draw.visibleCount);
        }
      if(needed>slots) {
        const size_t size = std::bit_ceil(needed+needed/2)*PackedMesh::MaxInd;
        indexBuffer = Resources::device().ibo<uint32_t>(BufferHeap::Upload,nullptr,size);
        }
      }
    static const bool upload = Qa::enabled("upload");
    if(upload) {
      indexUpload.begin();
      schedule = true;
      }
    static const bool prefix = Qa::enabled("prefix");
    auto& ends = indexEnds[fId];
    if(prefix)
      ends.resize(indexBuffer.size()/PackedMesh::MaxInd);
    uint32_t uploaded = 0;
    for(size_t j=0; j<entries; ++j) {
      auto& draw = at(j);
      auto& prev = draw.ranges[fId];
      const uint32_t count = draw.visibleCount;
      const auto start = payload.begin()+draw.firstPayload;
      const bool changed = count>0 && (prev.meshlets!=count || !std::equal(start,start+count,old.begin()+prev.first));
      uint32_t keep = 0;
      if(prefix && changed && count<=prev.capacity) {
        // An index depends on the selected geometry and the meshlet's
        // position in this draw. Instance transforms live in the payload.
        const auto same = std::min(count,prev.meshlets);
        for(; keep<same; ++keep) {
          const auto& before = old[prev.first+keep];
          const auto& after  = start[keep];
          if(before[1]!=after[1] || before[2]!=after[2] || before[3]!=after[3])
            break;
          }
        }
      prev.first = draw.firstPayload;
      prev.meshlets = count;
      if(!changed)
        continue;
      if(prev.capacity<count) {
        prev.capacity = std::bit_ceil(count);
        prev.offset = cursor*PackedMesh::MaxInd;
        cursor += prev.capacity;
        }
      const auto offset = prev.offset;
      auto* map = prefix ? ends.data()+offset/PackedMesh::MaxInd : nullptr;
      const auto kept = keep ? map[keep-1] : 0u;
      if(indices.size()<count*PackedMesh::MaxInd)
        indices.resize(prev.capacity*PackedMesh::MaxInd);
      written = 0;
      append(draw,keep,map,kept);
      prev.count += kept;
      prev.offset = offset;
      if(written && schedule)
        indexUpload.finish(offset+kept);
      else if(written)
        indexBuffer.update(indices.data(),size_t(offset+kept)*sizeof(uint32_t),written*sizeof(uint32_t));
      uploaded += written;
      }
    if(schedule) {
      indexUpload.start(fId,indexBuffer);
      schedule = false;
      }
    static const bool check = Qa::enabled("check_partial");
    if(check) {
      indexUpload.join();
      std::vector<uint32_t> actual(indexBuffer.size());
      Resources::device().readBytes(indexBuffer,actual.data(),actual.size()*sizeof(uint32_t));
      for(auto& draw:cmd) {
        if(draw.visibleCount==0)
          continue;
        const auto saved = draw.ranges[fId];
        written = 0;
        append(draw);
        draw.ranges[fId] = saved;
        if(saved.count!=written || size_t(saved.offset)+written>actual.size() ||
           !std::equal(indices.begin(),indices.begin()+written,actual.begin()+saved.offset))
          throw std::logic_error("QA index cache diverged");
        }
      }
    written = uploaded;
    } else
  if(regional) {
    const auto& old = lastPayload[fId];
    auto& cells = regions[fId];
    for(auto& cell:cells) {
      cell.commands.clear();
      cell.dirty = old.empty();
      cell.needed = 0;
      }
    for(auto& draw:cmd) {
      auto& cell = cells[draw.region];
      auto& prev = draw.ranges[fId];
      if(draw.visibleCount!=0) {
        cell.commands.push_back(&draw);
        cell.needed += draw.visibleCount;
        if(!cell.dirty && (prev.meshlets!=draw.visibleCount ||
                           !std::equal(payload.begin()+draw.firstPayload,
                                       payload.begin()+draw.firstPayload+draw.visibleCount, old.begin()+prev.first)))
          cell.dirty = true;
        }
      prev.first = draw.firstPayload;
      prev.meshlets = draw.visibleCount;
      }
    bool grow = false;
    for(auto& cell:cells)
      grow |= cell.needed>cell.capacity;
    if(grow) {
      uint32_t total = 0;
      for(auto& cell:cells) {
        cell.capacity = std::bit_ceil(cell.needed+16u);
        cell.offset = total;
        total += cell.capacity*PackedMesh::MaxInd;
        cell.dirty = true;
        }
      if(indexBuffer.size()<total)
        indexBuffer = Resources::device().ibo<uint32_t>(BufferHeap::Upload,nullptr,std::bit_ceil(total));
      }
    uint32_t uploaded = 0;
    for(auto& cell:cells) {
      if(!cell.dirty || !cell.needed)
        continue;
      written = 0;
      if(indices.size()<cell.needed*PackedMesh::MaxInd)
        indices.resize(cell.capacity*PackedMesh::MaxInd);
      for(auto draw:cell.commands) {
        append(*draw);
        draw->ranges[fId].offset += cell.offset;
        }
      if(written)
        indexBuffer.update(indices.data(),cell.offset*sizeof(uint32_t),written*sizeof(uint32_t));
      uploaded += written;
      }
    written = uploaded;
    } else {
    if(indices.size()<capacity*PackedMesh::MaxInd)
      indices.resize(capacity*PackedMesh::MaxInd);
    for(auto& draw:cmd)
      if(draw.visibleCount)
        append(draw);
    if(indexBuffer.size()<written)
      indexBuffer = Resources::device().ibo(BufferHeap::Upload, indices);
    else
      indexBuffer.update(indices.data(),0,written*sizeof(uint32_t));
    }
  lastPayload[fId] = payload;
  auto& buffer = framePayload[fId];
  if(buffer.byteSize()<payload.size()*sizeof(payload[0]))
    buffer = Resources::device().ssbo(BufferHeap::Upload, Uninitialized, capacity*sizeof(payload[0]));
  buffer.update(payload);
#if defined(RGDS_QA)
  q.index = Qa::micros()-indexStart;
  q.rebuilt = Qa::Us(written*sizeof(uint32_t) + payload.size()*sizeof(payload[0]));
#endif
  }

bool DrawCommands::hasVisible(Material::AlphaFunc alpha) const {
  static const bool active = Qa::enabled("active");
  if(active && !cmdDurtyBit)
    return std::any_of(visibleOrder.begin(),visibleOrder.end(),[alpha](const DrawCmd* d) { return d->alpha==alpha; });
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
#if defined(RGDS)
  static const bool active = Qa::enabled("active");
  const auto& draws = active && viewId==SceneGlobals::V_Main ? visibleOrder : ord;
#else
  struct Push { uint32_t firstMeshlet; uint32_t meshletCount; } push = {};
  const auto& draws = ord;
#endif
  auto b = std::lower_bound(draws.begin(), draws.end(), func, [](const DrawCmd* l, Material::AlphaFunc f){
    return l->alpha < f;
    });
  auto e = std::upper_bound(draws.begin(), draws.end(), func, [](Material::AlphaFunc f, const DrawCmd* r){
    return f < r->alpha;
    });

#if defined(RGDS)
  drawRange(cmd,viewId,{b,e},Qa::current);
  }

bool DrawCommands::reuseSections(Tempest::Encoder<Tempest::CommandBuffer>& encoder) {
  // Only base mode can reach this path. Commands are append-only, so an
  // owner and a command index identify all pipeline variants and sampler
  // settings. Check every live resource and push constant each frame.
  static std::atomic<uint64_t> next{1};
  if(sectionOwner==0)
    sectionOwner = next.fetch_add(1,std::memory_order_relaxed);
#if defined(RGDS_QA)
  static const bool rows = Qa::enabled("rows");
#endif
  auto& key = sectionKey;
  key.clear();
  key.reserve(8+opaqueDraws.size()*7);
  key.push_back(sectionOwner);
  key.push_back(encoder.resourceId(scene.uboGlobal[SceneGlobals::V_Main]));
  key.push_back(encoder.resourceId(framePayload[frameId]));
  key.push_back(encoder.resourceId(frameIndices[frameId]));
  key.push_back(encoder.resourceId(owner.instanceSsbo()));
  key.push_back(encoder.resourceId(buckets.ssbo()));
  key.push_back(opaqueDraws.size());
  for(auto d:opaqueDraws) {
    if(!d->pMain || d->isBindless() || d->isSceneInfoRequired() || d->isShadowmapRequired())
      return encoder.retainSections({});
    const auto& bx = buckets.buckets()[d->bucketId];
    const auto& range = d->ranges[frameId];
    key.push_back(uint64_t(d-cmd.data()));
    key.push_back((uint64_t(d->firstPayload)<<32)|d->maxPayload);
    key.push_back((uint64_t(range.offset)<<32)|range.count);
    key.push_back(bx.staticMesh ? encoder.resourceId(bx.staticMesh->vbo) : encoder.resourceId(bx.animMesh->vbo));
    if(bx.mat.hasFrameAnimation()) {
      const size_t frame = size_t(scene.tickCount/bx.mat.texAniFPSInv);
      key.push_back(encoder.resourceId(*bx.mat.frames[frame%bx.mat.frames.size()]));
      } else {
      key.push_back(encoder.resourceId(*bx.mat.tex));
      }
    if(d->type==Morph && bx.staticMesh) {
      key.push_back(encoder.resourceId(*bx.staticMesh->morph.index));
      key.push_back(encoder.resourceId(*bx.staticMesh->morph.samples));
      }
    }
  if(!encoder.retainSections(key))
    return false;

#if defined(RGDS_QA)
  auto& q = Qa::current;
  ++q.retained;
  for(auto d:opaqueDraws) {
    const auto count = d->ranges[frameId].count/3;
    ++q.batches;
    q.triangles += count;
    if(rows && d->pRows)
      q.vectorFetch += d->visibleCount;
    static const bool early = Qa::enabled("early");
    if(early && d->pEarly)
      q.earlyTris += count;
    if(d->qaOpaque)
      q.texelTris += count;
    if(d->alpha==Material::AlphaTest)
      q.alphaTris += count;
    }
#endif
  return true;
  }

void DrawCommands::drawSections(Tempest::Encoder<Tempest::CommandBuffer>& cmd) {
  static const bool trio = Qa::enabled("trio");
  auto& frame = Qa::current;
  const bool three = cmd.sectionCount()==3;
  const bool retain = three && (!trio || frame.hit!=0);
  // On a rebuild the upload worker can use the fourth CPU. Record three
  // fresh contiguous lists. Particles are appended to the last one.
  if(three && !retain)
    cmd.retainSections({});
  const size_t n = retain ? 2 : cmd.sectionCount();
#if defined(RGDS_QA)
  frame.sections = Qa::Us(n);
#endif
  // Split contiguous ranges of the original alpha order. In particular, a
  // later alpha-tested object can never execute before an earlier solid.
  static const bool active = Qa::enabled("active");
  const auto& sorted = active ? visibleOrder : ord;
  opaqueDraws.clear();
  for(auto* d:sorted) {
    if(d->alpha>Material::AlphaTest)
      break;
    if(d->visibleCount)
      opaqueDraws.push_back(d);
    }
  if(retain && reuseSections(cmd))
    return;
  const std::span<DrawCmd* const> all(opaqueDraws);
#if defined(RGDS_QA)
  std::array<Qa::Frame,4> counters;
#endif
  Workers::parallelTasks(n,[&](size_t i) {
    auto encoder = cmd.section(i);
#if defined(RGDS_QA)
    auto& lane = counters[i];
    lane.mode = frame.mode;
    lane.waterCull = frame.waterCull;
    const auto saved = Qa::sets;
    Qa::sets = {};
#else
    auto& lane = frame;
#endif
    const auto start = i*all.size()/n;
    const auto end   = (i+1)*all.size()/n;
    drawRange(encoder,SceneGlobals::V_Main,all.subspan(start,end-start),lane);
#if defined(RGDS_QA)
    lane.descriptors = Qa::sets;
    Qa::sets = saved;
#endif
    });
#if defined(RGDS_QA)
  for(size_t i=0; i<n; ++i) {
    const auto& lane = counters[i];
    frame.batches     += lane.batches;
    frame.triangles   += lane.triangles;
    frame.vectorFetch += lane.vectorFetch;
    frame.texelTris   += lane.texelTris;
    frame.earlyTris   += lane.earlyTris;
    frame.alphaTris   += lane.alphaTris;
    Qa::sets.total    += lane.descriptors.total;
    Qa::sets.hit      += lane.descriptors.hit;
    Qa::sets.saved    += lane.descriptors.saved;
    }
#endif
  }

void DrawCommands::drawRange(Tempest::Encoder<Tempest::CommandBuffer>& cmd, SceneGlobals::VisCamera viewId,
                             std::span<DrawCmd* const> draws, Qa::Frame& q) {
  struct Push { uint32_t firstMeshlet; uint32_t meshletCount; } push = {};
  for(auto* draw:draws) {
    auto& cx = *draw;
#else
#ifndef RGDS
  auto& view = views[viewId];
#endif
  for(auto i=b; i!=e; ++i) {
    auto& cx = **i;
    if(cx.alpha!=func)
      continue;
#endif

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

#if defined(RGDS)
#if defined(RGDS_QA)
    if(q.mode==Qa::Mode::NoActors && cx.type==Animated)
      continue;
    if(q.mode==Qa::Mode::NoStatic && (cx.type==Static || cx.type==Landscape))
      continue;
#endif
    static const bool plain = Qa::enabled("plain");
    if((plain || q.mode==Qa::Mode::Plain) && cx.pPlain && viewId==SceneGlobals::V_Main)
      pso = cx.pPlain;
#if defined(RGDS_QA)
    if(q.mode==Qa::Mode::Simple && cx.pSimple && viewId==SceneGlobals::V_Main)
      pso = cx.pSimple;
#endif
    if(q.waterCull==Qa::WaterCull::Shift && cx.pShift)
      pso = cx.pShift;
    if(q.waterCull==Qa::WaterCull::Clip && cx.pClip)
      pso = cx.pClip;
    if(q.waterCull==Qa::WaterCull::Depth && cx.pEdge)
      pso = cx.pEdge;
    if(viewId==SceneGlobals::V_Main && (pso==cx.pMain || pso==cx.pPlain)) {
      static const bool rows = Qa::enabled("rows");
      if((q.mode==Qa::Mode::Rows || rows) && cx.pRows) {
#if defined(RGDS_QA)
        q.vectorFetch += cx.visibleCount;
#endif
        pso = pso==cx.pPlain ? cx.pRowsPlain : cx.pRows;
        }
      }
    static const bool early = Qa::enabled("early");
    if((early || q.mode==Qa::Mode::Early) && cx.pEarly) {
      if(pso==cx.pPlain)
        pso = cx.pEarly;
      else if(cx.pEarlyRows && pso==cx.pRowsPlain)
        pso = cx.pEarlyRows;
      }
#if defined(RGDS_QA)
    if(pso==cx.pEarly || pso==cx.pEarlyRows)
      q.earlyTris += cx.ranges[frameId].count/3;
    if(cx.qaOpaque)
      q.texelTris += cx.ranges[frameId].count/3;
    if(cx.alpha==Material::AlphaTest)
      q.alphaTris += cx.ranges[frameId].count/3;
    ++q.batches;
    q.triangles += cx.ranges[frameId].count/3;
#endif
#endif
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
