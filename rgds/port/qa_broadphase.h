#pragma once

#include "qa.h"
#include <BulletCollision/BroadphaseCollision/btDbvtBroadphase.h>
#include <LinearMath/btAabbUtil2.h>
#include <atomic>
#include <cmath>
#include <stdexcept>
#include <vector>

namespace Rgds::Qa {

// Cache spatial candidates, never a collision result. Bullet visits the
// dynamic and fixed trees in order, then filters and contacts each proxy.
class BroadphaseCache : public btDbvtBroadphase {
  public:
    btBroadphaseProxy* createProxy(const btVector3& lo, const btVector3& hi, int type, void* data,
                                   int group, int mask, btDispatcher* dispatcher) override {
      auto* proxy = btDbvtBroadphase::createProxy(lo,hi,type,data,group,mask,dispatcher);
      if(proxy)
        change(*static_cast<btDbvtProxy*>(proxy));
      return proxy;
      }

    void destroyProxy(btBroadphaseProxy* proxy, btDispatcher* dispatcher) override {
      change(*static_cast<btDbvtProxy*>(proxy));
      btDbvtBroadphase::destroyProxy(proxy,dispatcher);
      }

    void setAabb(btBroadphaseProxy* proxy, const btVector3& lo, const btVector3& hi, btDispatcher* dispatcher) override {
      const auto& p = *static_cast<btDbvtProxy*>(proxy);
      // Bullet may leave the leaf untouched when its padded bounds suffice.
      if(cache && (p.stage==STAGECOUNT || !p.leaf->volume.Contain(btDbvtVolume::FromMM(lo,hi)))) {
        change(p);
        btDbvtBroadphase::setAabb(proxy,lo,hi,dispatcher);
        if(local)
          change(p);
        return;
        }
      btDbvtBroadphase::setAabb(proxy,lo,hi,dispatcher);
      }

    void calculateOverlappingPairs(btDispatcher* dispatcher) override {
      // Bullet rotates fixed nodes while the optimization budget remains,
      // and moves the next stage of sleeping proxies to the fixed tree.
      // Dynamic proxies are always visited live when caching only fixed nodes.
      invalidate(m_fixedleft!=0 || m_stageRoots[(m_stageCurrent+1)%STAGECOUNT]!=nullptr);
      btDbvtBroadphase::calculateOverlappingPairs(dispatcher);
      }

    void resetPool(btDispatcher* dispatcher) override {
      invalidate();
      btDbvtBroadphase::resetPool(dispatcher);
      }

    void aabbTest(const btVector3& lo, const btVector3& hi, btBroadphaseAabbCallback& callback) override {
      if(!cache) {
        btDbvtBroadphase::aabbTest(lo,hi,callback);
        return;
        }
      auto* c = lookup(lo,hi);
      if(c==nullptr) {
        btDbvtBroadphase::aabbTest(lo,hi,callback);
        return;
        }

      const auto volume = btDbvtVolume::FromMM(lo,hi);
      Collect expected;
      if(fixed) {
        Forward dynamic(callback);
        m_sets[0].collideTV(m_sets[0].m_root,volume,dynamic);
        if(check)
          m_sets[1].collideTV(m_sets[1].m_root,volume,expected);
        } else if(check) {
        btDbvtBroadphase::aabbTest(lo,hi,expected);
        }

      size_t i = 0;
      const auto before = revision;
      c->busy = true;
      for(auto proxy:c->proxies) {
        if(!Intersect(proxy->leaf->volume,volume))
          continue;
        if(check && (i>=expected.proxies.size() || proxy!=expected.proxies[i++]))
          throw std::logic_error("QA broadphase object order changed");
        callback.process(proxy);
        if(c->epoch!=epoch || before!=revision)
          throw std::logic_error("QA tree mutated during contact callback");
        }
      c->busy = false;
      if(check && i!=expected.proxies.size())
        throw std::logic_error("QA broadphase omitted a candidate");
      }

