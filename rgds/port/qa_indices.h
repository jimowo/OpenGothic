#pragma once

#include "qa.h"
#include "qa_worker.h"
#include <Tempest/IndexBuffer>
#include <arm_neon.h>
#include <cstring>
#include <memory>
#include <vector>

namespace Rgds::Qa {

// A source may leave its bucket during teardown. Keep the exact bytes
// alive until the worker joins, even if a mesh has already been released.
class MeshIndices {
  public:
    using Bytes = std::vector<uint8_t>;
    static constexpr uint32_t maxInd = 192;

    void operator=(Bytes blocks) {
      counts.clear();
      if(enabled("borrow")) {
        counts.reserve(blocks.size()/(maxInd+1));
        for(size_t i=maxInd; i<blocks.size(); i+=maxInd+1)
          counts.push_back(blocks[i]);
        }
      storage = std::make_shared<const Bytes>(std::move(blocks));
      }

    const Bytes& get() const { return *storage; }
    const uint8_t* data() const { return storage->data(); }
    uint32_t count(uint32_t meshlet) const { return counts[meshlet]; }

  private:
    friend class IndexUpload;
    std::shared_ptr<const Bytes> storage;
    Bytes counts;
  };

// Own the compact source data while a worker expands it. The main thread
// can record commands with exact offsets and counts before the upload ends.
// The render thread joins before queue submission, including check mode.
class IndexUpload {
  public:
    static constexpr uint32_t maxInd = MeshIndices::maxInd;

    bool borrow(const MeshIndices& src) {
      if(!useViews)
        return false;
      sources.push_back(src.storage);
      return true;
      }

    void begin() {
      join();
      // The LOD experiment selects a different byte stream per meshlet.
      static const bool direct = enabled("borrow");
      useViews = direct && current.mode!=Mode::Lod;
      views.clear();
      packets.clear();
      ranges.clear();
      }

    void add(const uint8_t* data, uint32_t base, uint32_t count) {
      if(!count)
        return;
      if(useViews)
        views.push_back({data,base,count});
      else
        packets.emplace_back(data,base,count);
      }

    void finish(uint32_t offset) {
      ranges.push_back({offset,useViews ? views.size() : packets.size()});
      }

    void start(uint8_t slot, Tempest::IndexBuffer<uint32_t>& buf) {
      if(ranges.empty()) {
        sources.clear();
        return;
        }
      target = &buf;
      task.start(slot,[this](int) {
#if defined(RGDS_QA)
        const auto start = micros();
#endif
        if(useViews)
          expand(views);
        else
          expand(packets);
#if defined(RGDS_QA)
        elapsed = micros()-start;
#endif
        });
      }

    void join() {
      if(!target)
        return;
#if defined(RGDS_QA)
      const auto start = micros();
#endif
      task.wait();
      sources.clear();
#if defined(RGDS_QA)
      current.indexWait += micros()-start;
      current.indexWork += elapsed;
#endif
      target = nullptr;
      }

  private:
    template<class T>
    void expand(const std::vector<T>& blocks) {
      size_t first = 0;
      for(auto& range:ranges) {
        const auto capacity = (range.end-first)*maxInd;
        if(indices.size()<capacity)
          indices.resize(capacity);
        size_t n = 0;
        for(; first<range.end; ++first) {
          const auto& p = blocks[first];
          const auto offset = vdupq_n_u32(p.base);
          for(uint32_t j=0; j<p.count; j+=16) {
            auto* dst = indices.data()+n+j;
            const auto bytes = vld1q_u8(p.bytes+j);
            const auto lo = vmovl_u8(vget_low_u8(bytes));
            const auto hi = vmovl_high_u8(bytes);
            vst1q_u32(dst,    vaddw_u16(offset,vget_low_u16(lo)));
            vst1q_u32(dst+4,  vaddw_high_u16(offset,lo));
            vst1q_u32(dst+8,  vaddw_u16(offset,vget_low_u16(hi)));
            vst1q_u32(dst+12, vaddw_high_u16(offset,hi));
            }
          n += p.count;
          }
        target->update(indices.data(),size_t(range.offset)*sizeof(uint32_t),n*sizeof(uint32_t));
        }
      }

    struct View {
      const uint8_t* bytes;
      uint32_t base, count;
      };
    struct Packet {
      uint8_t bytes[maxInd];
      uint32_t base, count;
      Packet(const uint8_t* src, uint32_t first, uint32_t n) : base(first), count(n) {
        std::memcpy(bytes,src,sizeof(bytes));
        }
      };
    struct Range {
      uint32_t offset;
      size_t   end;
      };
    Tempest::IndexBuffer<uint32_t>* target = nullptr;
    bool useViews = false;
    std::vector<std::shared_ptr<const MeshIndices::Bytes>> sources;
    std::vector<View> views;
    std::vector<Packet> packets;
    std::vector<Range> ranges;
    std::vector<uint32_t> indices;
#if defined(RGDS_QA)
    Us elapsed = 0;
#endif
    SlotWorker task;
  };
}
