#include "gpu/compositor.h"

#include <algorithm>
#include <cmath>
#include <type_traits>

#include "base/log.h"
#include "gpu/composer.h"

namespace twb::gpu {
namespace {

using namespace gfx;

constexpr uint32_t kMaxImageSide = 8192;
constexpr uint64_t kMaxImageBytes = 512u << 20;  // per surface
constexpr size_t kMaxImages = 1024;              // per surface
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

Compositor::~Compositor() {
  while (!surfaces_.empty()) removeSurface(surfaces_.begin()->first);
}

void Compositor::addSurface(SurfaceId id) {
  const bool added = surfaces_.try_emplace(id).second;
  TWB_CHECK(added) << "surface " << id << " exists";
}

void Compositor::removeSurface(SurfaceId id) {
  const auto it = surfaces_.find(id);
  if (it == surfaces_.end()) return;
  if (it->second.atlas) textures_.destroy(it->second.atlas);
  for (const auto& [image, data] : it->second.images) textures_.destroy(data.texture);
  surfaces_.erase(it);
}

bool Compositor::isValid(SurfaceId id, const Surface& surface, const Frame& frame) const {
  // The images as they will be after this frame's changes.
  std::unordered_map<ImageId, uint64_t> images;
  uint64_t bytes = 0;
  for (const auto& [image, data] : surface.images) {
    images.emplace(image, data.bytes);
    bytes += data.bytes;
  }
  for (const ImageId image : frame.removedImages) {
    const auto it = images.find(image);
    if (it == images.end()) return false;
    bytes -= it->second;
    images.erase(it);
  }
  for (const NewImage& n : frame.newImages) {
    if (n.width == 0 || n.height == 0 || n.width > kMaxImageSide || n.height > kMaxImageSide) {
      return false;
    }
    const uint64_t size = uint64_t{n.width} * n.height * 4;
    if (n.rgba.size() != size || !images.emplace(n.id, size).second) return false;
    bytes += size;
  }
  if (bytes > kMaxImageBytes || images.size() > kMaxImages) return false;

  for (const AtlasUpdate& u : frame.atlasUpdates) {
    if (u.width == 0 || u.height == 0 || uint32_t{u.x} + u.width > kAtlasSize ||
        uint32_t{u.y} + u.height > kAtlasSize ||
        u.coverage.size() != size_t{u.width} * u.height) {
      return false;
    }
  }

  const bool hasAtlas = surface.atlas != 0 || !frame.atlasUpdates.empty();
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
  for (const DisplayItem& item : frame.items) {
    const bool ok = std::visit(
        Overloaded{
            [](const FillRect& f) { return isSane(f.rect) && isSane(f.corners) && isSane(f.border) && f.sides <= kAllSides; },
            [](const FillGradient& f) { return isSane(f.rect) && isSane(f.corners) && isSane(f.gradient) && isSane(f.tile); },
            [&](const DrawImage& d) {
              return isSane(d.rect) && images.contains(d.image) && isSane(d.corners) && isSane(d.tile) && isSane(d.part);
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
              // Only the browser combines surfaces, so there can be no cycles.
              return id == kRoot && e.surface != kRoot && isSane(e.rect);
            },
        },
        item);
    if (!ok) return false;
  }
  return open.empty();
}

bool Compositor::submit(SurfaceId id, Frame frame) {
  const auto it = surfaces_.find(id);
  if (it == surfaces_.end() || !isValid(id, it->second, frame)) return false;
  Surface& s = it->second;
  for (const ImageId image : frame.removedImages) {
    textures_.destroy(s.images.at(image).texture);
    s.images.erase(image);
  }
  for (const NewImage& n : frame.newImages) {
    const TextureId t = textures_.create(n.width, n.height, TextureFormat::Rgba);
    textures_.update(t, 0, 0, n.width, n.height, n.rgba);
    s.images.emplace(n.id, Image{t, n.rgba.size()});
  }
  if (!frame.atlasUpdates.empty() && s.atlas == 0) {
    s.atlas = textures_.create(kAtlasSize, kAtlasSize, TextureFormat::Coverage);
  }
  for (const AtlasUpdate& u : frame.atlasUpdates) {
    textures_.update(s.atlas, u.x, u.y, u.width, u.height, u.coverage);
  }
  s.items = std::move(frame.items);
  return true;
}

DrawList Compositor::compose(uint32_t width, uint32_t height) const {
  Composer out(width, height);
  if (const auto root = surfaces_.find(kRoot); root != surfaces_.end()) append(root->second, out);
  return out.finish();
}

void Compositor::append(const Surface& s, Composer& out) const {
  const Composer::Resources resources{
      s.atlas, [&](ImageId id) { return s.images.at(id).texture; },
      [&](Composer& to, const EmbedSurface& e) {
        // Gone if its process has just died.
        const auto child = surfaces_.find(e.surface);
        if (child != surfaces_.end()) to.within(e.rect, [&] { append(child->second, to); });
      }};
  out.add(s.items, resources);
}

}  // namespace twb::gpu
