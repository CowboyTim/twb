#pragma once

#include <map>

#include "base/log.h"
#include "gpu/textures.h"

namespace twb::gpu {

// Checks that textures are used correctly, without a GPU.
class FakeTextures : public Textures {
 public:
  struct Size {
    uint32_t width, height, bytesPerPixel;
  };

  TextureId create(uint32_t width, uint32_t height, TextureFormat format) override {
    live[++last] = {width, height, format == TextureFormat::Rgba ? 4u : 1u};
    return last;
  }
  void update(TextureId id, uint32_t x, uint32_t y, uint32_t width, uint32_t height,
              std::span<const uint8_t> pixels) override {
    const Size& s = live.at(id);
    TWB_CHECK(x + width <= s.width && y + height <= s.height);
    TWB_CHECK(pixels.size() == size_t{width} * height * s.bytesPerPixel);
  }
  void destroy(TextureId id) override { TWB_CHECK(live.erase(id) == 1); }

  std::map<TextureId, Size> live;
  TextureId last = 0;
};

}  // namespace twb::gpu