    bool cachedRay(const btVector3& from, const btVector3& to, btBroadphaseRayCallback& callback,
                   const btVector3& boxMin, const btVector3& boxMax,
                   btAlignedObjectArray<const btDbvtNode*>& stack) {
      if(!vertical || from.x()!=to.x() || from.z()!=to.z() || from.y()==to.y())
        return false;
      // Only use this for short vertical probes with an ordinary normalized
      // direction. Both Bullet trees visit child one first in both queries.
      const btScalar length = btFabs(to.y()-from.y());
      if(!(length<8 && callback.m_lambda_max<=length+0.001f && from.length2()<1.e8f &&
           btFabs(callback.m_rayDirectionInverse.y())>=0.9999f && btFabs(callback.m_rayDirectionInverse.y())<=1.0001f &&
           btFabs(callback.m_rayDirectionInverse.x())>1.e12f && btFabs(callback.m_rayDirectionInverse.z())>1.e12f))
        return false;
      btVector3 lo = from, hi = from;
      lo.setMin(to);
      hi.setMax(to);
      const btVector3 pad(0.02f,0.02f,0.02f);
      auto* c = lookup(lo+boxMin-pad,hi+boxMax+pad);
      if(!c)
        return false;
#if defined(RGDS_QA)
      ++land.treeRays;
#endif

      Collect expected;
      if(fixed) {
        Forward dynamic(callback);
        m_sets[0].rayTestInternal(m_sets[0].m_root,from,to,callback.m_rayDirectionInverse,
                                  callback.m_signs,callback.m_lambda_max,boxMin,boxMax,stack,dynamic);
        }
      const auto end = callback.m_lambda_max;
      if(check) {
        for(size_t n=fixed ? 1 : 0; n<2; ++n)
          m_sets[n].rayTestInternal(m_sets[n].m_root,from,to,callback.m_rayDirectionInverse,
                               callback.m_signs,end,boxMin,boxMax,stack,expected);
        }
      size_t i = 0;
      const auto before = revision;
      c->busy = true;
      for(auto proxy:c->proxies) {
        const btVector3 bounds[] = {proxy->leaf->volume.Mins()-boxMax,proxy->leaf->volume.Maxs()-boxMin};
        btScalar t = 1.f;
        if(!btRayAabb2(from,callback.m_rayDirectionInverse,callback.m_signs,bounds,t,0.f,end))
          continue;
        if(check && (i>=expected.proxies.size() || proxy!=expected.proxies[i++]))
          throw std::logic_error("QA ray broadphase order changed");
        callback.process(proxy);
        if(c->epoch!=epoch || before!=revision)
          throw std::logic_error("QA tree mutated during ray callback");
        }
      c->busy = false;
      if(check && i!=expected.proxies.size())
        throw std::logic_error("QA ray broadphase omitted a candidate");
      return true;
      }

  private:
    struct Forward final : btDbvt::ICollide {
      explicit Forward(btBroadphaseAabbCallback& dest) : dest(dest) {}
      void Process(const btDbvtNode* node) override {
        dest.process(static_cast<const btDbvtProxy*>(node->data));
        }
      btBroadphaseAabbCallback& dest;
      };
    struct Collect final : btBroadphaseAabbCallback, btDbvt::ICollide {
      void Process(const btDbvtNode* node) override {
        proxies.push_back(static_cast<const btDbvtProxy*>(node->data));
        }
      bool process(const btBroadphaseProxy* proxy) override {
        proxies.push_back(static_cast<const btDbvtProxy*>(proxy));
        return true;
        }
      std::vector<const btDbvtProxy*> proxies;
      };
    struct Cell {
      std::vector<const btDbvtProxy*> proxies;
      uint64_t epoch = 0, stamp = 0;
      int x = 0, y = 0, z = 0;
      bool busy = false;
      };

    void invalidate(bool changesFixed=true) {
      if(cache && (!fixed || changesFixed)) {
        epoch = serial.fetch_add(1,std::memory_order_relaxed);
#if defined(RGDS_QA)
        ++land.treeUpdates;
#endif
        }
      }

