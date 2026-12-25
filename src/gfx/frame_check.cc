#include "gfx/frame_check.h"

#include <algorithm>
#include <cmath>

namespace twb::gfx {
namespace {

constexpr size_t kMaxDepth = 512;  // of clips, transforms and layers within each other
constexpr size_t kMaxStops = 128;
constexpr size_t kMaxFilters = 20;
constexpr float kMaxSigma = 5000;
// Beyond this, float coordinates no longer resolve single pixels.
constexpr float kMaxCoordinate = 1 << 23;

template <typename... T>
struct Overloaded : T... {
  using T::operator()...;
};
template <typename... T>
Overloaded(T...) -> Overloaded<T...>;

bool isSane(float v) { return std::abs(v) <= kMaxCoordinate; }
bool isSane(const Rect& r) {
  return isSane(r.x) && isSane(r.y) && r.w >= 0 && r.h >= 0 && isSane(r.w) && isSane(r.h);
}

bool isSane(const Corners& c) {
  const auto isRadius = [](float v) { return v >= 0 && isSane(v); };
  return std::all_of(std::begin(c.x), std::end(c.x), isRadius) && std::all_of(std::begin(c.y), std::end(c.y), isRadius);
}
bool isSane(const Widths& w) {
  return w.top >= 0 && w.right >= 0 && w.bottom >= 0 && w.left >= 0 && isSane(w.top) && isSane(w.right) && isSane(w.bottom) && isSane(w.left);
}
bool isSane(const Transform& t) {
  return isSane(t.a) && isSane(t.b) && isSane(t.c) && isSane(t.d) && isSane(t.e) && isSane(t.f) && isSane(t.g) && isSane(t.h) && isSane(t.i);
}
bool isSane(const Gradient& g) {
  if (g.stops.empty() || g.stops.size() > kMaxStops || !isSane(g.x) || !isSane(g.y) || !isSane(g.x2) || !isSane(g.y2)) return false;
  if (g.kind == Gradient::Kind::Radial && (g.x2 < 0 || g.y2 < 0)) return false;
  for (size_t i = 0; i < g.stops.size(); ++i) {
    if (!isSane(g.stops[i].at) || (i > 0 && g.stops[i].at < g.stops[i - 1].at)) return false;
  }
  return true;
}
bool isSane(const std::vector<Filter>& filters) {
  return filters.size() <= kMaxFilters && std::all_of(filters.begin(), filters.end(), [](const Filter& f) {
    return f.sigma >= 0 && f.sigma <= kMaxSigma && isSane(f.dx) && isSane(f.dy) &&
           std::all_of(f.matrix.begin(), f.matrix.end(), [](float v) { return isSane(v); });
  });
}

}  // namespace

bool areValid(std::span<const DisplayItem> items, const std::function<bool(ImageId)>& hasImage, bool hasAtlas, bool mayEmbed) {
  // What has begun has to end in the opposite order.
  enum class Open { Clip, Transform, Layer, Mask };
  std::vector<Open> open;
  const auto begin = [&](Open what) {
    open.push_back(what);
    return open.size() <= kMaxDepth;
  };
  const auto end = [&](Open what) {
    if (open.empty() || open.back() != what) return false;
    open.pop_back();
    return true;
  };
  for (const DisplayItem& item : items) {
    const bool ok = std::visit(
        Overloaded{
            [](const FillRect& f) { return isSane(f.rect) && isSane(f.corners) && isSane(f.border) && f.sides <= kAllSides; },
            [](const FillGradient& f) { return isSane(f.rect) && isSane(f.corners) && isSane(f.gradient) && isSane(f.tile); },
            [&](const DrawImage& d) {
              return isSane(d.rect) && hasImage(d.image) && isSane(d.corners) && isSane(d.tile) && isSane(d.part);
            },
            [](const DrawShadow& d) {
              return isSane(d.shape) && isSane(d.corners) && isSane(d.inside) && d.sigma >= 0 && d.sigma <= kMaxSigma;
            },
            [&](const DrawGlyphs& d) {
              for (const Glyph& g : d.glyphs) {
                if (!hasAtlas || !isSane(g.x) || !isSane(g.y) ||
                    uint32_t{g.atlasX} + g.width > kAtlasSize ||
                    uint32_t{g.atlasY} + g.height > kAtlasSize) {
                  return false;
                }
              }
              return d.scale > 0 && isSane(d.scale);
            },
            [&](const PushClip& c) { return isSane(c.rect) && isSane(c.corners) && begin(Open::Clip); },
            [&](const PopClip&) { return end(Open::Clip); },
            [&](const PushTransform& t) { return isSane(t.transform) && begin(Open::Transform); },
            [&](const PopTransform&) { return end(Open::Transform); },
            [&](const PushLayer& l) { return isSane(l.bounds) && isSane(l.filters) && isSane(l.backdrop) && begin(Open::Layer); },
            [&](const BeginMask&) { return end(Open::Layer) && begin(Open::Mask); },
            [&](const PopLayer&) { return end(Open::Layer) || end(Open::Mask); },
            [&](const EmbedSurface& e) {
              return mayEmbed && e.surface != 0 && isSane(e.rect);
            },
        },
        item);
    if (!ok) return false;
  }
  return open.empty();
}

}  // namespace twb::gfx
