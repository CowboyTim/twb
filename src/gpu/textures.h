#pragma once

#include <array>
#include <cstdint>
#include <span>
#include <vector>

#include "gfx/geometry.h"

namespace twb::gpu {

using TextureId = uint32_t;  // 0: none

// Ids with this bit are the results of passes: the index of a target in the DrawList.
// With all others as well, it is the canvas.
inline constexpr TextureId kTargetBit = 1u << 31;

enum class TextureFormat { Coverage, Rgba };

class Textures {
 public:
  virtual ~Textures() = default;
  virtual TextureId create(uint32_t width, uint32_t height, TextureFormat format) = 0;
  virtual void update(TextureId id, uint32_t x, uint32_t y, uint32_t width, uint32_t height,
                      std::span<const uint8_t> pixels) = 0;
  virtual void destroy(TextureId id) = 0;
};

// One shape to draw. The layout matches the vertex inputs of quad.vert, and the
// kinds are those of quad.frag. The numbers at the end say where in DrawList::data
// there is more; 0 is nothing.
struct Quad {
  enum Kind : uint32_t {
    Solid, Image, Coverage, Tiled, Sharp, Linear, Radial, Conic, Shadow, ShadowInside,
    Blur, Filtered, Tint, Blend, Luminance
  };

  gfx::Rect rect;  // before the transform
  gfx::Rect uv;    // in texture coordinates, 0 to 1
  gfx::Rect clip;  // in device pixels
  gfx::Color color;  // images use the alpha only
  uint32_t kind = Solid;
  uint32_t transform = 0;  // the rows of a matrix, and how large a pixel is
  uint32_t shape = 0;      // horizontal and vertical radii, border widths, sides
  uint32_t paint = 0;      // depends on the kind
  uint32_t clips = 0;      // the innermost of those that are no upright rectangles
};
static_assert(sizeof(Quad) == 72);

enum class Mixing : uint8_t { Over, Replace, Mask };

// Consecutive quads that use the same textures.
struct Batch {
  TextureId texture = 0;
  uint32_t first = 0, count = 0;
  TextureId backdrop = 0;  // the second texture, for kinds that have one
  Mixing mixing = Mixing::Over;
};

// Batches that are drawn into the same target. They may use the targets of
// earlier passes.
struct Pass {
  static constexpr uint32_t kCanvas = UINT32_MAX;
  uint32_t target = kCanvas;
  bool clears = false;  // starts with nothing; the canvas with white
  float x = 0, y = 0;   // where the target is, in device pixels
  uint32_t first = 0, count = 0;  // batches
};

struct Target {
  uint32_t width = 0, height = 0;
};

using Vec4 = std::array<float, 4>;

struct DrawList {
  std::vector<Quad> quads;
  std::vector<Batch> batches;
  std::vector<Pass> passes;  // at least one, that begins the canvas
  std::vector<Target> targets;
  std::vector<Vec4> data;
};

}  // namespace twb::gpu
