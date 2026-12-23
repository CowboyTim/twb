#pragma once

#include <algorithm>
#include <cstdint>

namespace twb::gfx {

struct Rect {
  float x = 0, y = 0, w = 0, h = 0;

  float right() const { return x + w; }
  float bottom() const { return y + h; }
  bool empty() const { return !(w > 0 && h > 0); }
  Rect translated(float dx, float dy) const { return {x + dx, y + dy, w, h}; }
  Rect intersected(const Rect& o) const {
    const float l = std::max(x, o.x), t = std::max(y, o.y);
    return {l, t, std::max(0.f, std::min(right(), o.right()) - l),
            std::max(0.f, std::min(bottom(), o.bottom()) - t)};
  }

  template <typename V>
  void visit(V& v) { v(x, y, w, h); }
};

// 8-bit sRGB with straight alpha.
struct Color {
  uint8_t r = 0, g = 0, b = 0, a = 255;

  // 0xRRGGBB, opaque.
  static constexpr Color rgb(uint32_t hex) {
    return {static_cast<uint8_t>(hex >> 16), static_cast<uint8_t>(hex >> 8),
            static_cast<uint8_t>(hex), 255};
  }
  template <typename V>
  void visit(V& v) { v(r, g, b, a); }
};

}  // namespace twb::gfx
