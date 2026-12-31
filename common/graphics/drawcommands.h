#pragma once

#include <Tempest/RenderPipeline>
#include <Tempest/StorageBuffer>
#include <array>
#include <vector>

#include "sceneglobals.h"
#if defined(RGDS)
#include <span>
#include "qa.h"
#include "qa_indices.h"
#endif

class VisualObjects;
class DrawBuckets;
class DrawClusters;

class DrawCommands {
  public:
    enum Type : uint8_t {
      Landscape,
      Static,
      Movable,
      Animated,
      Pfx,
      Morph,
      };

    struct DrawCmd {
      const Tempest::RenderPipeline* pMain        = nullptr;
      const Tempest::RenderPipeline* pShadow      = nullptr;
      const Tempest::RenderPipeline* pVsm         = nullptr;
      const Tempest::RenderPipeline* pHiZ         = nullptr;
      Type                           type         = Type::Landscape;

      Material::AlphaFunc            alpha        = Material::Solid;
      uint32_t                       firstPayload = 0;
      uint32_t                       maxPayload   = 0;
#ifdef RGDS
      const Tempest::RenderPipeline* pPlain  = nullptr;
      const Tempest::RenderPipeline* pRows = nullptr;
      const Tempest::RenderPipeline* pRowsPlain = nullptr;
      const Tempest::RenderPipeline* pEarly = nullptr;
      const Tempest::RenderPipeline* pEarlyRows = nullptr;
      bool                           qaOpaque = false;
#if defined(RGDS_QA)
      const Tempest::RenderPipeline* pSimple = nullptr;
#endif
      const Tempest::RenderPipeline* pShift = nullptr;
      const Tempest::RenderPipeline* pClip = nullptr;
      const Tempest::RenderPipeline* pEdge = nullptr;
      uint8_t  region = 16;
      uint16_t order = 0;
      uint32_t                       visibleCount = 0;
      struct IndexRange {
        uint32_t offset = 0;
        uint32_t count = 0;
        uint32_t first = 0;
        uint32_t meshlets = 0;
        uint32_t capacity = 0;
        };
      IndexRange                     ranges[Resources::MaxFramesInFlight];
#endif

      // bindfull only
      uint32_t                       bucketId     = 0;

      bool                           isForwardShading() const;
      bool                           isShadowmapRequired() const;
      bool                           isSceneInfoRequired() const;
      bool                           isTextureInShadowPass() const;
      bool                           isBindless() const;
      bool                           isMeshShader() const;
      };

    DrawCommands(VisualObjects& owner, DrawBuckets& buckets, DrawClusters& clusters, const SceneGlobals& scene);
    ~DrawCommands();

    const DrawCmd& operator[](size_t i) const { return cmd[i]; }
    size_t   maxMeshlets() const { return maxPayload; }

    void     commit(Tempest::Encoder<Tempest::CommandBuffer>& cmd);
#ifdef RGDS
    void     prefetchDepth(uint8_t fId);
    void     finishIndices() { indexUpload.join(); }
    void     prepareMainView(uint8_t fId);
    void     captureDepth(Tempest::Encoder<Tempest::CommandBuffer>& enc);
    bool     hasVisible(Material::AlphaFunc alpha) const;
#endif
    uint16_t commandId(const Material& m, Type type, uint32_t bucketId);
    void     addClusters(uint16_t cmdId, uint32_t meshletCount);

    void     visibilityPass(Tempest::Encoder<Tempest::CommandBuffer>& cmd, int pass);
    void     visibilityVsm(Tempest::Encoder<Tempest::CommandBuffer>& cmd);

    void     drawHiZ(Tempest::Encoder<Tempest::CommandBuffer>& cmd);
#if defined(RGDS)
    void     drawSections(Tempest::Encoder<Tempest::CommandBuffer>& cmd);
#endif
    void     drawCommon(Tempest::Encoder<Tempest::CommandBuffer>& cmd, SceneGlobals::VisCamera viewId, Material::AlphaFunc func);

    void     drawVsm(Tempest::Encoder<Tempest::CommandBuffer>& cmd);

  private:
    enum TaskLinkpackage : uint8_t {
      T_Scene      = 0,
      T_Payload    = 1,
      T_Instance   = 2,
      T_Bucket     = 3,
      T_Indirect   = 4,
      T_Clusters   = 5,
      T_Lights     = 6,
      T_HiZ        = 7,
      T_VsmPages   = 8,
      T_CmdOffsets = 9,
      };

