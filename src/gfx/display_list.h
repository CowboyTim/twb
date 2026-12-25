#pragma once

#include <array>
#include <cstdint>
#include <optional>
#include <span>
#include <variant>
#include <vector>

#include "gfx/geometry.h"
#include "ipc/shared_blob.h"

// What one frame of a surface looks like, as sent to the GPU process. The origin
// is at the surface's top left, and coordinates are device pixels unless a
// transform is in force.

namespace twb::gfx {

using ImageId = uint32_t;
using SurfaceId = uint32_t;

inline constexpr uint32_t kAtlasSize = 2048;

enum Side : uint8_t { kTop = 1, kRight = 2, kBottom = 4, kLeft = 8, kAllSides = 15 };

struct FillRect {
  Rect rect;
  Corners corners;
  Color color;
  Widths border = {};  // not zero: only a border of this width along the inside,
  uint8_t sides = kAllSides;  // and of that these sides, which meet in the corners
  template <typename V> void visit(V& v) { v(rect, corners, color, border, sides); }
};

struct Gradient {
  enum class Kind : uint8_t { Linear, Radial, Conic, kLast = Conic };
  struct Stop {
    float at = 0;  // 0: at the start, 1: at the end; may be outside of that
    Color color;
    template <typename V> void visit(V& v) { v(at, color); }
  };
  Kind kind = Kind::Linear;
  bool isRepeating = false;
  // Linear: from (x, y) to (x2, y2). Radial: around (x, y), with radii x2 and y2.
  // Conic: around (x, y), clockwise from the direction x2, in turns from the top.
  float x = 0, y = 0, x2 = 0, y2 = 0;
  std::vector<Stop> stops;
  template <typename V> void visit(V& v) { v(kind, isRepeating, x, y, x2, y2, stops); }
};

struct FillGradient {
  Rect rect;
  Corners corners;
  Gradient gradient;
  uint8_t opacity = 255;
  // If not empty, the gradient is shown in here, and repeats to fill `rect`.
  Rect tile = {};
  template <typename V> void visit(V& v) { v(rect, corners, gradient, opacity, tile); }
};

struct DrawImage {
  Rect rect;
  ImageId image = 0;
  uint8_t opacity = 255;
  Corners corners;
  // If not empty, the image is this large and repeats to fill `rect`.
  Rect tile = {};
  // The part of the image that is shown, where 1 is all of it. Not with a tile.
  Rect part = {0, 0, 1, 1};
  bool isSharp = false;  // shows its pixels as squares
  template <typename V> void visit(V& v) { v(rect, image, opacity, corners, tile, part, isSharp); }
};

// The shadow of a shape, or of the hole that it makes.
struct DrawShadow {
  Rect shape;
  Corners corners;
  Color color;
  float sigma = 0;  // of the blur
  // If not empty, the shadow is that of everything around the shape, within this.
  Rect inside = {};
  template <typename V> void visit(V& v) { v(shape, corners, color, sigma, inside); }
};

// A glyph copied from the surface's atlas.
struct Glyph {
  float x = 0, y = 0;  // top left
  uint16_t atlasX = 0, atlasY = 0, width = 0, height = 0;
  template <typename V> void visit(V& v) { v(x, y, atlasX, atlasY, width, height); }
};

struct DrawGlyphs {
  Color color;
  std::vector<Glyph> glyphs;
  float scale = 1;  // how large a pixel of the atlas is drawn
  template <typename V> void visit(V& v) { v(color, glyphs, scale); }
};

// Limits what follows, within the clip already in force, until PopClip.
struct PushClip {
  Rect rect;
  Corners corners;
  bool isOutside = false;  // shows what is around the shape instead
  template <typename V> void visit(V& v) { v(rect, corners, isOutside); }
};

struct PopClip {
  template <typename V> void visit(V&) {}
};

// Applies to what follows, before the transform already in force, until PopTransform.
struct PushTransform {
  Transform transform;
  template <typename V> void visit(V& v) { v(transform); }
};

struct PopTransform {
  template <typename V> void visit(V&) {}
};

enum class BlendMode : uint8_t {
  Normal, Multiply, Screen, Overlay, Darken, Lighten, ColorDodge, ColorBurn, HardLight, SoftLight,
  Difference, Exclusion, Hue, Saturation, Color, Luminosity, PlusLighter, kLast = PlusLighter
};

struct Filter {
  enum class Kind : uint8_t { Color, Blur, DropShadow, kLast = DropShadow };
  Kind kind = Kind::Color;
  // Color: four rows of factors for r, g, b, a and 1, for straight alpha.
  std::array<float, 20> matrix = {};
  float sigma = 0;       // of a blur or a shadow
  float dx = 0, dy = 0;  // of a shadow
  Color color;
  template <typename V> void visit(V& v) {
    v(kind, sigma, dx, dy, color);
    for (float& f : matrix) v(f);
  }
};

// What follows until PopLayer is drawn by itself, and then onto the rest as one.
// After BeginMask come the things whose opacity says how much of it is shown.
struct PushLayer {
  Rect bounds;  // nothing outside of this has to be drawn
  uint8_t opacity = 255;
  BlendMode blend = BlendMode::Normal;
  std::vector<Filter> filters;
  std::vector<Filter> backdrop;  // for what is behind the layer
  template <typename V> void visit(V& v) { v(bounds, opacity, blend, filters, backdrop); }
};

struct BeginMask {
  bool isLuminance = false;  // rather than opacity
  template <typename V> void visit(V& v) { v(isLuminance); }
};

struct PopLayer {
  template <typename V> void visit(V&) {}
};

// Shows another surface at its natural size, clipped to rect. Only the browser
// process may use this.
struct EmbedSurface {
  SurfaceId surface = 0;
  Rect rect;
  template <typename V> void visit(V& v) { v(surface, rect); }
};

using DisplayItem = std::variant<FillRect, FillGradient, DrawImage, DrawShadow, DrawGlyphs, PushClip, PopClip,
                                 PushTransform, PopTransform, PushLayer, BeginMask, PopLayer, EmbedSurface>;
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
