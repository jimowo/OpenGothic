#pragma once

#include "physics/physicvbo.h"
#include "qa.h"
#include <LinearMath/btAabbUtil2.h>
#include <arm_neon.h>
#include <algorithm>
#include <atomic>
#include <bit>
#include <cmath>
#include <vector>
#include <cstring>
#include <stdexcept>

namespace Rgds::Qa {

// The city exceeds Bullet's limit on the number of quantized subparts.
// Build the same full-precision tree through its public non-owning API.
// Never truncate a sector ID or round the bounds to fit a smaller format.
class FloatLandscape final : public btMultimaterialTriangleMeshShape {
  private:
    struct Hit {
      btVector3 normal;
      btScalar fraction;
      int part, tri;
      bool operator==(const Hit&) const = default;
      };
    struct Trace final : btTriangleRaycastCallback {
      explicit Trace(const btTriangleRaycastCallback& src)
        : btTriangleRaycastCallback(src.m_from,src.m_to,src.m_flags) {
        m_hitFraction = src.m_hitFraction;
        }

      btScalar reportHit(const btVector3& n, btScalar t, int part, int tri) override {
        hits.push_back({n,t,part,tri});
        return m_hitFraction;
        }

      std::vector<Hit> hits;
      };
    struct Triangle {
      btVector3 v[3];
      int part, tri;

      bool same(const btVector3* pts, int sub, int index) const {
        return part==sub && tri==index && pts[0]==v[0] && pts[1]==v[1] && pts[2]==v[2];
        }
      };
    struct Expected final : btTriangleCallback {
      std::vector<Triangle> list;

      void processTriangle(btVector3* v, int part, int tri) override {
        list.push_back({{v[0],v[1],v[2]},part,tri});
        }
      };

    struct Tree final : btOptimizedBvh {
      struct Bounds {
        explicit Bounds(const btVector3& a, const btVector3& b)
          : lo(vld1q_f32(&a[0])), hi(vld1q_f32(&b[0])) {}

        bool overlaps(const btOptimizedBvhNode& node) const {
          const auto mx = vld1q_f32(&node.m_aabbMaxOrg[0]);
          const auto mn = vld1q_f32(&node.m_aabbMinOrg[0]);
          const auto reject = vorrq_u32(vcgtq_f32(lo,mx),vcltq_f32(hi,mn));
          return vmaxvq_u32(vsetq_lane_u32(0,reject,3))==0;
          }

        float32x4_t lo, hi;
        };

      template<class F>
      void visit(const Bounds& box, F process) const {
        for(int i=0; i<m_curNodeIndex;) {
          const auto& node = m_contiguousNodes[i];
          const bool leaf = node.m_escapeIndex==-1;
          if(box.overlaps(node)) {
            if(leaf)
              process(i,node);
            ++i;
            } else {
            i += leaf ? 1 : node.m_escapeIndex;
            }
          }
        }

      const btOptimizedBvhNode& operator[](int i) const { return m_contiguousNodes[i]; }
      };

    // Test four consecutive leaves without chasing their BVH pointers.
    // Reject only strictly disjoint boxes, including on cell boundaries.
    struct LeafGroup {
      float lo[3][4], hi[3][4];

      uint32_t mask(const Tree::Bounds& box) const {
        auto reject = vdupq_n_u32(0);
        for(int axis=0; axis<3; ++axis) {
          reject = vorrq_u32(reject,vcgtq_f32(vdupq_n_f32(box.lo[axis]),vld1q_f32(hi[axis])));
          reject = vorrq_u32(reject,vcltq_f32(vdupq_n_f32(box.hi[axis]),vld1q_f32(lo[axis])));
          }
        const uint32x4_t bits = {1,2,4,8};
        return vaddvq_u32(vbicq_u32(bits,reject));
        }
      };

    struct Cell {
      std::vector<int> leaves;
      std::vector<LeafGroup> groups;
      uint64_t serial = 0;
      int x = 0, z = 0;
      bool busy = false;
      };