    enum UboLinkpackage : uint8_t {
      L_Scene      = 0,
      L_Payload    = 1,
      L_Instance   = 2,
      L_Pfx        = L_Instance,
      L_Bucket     = 3,
      L_Ibo        = 4,
      L_Vbo        = 5,
      L_Diffuse    = 6,
      L_Sampler    = 7,
      L_Shadow0    = 8,
      L_Shadow1    = 9,
      L_MorphId    = 10,
      L_Morph      = 11,
      L_SceneClr   = 12,
      L_GDepth     = 13,
      L_CmdOffsets = 14,
      L_VsmPages   = L_Shadow0,
      L_Lights     = L_Shadow1,
      };

    struct IndirectCmd {
      uint32_t vertexCount   = 0;
      uint32_t instanceCount = 0;
      uint32_t firstVertex   = 0;
      uint32_t firstInstance = 0;
      uint32_t writeOffset   = 0;
      };

    struct View {
      SceneGlobals::VisCamera viewport = SceneGlobals::V_Main;
      Tempest::StorageBuffer  visClusters, indirectCmd;
      Tempest::StorageBuffer  vsmClusters;
      };

    bool                     isViewEnabled(SceneGlobals::VisCamera v) const;

    void                     setBindings(Tempest::Encoder<Tempest::CommandBuffer>& cmd, const DrawCmd& cx, SceneGlobals::VisCamera viewId);

    VisualObjects&           owner;
    DrawBuckets&             buckets;
    DrawClusters&            clusters;
    const SceneGlobals&      scene;
    size_t                   maxPayload = 0;

#ifdef RGDS
    struct DepthHistory {
      Tempest::StorageBuffer buffer;
      Tempest::Matrix4x4 view;
      Tempest::Vec3 origin;
      uint32_t width = 0, height = 0;
      };
    DepthHistory depth[Resources::MaxFramesInFlight];
    std::vector<float> depthPixels, depthTiles;
    float cameraTravel = 0.f;
    bool frozenDepth = false;
#if defined(RGDS_QA)
    std::vector<uint8_t> reduced;
    int64_t depthRead = 0, depthReduce = 0;
#endif
    Rgds::SlotWorker depthReader;
    void buildDepth(const DepthHistory& history);
    bool prepareDepth(const Frustrum& frustum);
    bool occluded(const Tempest::Vec3& pos, float radius) const;
    std::array<std::vector<uint32_t>,64> visibleClusters;
    struct Candidates {
      size_t first = 0, last = 0;
      bool valid = false;
      std::vector<uint32_t> leaves;
      };
    std::array<Candidates,64> candidates;
    // Complete ordered leaf data, independent of instance transformations.
    using VisibleEntry = std::array<uint32_t,4>;
    std::array<std::vector<VisibleEntry>,64> visibleKeys, nextKeys;
    bool haveKeys = false;
    std::vector<uint32_t> changedBounds;
    float priorPlanes[6][4] = {};
    std::vector<std::array<uint32_t,4>> payload;
    Tempest::StorageBuffer   framePayload[Resources::MaxFramesInFlight];
    Tempest::IndexBuffer<uint32_t> frameIndices[Resources::MaxFramesInFlight];
    std::vector<uint32_t> indices;
    std::vector<std::array<uint32_t,4>> lastPayload[Resources::MaxFramesInFlight];
    uint32_t nextIndex[Resources::MaxFramesInFlight] = {};
    std::vector<uint32_t> indexEnds[Resources::MaxFramesInFlight];
    Rgds::Qa::IndexUpload indexUpload;
    uint64_t sectionOwner = 0;
    std::vector<uint64_t> sectionKey;
    bool reuseSections(Tempest::Encoder<Tempest::CommandBuffer>& cmd);
    struct Region {
      uint32_t offset = 0, capacity = 0, needed = 0;
      bool dirty = false;
      std::vector<DrawCmd*> commands;
      };
    std::array<Region,17> regions[Resources::MaxFramesInFlight];
    uint8_t                  frameId = 0;
#endif
    std::vector<DrawCmd>     cmd;
    std::vector<DrawCmd*>    ord;
#if defined(RGDS)
    // The ID order fixes payload offsets. The independently sorted alpha
    // order fixes blending. Discard all pointers whenever cmd can move.
    std::vector<uint64_t>    idMask, alphaMask;
    void                     drawRange(Tempest::Encoder<Tempest::CommandBuffer>& cmd, SceneGlobals::VisCamera viewId,
                                       std::span<DrawCmd* const> draws, Rgds::Qa::Frame& counters);
    std::vector<DrawCmd*>    opaqueDraws;
    std::vector<DrawCmd*>    visibleIds, visibleOrder;
    std::vector<DrawCmd*>    prior[Resources::MaxFramesInFlight];
#endif
    bool                     cmdDurtyBit = false;
    View                     views[SceneGlobals::V_Count];

    const bool               vsmSupported;
    Tempest::StorageBuffer   vsmIndirectCmd;
  };
