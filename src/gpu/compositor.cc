#include "gpu/compositor.h"

#include <algorithm>
#include <cmath>
#include <type_traits>

#include "base/log.h"
#include "gfx/frame_check.h"
#include "gpu/composer.h"

namespace twb::gpu {
namespace {

using namespace gfx;

constexpr uint32_t kMaxImageSide = 8192;
constexpr uint64_t kMaxImageBytes = 512u << 20;  // per surface
constexpr size_t kMaxImages = 1024;              // per surface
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
  // Only the browser combines surfaces, so there can be no cycles.
  return areValid(frame.items, [&](ImageId i) { return images.contains(i); }, hasAtlas, id == kRoot);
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
