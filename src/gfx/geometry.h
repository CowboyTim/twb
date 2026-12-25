#pragma once

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <optional>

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
  bool operator==(const Color&) const = default;
  template <typename V>
  void visit(V& v) { v(r, g, b, a); }
};

// The horizontal and vertical radii of the corners: top left, top right, bottom
// right, bottom left.
struct Corners {
  float x[4] = {}, y[4] = {};

  constexpr Corners(float radius = 0) {
    for (int i = 0; i < 4; ++i) x[i] = y[i] = radius;
  }
  bool areSquare() const {
    for (int i = 0; i < 4; ++i) {
      if (x[i] > 0 && y[i] > 0) return false;
    }
    return true;
  }
  // Those of a shape whose edges are this much further in. Negative: further out,
  // where square corners stay square.
  Corners inside(float top, float right, float bottom, float left) const {
    Corners out;
    const float dx[4] = {left, right, right, left}, dy[4] = {top, top, bottom, bottom};
    for (int i = 0; i < 4; ++i) {
      if (!(x[i] > 0 && y[i] > 0)) continue;
      out.x[i] = std::max(0.f, x[i] - dx[i]);
      out.y[i] = std::max(0.f, y[i] - dy[i]);
    }
    return out;
  }
  Corners scaled(float sx, float sy) const {
    Corners out;
    for (int i = 0; i < 4; ++i) {
      out.x[i] = x[i] * sx;
      out.y[i] = y[i] * sy;
    }
    return out;
  }
  template <typename V>
  void visit(V& v) { v(x[0], x[1], x[2], x[3], y[0], y[1], y[2], y[3]); }
};

// How thick something is on each side.
struct Widths {
  float top = 0, right = 0, bottom = 0, left = 0;

  constexpr Widths(float all = 0) : top(all), right(all), bottom(all), left(all) {}
  constexpr Widths(float t, float r, float b, float l) : top(t), right(r), bottom(b), left(l) {}
  bool isZero() const { return !(top > 0 || right > 0 || bottom > 0 || left > 0); }
  template <typename V>
  void visit(V& v) { v(top, right, bottom, left); }
};

// A projection of the plane:
//   x' = (a x + c y + e) / w,  y' = (b x + d y + f) / w,  w = g x + h y + i
struct Transform {
  float a = 1, b = 0, c = 0, d = 1, e = 0, f = 0, g = 0, h = 0, i = 1;

  static Transform translation(float x, float y) { return {1, 0, 0, 1, x, y}; }
  static Transform scaling(float x, float y) { return {x, 0, 0, y, 0, 0}; }

  bool isTranslation() const { return a == 1 && d == 1 && b == 0 && c == 0 && isFlat(); }
  // Whether upright rectangles stay that way, and are not mirrored.
  bool isUpright() const { return b == 0 && c == 0 && a > 0 && d > 0 && isFlat(); }
  bool isFlat() const { return g == 0 && h == 0 && i == 1; }

  // First `o`, then this.
  Transform operator*(const Transform& o) const {
    return {a * o.a + c * o.b + e * o.g, b * o.a + d * o.b + f * o.g,
            a * o.c + c * o.d + e * o.h, b * o.c + d * o.d + f * o.h,
            a * o.e + c * o.f + e * o.i, b * o.e + d * o.f + f * o.i,
            g * o.a + h * o.b + i * o.g, g * o.c + h * o.d + i * o.h, g * o.e + h * o.f + i * o.i};
  }
  double determinant() const {
    const double A = a, B = b, C = c, D = d, E = e, F = f, G = g, H = h, I = i;
    return A * (D * I - F * H) - C * (B * I - F * G) + E * (B * H - D * G);
  }
  // Nothing if it flattens the plane to a line or a point.
  std::optional<Transform> inverse() const {
    const double det = determinant();
    if (!(std::abs(det) > 1e-20)) return std::nullopt;
    const double A = a, B = b, C = c, D = d, E = e, F = f, G = g, H = h, I = i;
    double m[9] = {D * I - F * H, F * G - B * I, E * H - C * I, A * I - E * G, C * F - E * D,
                   E * B - A * F, B * H - D * G, C * G - A * H, A * D - B * C};
    // Keeps i at 1, where that is possible, as projections have no scale.
    const double by = std::abs(m[8]) > 1e-20 && G == 0 && H == 0 ? m[8] : det;
    for (double& v : m) v /= by;
    Transform out;
    float* const to[9] = {&out.a, &out.b, &out.c, &out.d, &out.e, &out.f, &out.g, &out.h, &out.i};
    for (int k = 0; k < 9; ++k) *to[k] = static_cast<float>(m[k]);
    if (G == 0 && H == 0) out.g = out.h = 0;
    return out;
  }
  // False behind the eye.
  bool map(float x, float y, float& outX, float& outY) const {
    const float w = g * x + h * y + i;
    if (!(w > 1e-4f)) return false;
    outX = (a * x + c * y + e) / w;
    outY = (b * x + d * y + f) / w;
    return true;
  }
  // What a rectangle covers. Nothing if part of it is behind the eye.
  std::optional<Rect> boundsOf(const Rect& r) const {
    float l = 0, t = 0, right = 0, bottom = 0;
    for (int k = 0; k < 4; ++k) {
      float x, y;
      if (!map(k & 1 ? r.right() : r.x, k & 2 ? r.bottom() : r.y, x, y)) return std::nullopt;
      l = k ? std::min(l, x) : x;
      t = k ? std::min(t, y) : y;
      right = k ? std::max(right, x) : x;
      bottom = k ? std::max(bottom, y) : y;
    }
    return Rect{l, t, right - l, bottom - t};
  }
  // How much larger things get at a point. The same everywhere, if it is flat.
  float scaleAt(float x, float y) const {
    const float w = std::abs(g * x + h * y + i);
    return w > 1e-4f ? static_cast<float>(std::sqrt(std::abs(determinant()) / static_cast<double>(w * w * w))) : 1;
  }
  // How much larger things get by it, about.
  float scale() const {
    const float s = std::sqrt(std::abs(a * d - b * c));
    return i != 0 ? s / std::abs(i) : s;
  }

  template <typename V>
  void visit(V& v) { v(a, b, c, d, e, f, g, h, i); }
};

}  // namespace twb::gfx
