#pragma once

#include <functional>
#include <vector>

#include "gfx/display_list.h"
#include "gpu/textures.h"

namespace twb::gpu {

// Turns display items into passes of quads. The items have been checked.
class Composer {
 public:
  Composer(uint32_t width, uint32_t height);

  struct Resources {
    TextureId atlas = 0;
    std::function<TextureId(gfx::ImageId)> image;
    // Adds the items of another surface.
    std::function<void(Composer&, const gfx::EmbedSurface&)> embed;
  };
  void add(const std::vector<gfx::DisplayItem>& items, const Resources& resources);
  // Adds things that are moved, and cannot be seen outside of `place`.
  void within(const gfx::Rect& place, const std::function<void()>& draw);

  DrawList finish();

 private:
  struct Clip {
    gfx::Rect rect;       // in device pixels
    uint32_t chain = 0;   // the others, in the data
    size_t length = 0;    // of the chain
  };
  struct Space {
    gfx::Transform transform;
    uint32_t data = 0;  // where the transform is, if it does more than move things
    float scale = 1;
    std::optional<gfx::Transform> inverse;
  };
  // The result of a pass: a target, of which the top left part is in use, and
  // where in the window that belongs.
  struct Picture {
    uint32_t target = 0;
    gfx::Rect area;               // in device pixels
    float width = 0, height = 0;  // in pixels of the target; less than the area if scaled down
  };
  struct Layer {
    const gfx::PushLayer* item = nullptr;
    bool isDirect = false;  // drawn without a target
    uint32_t parentTarget = 0;
    gfx::Rect parentArea;
    Picture picture;
    std::optional<Picture> mask;
    bool isLuminance = false, isSkipping = false;
    float opacity = 1;
    float scale = 1;
    size_t clips = 0;
  };

  uint32_t put(std::initializer_list<Vec4> rows);
  uint32_t cornersOf(const gfx::Corners& c, const gfx::Widths& border = {}, uint8_t sides = gfx::kAllSides);
  std::optional<gfx::Rect> boundsOf(const gfx::Rect& r, float margin) const;
  void addQuad(Quad q, TextureId texture, TextureId backdrop = 0, Mixing mixing = Mixing::Over);
  // One in the current space.
  void draw(Quad q, TextureId texture = 0);
  gfx::Rect moved(const gfx::Rect& r) const { return space_.data ? r : r.translated(space_.transform.e, space_.transform.f); }
  gfx::Color faded(gfx::Color c) const;
  uint8_t faded(uint8_t opacity) const;

  void add(const gfx::FillRect& f);
  void add(const gfx::FillGradient& f);
  void add(const gfx::DrawImage& d, const Resources& resources);
  void add(const gfx::DrawShadow& d);
  void add(const gfx::DrawGlyphs& d, const Resources& resources);
  void push(const gfx::PushClip& c);
  void push(const gfx::PushTransform& t);
  void push(const gfx::PushLayer& l);
  void beginMask(const gfx::BeginMask& m);
  void popLayer();

  std::optional<uint32_t> takeTarget(uint32_t width, uint32_t height);
  void releaseTarget(uint32_t index) { isTaken_[index] = false; }
  std::optional<Picture> takePicture(const gfx::Rect& area, float width, float height);
  void beginPass(uint32_t target, const gfx::Rect& area, bool clears);
  // Runs draw() in a pass of its own that makes a new picture.
  std::optional<Picture> make(const gfx::Rect& area, float width, float height, const std::function<void()>& draw);
  void drawPicture(const Picture& p, const Clip& clip, uint8_t opacity, gfx::BlendMode blend, const Picture* backdrop);
  static gfx::Rect placeOf(const Picture& p, const Picture& in);
  gfx::Rect wholeOf(const Picture& p) const;
  uint32_t limitsOf(const Picture& p);
  Picture filtered(Picture p, const std::vector<gfx::Filter>& filters, float scale);
  Picture blurred(Picture p, float sigma);
  void replace(Picture& p, const std::optional<Picture>& by);

  DrawList out_;
  std::vector<Clip> clips_;
  std::vector<Space> spaces_;
  Space space_;
  std::vector<Layer> layers_;
  std::vector<char> isTaken_;
  size_t depth_ = 0;     // of layers with targets
  uint64_t pixels_ = 0;  // of all targets
  uint32_t target_ = Pass::kCanvas;
  gfx::Rect area_;  // of the target, in device pixels
  float opacity_ = 1;
  bool isSkipping_ = false;
  const gfx::Rect window_;
};

}  // namespace twb::gpu
