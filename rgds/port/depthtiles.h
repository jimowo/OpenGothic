#pragma once

#include <arm_neon.h>
#include <cstddef>
#include <cstdint>
#include <cstring>

namespace Rgds::Qa {

// Scan each row in order. A pair of reductions produces the maxima for
// four adjacent 8-pixel runs. Combine eight rows without changing the
// full-resolution pixels that the partial-tile tests need.
template<bool Copy>
inline void scanDepth(const float* src, float* pixels, float* tiles, uint32_t width, uint32_t height) {
  for(uint32_t y=0; y<height; ++y) {
    auto* line = tiles+(y/8)*(width/8);
    for(uint32_t x=0; x<width; x+=32) {
      const auto a = vld1q_f32_x4(src);
      const auto b = vld1q_f32_x4(src+16);
      if constexpr(Copy) {
        vst1q_f32_x4(pixels,a);
        vst1q_f32_x4(pixels+16,b);
        pixels += 32;
        }
      src += 32;
      const auto lo = vpmaxq_f32(vmaxq_f32(a.val[0],a.val[1]),vmaxq_f32(a.val[2],a.val[3]));
      const auto hi = vpmaxq_f32(vmaxq_f32(b.val[0],b.val[1]),vmaxq_f32(b.val[2],b.val[3]));
      const auto prev = y%8==0 ? vdupq_n_f32(0) : vld1q_f32(line);
      vst1q_f32(line,vmaxq_f32(prev,vpmaxq_f32(lo,hi)));
      line += 4;
      }
    }
  }

// Scope to the synchronous host read. Never redirect unrelated buffer reads.
class DepthCopy {
  public:
    DepthCopy(float* pixels, float* tiles, uint32_t width, uint32_t height, bool check)
      : pixels(pixels), tiles(tiles), width(width), height(height), check(check) {
      active = this;
      }

    ~DepthCopy() {
      active = nullptr;
      }

    static bool copy(void* dest, const void* src, size_t bytes) {
      auto* a = active;
      if(!a || dest!=a->pixels || bytes!=size_t(a->width)*a->height*sizeof(float))
        return false;
      scanDepth<true>(static_cast<const float*>(src),a->pixels,a->tiles,a->width,a->height);
      a->done = !a->check || std::memcmp(dest,src,bytes)==0;
      return true;
      }

    bool done = false;

  private:
    inline static thread_local DepthCopy* active = nullptr;
    float* pixels;
    float* tiles;
    uint32_t width;
    uint32_t height;
    bool check;
  };
}
