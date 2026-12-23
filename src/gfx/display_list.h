#pragma once

#include <cstdint>
#include <optional>
#include <span>
#include <variant>
#include <vector>

#include "gfx/geometry.h"
#include "ipc/shared_blob.h"

// What one frame of a surface looks like, as sent to the GPU process. All
// coordinates are device pixels, with the origin at the surface's top left.

namespace twb::gfx {

using ImageId = uint32_t;
using SurfaceId = uint32_t;

inline constexpr uint32_t kAtlasSize = 2048;

struct FillRect {
  Rect rect;
  float radius = 0;  // of the corners
  Color color;
  float thickness = 0;  // above 0: only a border of this width along the inside
  template <typename V> void visit(V& v) { v(rect, radius, color, thickness); }
};

struct DrawImage {
  Rect rect;
  ImageId image = 0;
  uint8_t opacity = 255;
  float radius = 0;  // of the corners
  // If not empty, the image is this large and repeats to fill `rect`.
  Rect tile;
  template <typename V> void visit(V& v) { v(rect, image, opacity, radius, tile); }
};

// A glyph copied from the surface's atlas, pixel for pixel.
struct Glyph {
  float x = 0, y = 0;  // top left
  uint16_t atlasX = 0, atlasY = 0, width = 0, height = 0;
  template <typename V> void visit(V& v) { v(x, y, atlasX, atlasY, width, height); }
};

struct DrawGlyphs {
  Color color;
  std::vector<Glyph> glyphs;
  template <typename V> void visit(V& v) { v(color, glyphs); }
};

// Limits what follows, within the clip already in force, until PopClip.
struct PushClip {
  Rect rect;
  template <typename V> void visit(V& v) { v(rect); }
};

struct PopClip {
  template <typename V> void visit(V&) {}
};

// Shows another surface at its natural size, clipped to rect. Only the browser
// process may use this.
struct EmbedSurface {
  SurfaceId surface = 0;
  Rect rect;
  template <typename V> void visit(V& v) { v(surface, rect); }
};

using DisplayItem = std::variant<FillRect, DrawImage, DrawGlyphs, PushClip, PopClip, EmbedSurface>;

// Replaces part of the surface's glyph atlas, 8-bit coverage.
struct AtlasUpdate {
  uint16_t x = 0, y = 0, width = 0, height = 0;
  std::vector<uint8_t> coverage;
  template <typename V> void visit(V& v) { v(x, y, width, height, coverage); }
};

struct NewImage {
  ImageId id = 0;
  uint32_t width = 0, height = 0;
  std::vector<uint8_t> rgba;  // premultiplied
  template <typename V> void visit(V& v) { v(id, width, height, rgba); }
};

// A frame and the resource changes it needs, applied together. Removals come
// first, so an id can be reused at once.
struct Frame {
  std::vector<ImageId> removedImages;
  std::vector<NewImage> newImages;
  std::vector<AtlasUpdate> atlasUpdates;
  std::vector<DisplayItem> items;
  template <typename V> void visit(V& v) { v(removedImages, newImages, atlasUpdates, items); }
};

ipc::SharedBlob packFrame(Frame frame);
std::optional<Frame> unpackFrame(const ipc::SharedBlob& blob);

}  // namespace twb::gfx
