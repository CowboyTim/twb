#pragma once

#include <cmath>
#include <optional>

#include "gfx/canvas.h"

namespace twb::layout {

// Draws on a canvas with the coordinates of the page.
class Pen {
 public:
  // Keeps device coordinates in the range that the GPU process accepts.
  static constexpr float kFarAway = 1 << 17;
  // Text may stick out of its box, by accents or slanted letters for example.
  static constexpr float kInkMargin = 32;

  // Everything that can change while drawing.
  struct State {
    float scale = 1, dx = 0, dy = 0;  // device pixel = scale * x + dx
    gfx::Rect view;                   // what can be seen, on the page
    float opacity = 1;
    bool isExact = true;  // no transform between here and the screen's pixels
  };

  Pen(gfx::Canvas& canvas, const State& state) : canvas_(canvas), s_(state) {}

  gfx::Canvas& canvas() { return canvas_; }
  State& state() { return s_; }
  float scale() const { return s_.scale; }

  static float bounded(float v) {
    if (!(v > -kFarAway)) return -kFarAway;  // also for NaN
    return std::min(v, kFarAway);
  }
  float exactX(float x) const { return x * s_.scale + s_.dx; }
  float exactY(float y) const { return y * s_.scale + s_.dy; }
  float snapped(float v) const { return s_.isExact ? std::round(v) : v; }
  // Edges are moved to whole pixels, so that neighbours neither overlap nor gape.
  gfx::Rect device(const gfx::Rect& r) const {
    const float x = bounded(snapped(exactX(r.x))), y = bounded(snapped(exactY(r.y)));
    return {x, y, std::max(0.f, bounded(snapped(exactX(r.right()))) - x), std::max(0.f, bounded(snapped(exactY(r.bottom()))) - y)};
  }
  gfx::Rect unsnapped(const gfx::Rect& r) const {
    return {bounded(exactX(r.x)), bounded(exactY(r.y)), std::min(kFarAway, r.w * s_.scale), std::min(kFarAway, r.h * s_.scale)};
  }
  gfx::Corners device(const gfx::Corners& c) const { return c.areSquare() ? gfx::Corners() : c.scaled(s_.scale, s_.scale); }
  // Borders and lines never vanish, and are as thick everywhere.
  float thickness(float width) const {
    if (!(width > 0)) return 0;
    return std::min(kFarAway, s_.isExact ? std::max(1.f, std::floor(width * s_.scale)) : width * s_.scale);
  }

  gfx::Color faded(gfx::Color c) const {
    c.a = static_cast<uint8_t>(std::lround(static_cast<float>(c.a) * s_.opacity));
    return c;
  }
  uint8_t alpha() const { return faded({}).a; }

  void fillDevice(const gfx::Rect& r, const gfx::Corners& corners, gfx::Color c) {
    c = faded(c);
    if (c.a != 0 && !r.empty()) canvas_.fillRoundedRect(r, corners, c);
  }
  void fill(const gfx::Rect& r, const gfx::Corners& corners, gfx::Color c) { fillDevice(device(r), device(corners), c); }

  bool isVisible(const gfx::Rect& r) const {
    const gfx::Rect& v = s_.view;
    return r.right() + kInkMargin > v.x && r.x - kInkMargin < v.right() && r.bottom() + kInkMargin > v.y && r.y - kInkMargin < v.bottom();
  }

  template <typename Draw>
  void clipped(const gfx::Rect& to, const gfx::Corners& corners, Draw draw) {
    const gfx::Rect d = device(to);
    if (d.empty()) return;
    canvas_.pushClip(d, device(corners));
    draw();
    canvas_.pop();
  }

  // Draws with a transform of the page. (x, y) is in the middle of what is drawn.
  template <typename Draw>
  void transformed(const gfx::Transform& t, float x, float y, Draw draw) {
    const auto back = t.inverse();
    if (!back) return;
    const State before = s_;
    // Text stays sharp if it is drawn at its real size.
    const bool isSimple = t.isUpright() && t.a == t.d && t.a * s_.scale < 64;
    if (isSimple) {
      s_.dx += s_.scale * t.e;
      s_.dy += s_.scale * t.f;
      s_.scale *= t.a;
    } else {
      const gfx::Transform to{s_.scale, 0, 0, s_.scale, s_.dx, s_.dy}, from{1 / s_.scale, 0, 0, 1 / s_.scale, -s_.dx / s_.scale, -s_.dy / s_.scale};
      canvas_.pushTransform(to * t * from, exactX(x), exactY(y));
      s_.isExact = false;
    }
    s_.view = back->boundsOf(before.view).value_or(gfx::Rect{-1e6f, -1e6f, 2e6f, 2e6f});
    draw();
    if (!isSimple) canvas_.pop();
    s_ = before;
  }

 private:
  gfx::Canvas& canvas_;
  State s_;
};

}  // namespace twb::layout