    static size_t tile(int x, int z) {
      return (uint32_t(x)&63u) | ((uint32_t(z)&63u)<<6);
      }

    void change(const btDbvtProxy& proxy) {
      if(!local) {
        invalidate(proxy.stage==STAGECOUNT);
        return;
        }
      // In this Bullet revision insertion replaces one leaf by a parent
      // and removal lifts its sibling. Neither can reorder other leaves.
      // Drop every cell touching the old or new padded leaf. Tree-wide
      // optimizations and rotations still invalidate all cells.
      const auto& lo = proxy.leaf->volume.Mins();
      const auto& hi = proxy.leaf->volume.Maxs();
      if(!(lo.length2()<1.e12f && hi.length2()<1.e12f)) {
        invalidate();
        return;
        }
      // Cell origins are 2 m apart and cells extend 4 m in +X/+Z. Mark
      // the preceding 16 m tile on each axis, including exact boundaries.
      const int left = int(std::floor(lo.x()/16.f))-1;
      const int back = int(std::floor(lo.z()/16.f))-1;
      const int right = int(std::floor(hi.x()/16.f));
      const int front = int(std::floor(hi.z()/16.f));
      if(right<left || front<back || right-left>8 || front-back>8) {
        invalidate();
        return;
        }
#if defined(RGDS_QA)
      ++land.treeUpdates;
#endif
      ++revision;
      for(int z=back; z<=front; ++z)
        for(int x=left; x<=right; ++x)
          stamps[tile(x,z)] = revision;
      }

    Cell* lookup(const btVector3& lo, const btVector3& hi) {
      // Metres. Explicit containment handles large bodies and boundary cases.
      if(!(lo.length2()<1.e12f))
        return nullptr;
      const auto x = int(std::floor(lo.x()*0.5f));
      const auto y = int(std::floor(lo.y()*0.125f));
      const auto z = int(std::floor(lo.z()*0.5f));
      const btVector3 origin(float(x)*2.f,float(y)*8.f,float(z)*2.f);
      const auto end = origin+btVector3(4,16,4);
      if(!btDbvtVolume::FromMM(origin,end).Contain(btDbvtVolume::FromMM(lo,hi)))
        return nullptr;

      static thread_local std::vector<Cell> cells(2048);
      auto key = uint32_t(x)*73856093u ^ uint32_t(y)*19349663u ^ uint32_t(z)*83492791u;
      auto& c = cells[key&(cells.size()-1)];
      if(c.busy)
        return nullptr;
#if defined(RGDS_QA)
      ++land.treeQueries;
#endif
      const auto stamp = local ? stamps[tile(x>>3,z>>3)] : 0;
      if(c.epoch==epoch && c.stamp==stamp && c.x==x && c.y==y && c.z==z) {
#if defined(RGDS_QA)
        ++land.treeHits;
#endif
        return &c;
        }

      Collect result;
      result.proxies.swap(c.proxies);
      result.proxies.clear();
      if(fixed)
        m_sets[1].collideTV(m_sets[1].m_root,btDbvtVolume::FromMM(origin,end),result);
      else
        btDbvtBroadphase::aabbTest(origin,end,result);
      c.proxies.swap(result.proxies);
      c.x = x;
      c.y = y;
      c.z = z;
      c.epoch = epoch;
      c.stamp = stamp;
      return &c;
      }

    static inline std::atomic<uint64_t> serial{1};
    uint64_t epoch = serial.fetch_add(1,std::memory_order_relaxed);
    const bool fixed = enabled("fixedtree");
    const bool local = enabled("localtree");
    const bool cache = fixed || local || enabled("boxes");
    const bool vertical = fixed || (cache && enabled("vertical"));
    const bool check = enabled("check_boxes");
    uint64_t revision = 0;
    std::vector<uint64_t> stamps = std::vector<uint64_t>(local ? 4096 : 0);
  };
}
