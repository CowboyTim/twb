#include "gpu/compositor.h"

#include <cmath>
#include <type_traits>

#include "base/log.h"

namespace twb::gpu {
namespace {

using namespace gfx;

constexpr uint32_t kMaxImageSide = 8192;
constexpr uint64_t kMaxImageBytes = 512u << 20;  // per surface
constexpr size_t kMaxImages = 1024;              // per surface
constexpr size_t kMaxClipDepth = 256;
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

void addQuad(DrawList& out, const Quad& q, TextureId texture) {
  const Rect visible = q.rect.intersected(q.clip);
  if (visible.empty()) return;
  // Solid quads ignore their texture, so they join whatever batch is open, and
  // an open batch without a texture takes the next one that comes.
  const bool joins = !out.batches.empty() &&
                     (texture == 0 || out.batches.back().texture == 0 ||
                      out.batches.back().texture == texture);
  if (!joins) out.batches.push_back({0, static_cast<uint32_t>(out.quads.size()), 0});
  Batch& b = out.batches.back();
  if (texture != 0) b.texture = texture;
  ++b.count;
  out.quads.push_back(q);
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
  size_t depth = 0;
  for (const DisplayItem& item : frame.items) {
    const bool ok = std::visit(
        Overloaded{
            [](const FillRect& f) {
              return isSane(f.rect) && f.radius >= 0 && isSane(f.radius) && f.thickness >= 0 &&
                     isSane(f.thickness);
            },
            [&](const DrawImage& d) {
              return isSane(d.rect) && images.contains(d.image) && d.radius >= 0 &&
                     isSane(d.radius) && isSane(d.tile);
            },
            [&](const DrawGlyphs& d) {
              for (const Glyph& g : d.glyphs) {
                if (!hasAtlas || !isSane(g.x) || !isSane(g.y) ||
                    uint32_t{g.atlasX} + g.width > kAtlasSize ||
                    uint32_t{g.atlasY} + g.height > kAtlasSize) {
                  return false;
                }
              }
              return true;
            },
            [&](const PushClip& c) { return isSane(c.rect) && ++depth <= kMaxClipDepth; },
            [&](const PopClip&) { return depth-- > 0; },
            [&](const EmbedSurface& e) {
              // Only the browser combines surfaces, so there can be no cycles.
              return id == kRoot && e.surface != kRoot && isSane(e.rect);
            },
        },
        item);
    if (!ok) return false;
  }
  return depth == 0;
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
  DrawList out;
  if (const auto root = surfaces_.find(kRoot); root != surfaces_.end()) {
    append(root->second, 0, 0, {0, 0, static_cast<float>(width), static_cast<float>(height)}, out);
  }
  return out;
}

void Compositor::append(const Surface& s, float dx, float dy, const Rect& clip,
                        DrawList& out) const {
  std::vector<Rect> clips{clip};
  for (const DisplayItem& item : s.items) {
    std::visit(
        Overloaded{
            [&](const FillRect& f) {
              addQuad(out,
                      {f.rect.translated(dx, dy), {}, clips.back(), f.color, f.radius, Quad::Solid,
                       f.thickness},
                      0);
            },
            [&](const DrawImage& d) {
              const bool tiled = !d.tile.empty();
              const Rect uv = tiled ? Rect{(d.rect.x - d.tile.x) / d.tile.w,
                                           (d.rect.y - d.tile.y) / d.tile.h, d.rect.w / d.tile.w,
                                           d.rect.h / d.tile.h}
                                    : Rect{0, 0, 1, 1};
              addQuad(out,
                      {d.rect.translated(dx, dy), uv, clips.back(), {0, 0, 0, d.opacity}, d.radius,
                       tiled ? Quad::Tiled : Quad::Image},
                      s.images.at(d.image).texture);
            },
            [&](const DrawGlyphs& d) {
              constexpr float kUnit = 1.f / kAtlasSize;
              for (const Glyph& g : d.glyphs) {
                const auto w = static_cast<float>(g.width), h = static_cast<float>(g.height);
                addQuad(out,
                        {Rect{g.x, g.y, w, h}.translated(dx, dy),
                         {static_cast<float>(g.atlasX) * kUnit, static_cast<float>(g.atlasY) * kUnit,
                          w * kUnit, h * kUnit},
                         clips.back(), d.color, 0, Quad::Coverage},
                        s.atlas);
              }
            },
            [&](const PushClip& c) {
              clips.push_back(clips.back().intersected(c.rect.translated(dx, dy)));
            },
            [&](const PopClip&) { clips.pop_back(); },
            [&](const EmbedSurface& e) {
              // Gone if its process has just died.
              const auto child = surfaces_.find(e.surface);
              if (child == surfaces_.end()) return;
              append(child->second, dx + e.rect.x, dy + e.rect.y,
                     clips.back().intersected(e.rect.translated(dx, dy)), out);
            },
        },
        item);
  }
}

}  // namespace twb::gpu