    Cell* nearby(const btVector3& lo, const btVector3& hi) const {
      if(!(lo.length2()<1.e12f))
        return nullptr;
      const int x = int(std::floor(lo.x()*0.5f));
      const int z = int(std::floor(lo.z()*0.5f));
      const btVector3 min(float(x)*2.f,-BT_LARGE_FLOAT,float(z)*2.f);
      const btVector3 max(min.x()+4.f, BT_LARGE_FLOAT,min.z()+4.f);
      if(min.x()>lo.x() || min.z()>lo.z() || max.x()<hi.x() || max.z()<hi.z())
        return nullptr;

      // Include every height, also for long vertical floor probes.
      static thread_local std::vector<Cell> cells(4096);
      const auto key = uint32_t(x)*73856093u ^ uint32_t(z)*83492791u;
      auto& c = cells[key&(cells.size()-1)];
      if(c.busy)
        return nullptr;
      if(c.serial==serial && c.x==x && c.z==z) {
        static const bool quad = enabled("quadland");
        if(quad && c.groups.empty() && c.leaves.size()>=4) {
          // Populate on reuse only. Limit each cell to 64 cached bounds.
          // The remaining leaves take the ordinary path.
          c.groups.resize(std::min<size_t>(c.leaves.size()/4,16));
          for(size_t i=0; i<c.groups.size()*4; ++i) {
            const auto& node = tree[c.leaves[i]];
            for(int k=0; k<3; ++k) {
              c.groups[i/4].lo[k][i%4] = node.m_aabbMinOrg[k];
              c.groups[i/4].hi[k][i%4] = node.m_aabbMaxOrg[k];
              }
            }
          }
#if defined(RGDS_QA)
        ++land.floatHits;
#endif
        return &c;
        }
      c.groups.clear();
      c.leaves.clear();
      tree.visit(Tree::Bounds(min,max),[&](int i, const auto&) { c.leaves.push_back(i); });
      c.x = x;
      c.z = z;
      c.serial = serial;
      return &c;
      }

    const PhysicVbo& mesh;
    Tree tree;
    const uint64_t serial;
    static inline std::atomic<uint64_t> next{1};

  public:
    explicit FloatLandscape(PhysicVbo& source)
      : btMultimaterialTriangleMeshShape(&source,false,false), mesh(source),
        serial(next.fetch_add(1,std::memory_order_relaxed)) {
      tree.build(&source,false,getLocalAabbMin(),getLocalAabbMax());
      setOptimizedBvh(&tree);
      }

    void processAllTriangles(btTriangleCallback* out, const btVector3& lo, const btVector3& hi) const override {
      static const bool check = enabled("check_float");
      static const bool cache = enabled("cells");
      static const bool casts = enabled("pencil");
#if defined(RGDS_QA)
      ++land.floatQueries;
#endif
      auto* shape = const_cast<FloatLandscape*>(this);
      if(mesh.getScaling()!=btVector3(1,1,1) || shape->getOptimizedBvh()!=&tree) {
        btMultimaterialTriangleMeshShape::processAllTriangles(out,lo,hi);
        return;
        }
      if(casts && (hi.x()-lo.x()>2.f || hi.z()-lo.z()>2.f)) {
        auto* ray = dynamic_cast<btTriangleRaycastCallback*>(out);
        if(ray && !(ray->m_to-ray->m_from).fuzzyZero()) {
          if(check) {
            Trace before(*ray), after(*ray);
            btMultimaterialTriangleMeshShape::processAllTriangles(&before,lo,hi);
            shape->performRaycast(&after,ray->m_from,ray->m_to);
            if(before.hits!=after.hits)
              throw std::logic_error("QA full-precision ray hit sequence changed");
            }
#if defined(RGDS_QA)
          ++land.floatRays;
#endif
          shape->performRaycast(ray,ray->m_from,ray->m_to);
          return;
          }
        }

      Expected expected;
      if(check)
        btMultimaterialTriangleMeshShape::processAllTriangles(&expected,lo,hi);
      size_t count = 0;
      const auto process = [&](int, const btOptimizedBvhNode& node) {
        btVector3 triangle[3];
        const auto part = node.m_subPart, tri = node.m_triangleIndex;
        mesh.triangle(triangle,part,tri);
        if(check && !expected.list.at(count++).same(triangle,part,tri))
          throw std::logic_error("QA full-precision mesh contact order changed");
#if defined(RGDS_QA)
        ++land.floatTris;
#endif
        out->processTriangle(triangle,part,tri);
        };
      const Tree::Bounds box(lo,hi);
      auto* c = cache ? nearby(lo,hi) : nullptr;
      if(c) {
        c->busy = true;
        size_t pos = 0;
        for(const auto& group:c->groups) {
          for(auto mask=group.mask(box); mask; mask &= mask-1) {
            const int i = c->leaves[pos+size_t(std::countr_zero(mask))];
            process(i,tree[i]);
            }
          pos += 4;
          }
        for(; pos<c->leaves.size(); ++pos) {
          const int i = c->leaves[pos];
          const auto& leaf = tree[i];
          if(box.overlaps(leaf))
            process(i,leaf);
          }
        c->busy = false;
        } else {
        tree.visit(box,process);
        }
      if(check && count!=expected.list.size())
        throw std::logic_error("QA full-precision mesh missed triangles");
      }
  };

inline auto landscape(PhysicVbo& mesh) -> btMultimaterialTriangleMeshShape* {
  if(enabled("floatbvh") && !mesh.useQuantization())
    return new FloatLandscape(mesh);
  return new btMultimaterialTriangleMeshShape(&mesh,mesh.useQuantization(),true);
  }
}
