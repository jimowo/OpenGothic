#pragma once

#include "graphics/mesh/submesh/packedmesh.h"

#include <array>
#include <bit>
#include <cmath>

namespace Rgds::Qa {

// Bound the potential savings before doing any offline mesh conversion. Collapse
// only interior edges in rigid patches. Keep seams, skin weights and materials.
inline auto coarseMesh(const PackedMesh& mesh, const std::vector<uint8_t>& source) -> std::vector<uint8_t> {
  auto result = source;
  for(size_t m=0; m<source.size()/(PackedMesh::MaxInd+1); ++m) {
    const auto* v = mesh.verticesA.data()+m*PackedMesh::MaxVert;
    auto* ix = result.data()+m*(PackedMesh::MaxInd+1);
    auto& count = ix[PackedMesh::MaxInd];
    std::array<uint64_t, PackedMesh::MaxVert> ring{}, border{};
    for(unsigned t=0; t<count; t+=3) {
      for(unsigned i=0; i<3; ++i) {
        const auto a = ix[t+i], b = ix[t+(i+1)%3];
        ring[a] |= uint64_t(1)<<b;
        ring[b] |= uint64_t(1)<<a;
        border[a] ^= uint64_t(1)<<b;
        border[b] ^= uint64_t(1)<<a;
        }
      }

    uint64_t reserved = 0;
    for(unsigned a=0; a<PackedMesh::MaxVert; ++a) {
      if(!ring[a] || border[a] || v[a].weights[0]!=1.f || ((reserved>>a)&1))
        continue;
      auto adjacent = ring[a];
      unsigned target = a;
      float best = 36.f;
      while(adjacent) {
        const auto b = unsigned(std::countr_zero(adjacent));
        adjacent &= adjacent-1;
        if(((reserved>>b)&1) || v[b].weights[0]!=1.f || v[a].boneId[0]!=v[b].boneId[0] ||
           std::popcount(ring[a]&ring[b])!=2)
          continue;
        float dist = 0, cosine = 0;
        for(unsigned k=0; k<3; ++k) {
          const auto delta = v[a].pos[0][k]-v[b].pos[0][k];
          dist += delta*delta;
          cosine += v[a].norm[k]*v[b].norm[k];
          }
        if(dist>=best || cosine<0.85f || std::abs(v[a].uv[0]-v[b].uv[0])>0.1f ||
           std::abs(v[a].uv[1]-v[b].uv[1])>0.1f)
          continue;
        target = b;
        best = dist;
        }
      if(target==a)
        continue;
      reserved |= ring[a] | ring[target] | (uint64_t(1)<<a) | (uint64_t(1)<<target);
      unsigned n = 0;
      for(unsigned t=0; t<count; t+=3) {
        auto p = ix[t], q = ix[t+1], r = ix[t+2];
        if(p==a)
          p = uint8_t(target);
        if(q==a)
          q = uint8_t(target);
        if(r==a)
          r = uint8_t(target);
        if(p==q || p==r || q==r)
          continue;
        ix[n++] = p;
        ix[n++] = q;
        ix[n++] = r;
        }
      count = uint8_t(n);
      }
    }
  return result;
  }
}
