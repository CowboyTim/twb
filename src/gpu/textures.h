#pragma once

#include <cstdint>
#include <span>
#include <vector>

#include "gfx/geometry.h"

namespace twb::gpu {

using TextureId = uint32_t;  // 0: none

enum class TextureFormat { Coverage, Rgba };

class Textures {
 public:
  virtual ~Textures() = default;
  virtual TextureId create(uint32_t width, uint32_t height, TextureFormat format) = 0;
  virtual void update(TextureId id, uint32_t x, uint32_t y, uint32_t width, uint32_t height,
                      std::span<const uint8_t> pixels) = 0;
  virtual void destroy(TextureId id) = 0;
};

// One rectangle to draw. The layout matches the vertex inputs of quad.vert.
struct Quad {
  // Tiled is an image that repeats outside of texture coordinates 0 to 1.
  enum Kind : uint32_t { Solid = 0, Image = 1, Coverage = 2, Tiled = 3 };

  gfx::Rect rect;
  gfx::Rect uv;    // in texture coordinates, 0 to 1
  gfx::Rect clip;
  gfx::Color color;  // images use the alpha only
  float radius = 0;
  uint32_t kind = Solid;
  float thickness = 0;  // of a border; 0 for a filled shape
};
static_assert(sizeof(Quad) == 64);

// Consecutive quads that use the same texture.
struct Batch {
  TextureId texture = 0;
  uint32_t first = 0, count = 0;
};

struct DrawList {
  std::vector<Quad> quads;
  std::vector<Batch> batches;
};

}  // namespace twb::gpu
