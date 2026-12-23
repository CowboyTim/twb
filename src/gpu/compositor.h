#pragma once

#include <map>
#include <unordered_map>
#include <vector>

#include "gfx/display_list.h"
#include "gpu/textures.h"

namespace twb::gpu {

// Holds the latest frame of every surface and combines them into one list of
// quads. Frames come from untrusted processes and are checked here.
class Compositor {
 public:
  static constexpr gfx::SurfaceId kRoot = 0;

  explicit Compositor(Textures& textures) : textures_(textures) {}
  ~Compositor();

  void addSurface(gfx::SurfaceId id);
  void removeSurface(gfx::SurfaceId id);
  // Returns false and changes nothing if the frame is invalid.
  bool submit(gfx::SurfaceId id, gfx::Frame frame);
  DrawList compose(uint32_t width, uint32_t height) const;

 private:
  struct Image {
    TextureId texture = 0;
    uint64_t bytes = 0;
  };
  struct Surface {
    TextureId atlas = 0;
    std::unordered_map<gfx::ImageId, Image> images;
    std::vector<gfx::DisplayItem> items;
  };

  bool isValid(gfx::SurfaceId id, const Surface& surface, const gfx::Frame& frame) const;
  void append(const Surface& surface, float dx, float dy, const gfx::Rect& clip,
              DrawList& out) const;

  Textures& textures_;
  std::map<gfx::SurfaceId, Surface> surfaces_;
};

}  // namespace twb::gpu
