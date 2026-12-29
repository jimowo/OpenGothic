#pragma once

#include <algorithm>
#include <cstdint>
#include <cstring>
#include <string_view>
#include <utility>
#include <vector>

namespace Rgds {
class Glyphs {
  public:
    static constexpr int cell = 32, side = 2048, em = 26;
    struct Glyph {
      uint16_t code, width;
    };

    bool load(std::vector<uint8_t> data) {
      uint32_t count = 0;
      if(data.size() < sizeof(count))
        return false;
      std::memcpy(&count, data.data(), sizeof(count));
      if(count == 0 || count > 8192)
        return false;
      const size_t bytes = 4 + count * sizeof(Glyph);
      if(data.size() < bytes || (data.size()-bytes)%side != 0 ||
         (data.size()-bytes)/side < size_t(y(int(count)-1)+cell) || (data.size()-bytes)/side > 4096)
        return false;
      table.resize(count);
      std::memcpy(table.data(), data.data()+4, count*sizeof(Glyph));
      pixels = std::move(data);
      return true;
    }

    const uint8_t* bitmap() const { return pixels.data()+4+table.size()*sizeof(Glyph); }
    bool ready() const { return !table.empty(); }
    int height() const { return int((pixels.size()-4-table.size()*sizeof(Glyph))/side); }
    bool supports(std::string_view text) const {
      while(!text.empty())
        if(table[size_t(next(text))].code==0x25a1)
          return false;
      return true;
    }
    int advance(int index, int size) const {
      return std::max(1, (table[size_t(index)].width*size+em/2)/em);
    }

    int next(std::string_view& text) const {
      unsigned code = uint8_t(text.front());
      text.remove_prefix(1);
      if(code >= 0x80) {
        int length = code >= 0xe0 && code < 0xf0 ? 2 : code >= 0xc2 && code < 0xe0 ? 1 : 0;
        code &= length==2 ? 15 : 31;
        if(!length || text.size()<size_t(length))
          return find(0x25a1);
        for(int i=0;i<length;++i) {
          const auto ch = uint8_t(text.front());
          if((ch&0xc0)!=0x80)
            return find(0x25a1);
          code = (code<<6) | (ch&63);
          text.remove_prefix(1);
        }
      }
      return find(code);
    }

    static int x(int index) { return index%64*cell; }
    static int y(int index) { return index/64*cell; }

  private:
    int find(unsigned code) const {
      auto it = std::lower_bound(table.begin(), table.end(), code,
                                 [](Glyph g,unsigned c){return g.code<c;});
      if(it==table.end() || it->code!=code)
        return code==0x25a1 ? 0 : find(0x25a1);
      return int(it-table.begin());
    }
    std::vector<Glyph> table;
    std::vector<uint8_t> pixels;
};
}
