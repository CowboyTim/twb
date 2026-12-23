#pragma once

#include <cstdint>
#include <functional>
#include <memory>
#include <span>
#include <vector>

#include <vulkan/vulkan.h>

#include "gpu/textures.h"

namespace twb::gpu {

// Draws batches with Vulkan into an off-screen image, and from there onto the
// window if there is one. Vulkan failures end the process.
class Painter : public Textures {
 public:
  struct WindowHooks {
    std::vector<const char*> extensions;
    std::function<VkSurfaceKHR(VkInstance)> createSurface;
  };

  // Without hooks nothing is shown, and results come from readback().
  static std::unique_ptr<Painter> open(const WindowHooks* window);

  virtual void draw(uint32_t width, uint32_t height, const DrawList& list) = 0;
  // The last drawn image, as RGBA.
  virtual std::vector<uint8_t> readback(uint32_t& width, uint32_t& height) = 0;
};

}  // namespace twb::gpu
