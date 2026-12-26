#pragma once

#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <variant>
#include <vector>

#include "bindings/objects.h"
#include "gfx/raster.h"

// The classes behind <canvas>, and the pictures that scripts have.
namespace twb::bindings {

// The pixels of a canvas. Others that use them see them as they were then: before
// something is drawn, the one who draws makes a copy.
struct CanvasBuffer {
  static constexpr int kMaxSide = 8192;  // as the GPU process has it
  CanvasBuffer(double width, double height);
  ~CanvasBuffer();
  CanvasBuffer(const CanvasBuffer&) = delete;
  CanvasBuffer& operator=(const CanvasBuffer&) = delete;

  bool isUsable() const { return width > 0 && height > 0 && width <= kMaxSide && height <= kMaxSide; }
  // Null if it is empty or too large.
  gfx::Bitmap* writable();
  std::shared_ptr<const gfx::Bitmap> pixels() { return writable() ? bitmap : nullptr; }
  void replace(std::shared_ptr<const gfx::Bitmap> by);

  double width, height;
  bool isOpaque = false, isClean = true;
  uint64_t version = 0;  // changes whenever the pixels do

 private:
  std::shared_ptr<gfx::Bitmap> bitmap;  // once something needs it
  std::ptrdiff_t counted_ = 0;          // for the garbage collector
};

// How the pixels of an OffscreenCanvas get to the <canvas> that shows them, which may be in
// another window or on another thread.
struct CanvasLink {
  std::function<void(std::shared_ptr<const gfx::Bitmap> pixels, double width, double height, bool isClean)> show;
};

// Something that a script can draw.
struct Picture {
  enum class State : uint8_t { Good, NotYet, Threw } state = State::Threw;
  std::shared_ptr<const gfx::Bitmap> bitmap;  // may be null if it is good, for one without pixels
  double width = 0, height = 0;
  bool isClean = true;
};
Picture pictureFrom(Context& c, js::Value image);

std::shared_ptr<const CanvasLink> linkTo(Context& c, NodeWrapper* canvas);

class PathHolder : public Wrapper {
 public:
  using Wrapper::Wrapper;
  // From the numbers that scripts give to those in the path.
  virtual gfx::Affine pathTransform() const { return {}; }
  gfx::Path path;
};
class Path2D final : public PathHolder {
 public:
  using PathHolder::PathHolder;
};

class GradientObject final : public Wrapper {
 public:
  GradientObject(js::Shape* shape, Id i, gfx::Paint p) : Wrapper(shape, i), paint(std::move(p)) {}
  gfx::Paint paint;
};
class PatternObject final : public Wrapper {
 public:
  PatternObject(js::Shape* shape, Id i, gfx::Paint p, bool clean) : Wrapper(shape, i), paint(std::move(p)), isClean(clean) {}
  gfx::Paint paint;  // its transform is that of the pattern
  const bool isClean;
};

class ImageData final : public Wrapper {
 public:
  ImageData(js::Shape* shape, Id i, uint32_t w, uint32_t h, js::TypedArray* d, std::string space) : Wrapper(shape, i), width(w), height(h), data(d), colorSpace(std::move(space)) {}
  void trace(js::Tracer& t) override {
    Wrapper::trace(t);
    t.visit(data);
  }
  const uint32_t width, height;
  js::TypedArray* const data;
  const std::string colorSpace;
};
class ImageBitmap final : public Wrapper {
 public:
  ImageBitmap(js::Shape* shape, Id i, std::shared_ptr<const gfx::Bitmap> b, bool clean) : Wrapper(shape, i), bitmap(std::move(b)), isClean(clean) {}
  std::shared_ptr<const gfx::Bitmap> bitmap;  // null once it is closed
  bool isClean;
};
class TextMetrics final : public Wrapper {
 public:
  using Wrapper::Wrapper;
  double width = 0, left = 0, right = 0, fontAscent = 0, fontDescent = 0, ascent = 0, descent = 0, emAscent = 0, emDescent = 0;
  double hanging = 0, alphabetic = 0, ideographic = 0;
};

// Everything that save() keeps.
struct CanvasState {
  struct Style {
    gfx::Color color{0, 0, 0, 255};
    GradientObject* gradient = nullptr;
    PatternObject* pattern = nullptr;
  };
  gfx::Affine transform;
  std::shared_ptr<const gfx::Mask> clip;  // null: everything
  Style fill, stroke;
  double alpha = 1;
  gfx::Composite composite = gfx::Composite::SourceOver;
  gfx::Shadow shadow;
  double shadowBlur = 0;
  bool isSmooth = true;
  std::string smoothing = "low", filter = "none";
  std::vector<gfx::Filter> filters;

  gfx::StrokeStyle line;

  css::ComputedStyle font;  // with the spacing
  std::string fontText = "10px sans-serif";
  std::string align = "start", baseline = "alphabetic", direction = "inherit", letterSpacing = "0px", wordSpacing = "0px", kerning = "auto",
              stretch = "normal", caps = "normal", rendering = "auto", lang = "inherit";
};

class CanvasContext final : public PathHolder {
 public:
  // The owner is the wrapper of a <canvas> or an OffscreenCanvas.
  CanvasContext(js::Shape* shape, Id i, js::Object* o, std::shared_ptr<CanvasBuffer> b);
  void trace(js::Tracer& t) override;
  gfx::Affine pathTransform() const override { return states.back().transform; }

  CanvasState& state() { return states.back(); }
  dom::Element* element() const;
  void reset();

  js::Object* const owner;
  const std::shared_ptr<CanvasBuffer> buffer;
  std::vector<CanvasState> states;
  bool hasAlpha = true, isDesynchronized = false, isReadOften = false;
  std::string colorSpace = "srgb";
};
class BitmapContext final : public Wrapper {
 public:
  BitmapContext(js::Shape* shape, Id i, js::Object* o, std::shared_ptr<CanvasBuffer> b) : Wrapper(shape, i), owner(o), buffer(std::move(b)) {}
  void trace(js::Tracer& t) override {
    Wrapper::trace(t);
    t.visit(owner);
  }
  js::Object* const owner;
  const std::shared_ptr<CanvasBuffer> buffer;
};
class CanvasObject final : public EventTarget {  // OffscreenCanvas
 public:
  CanvasObject(js::Shape* shape, Id i, std::shared_ptr<CanvasBuffer> b) : EventTarget(shape, i), buffer(std::move(b)) {}
  void trace(js::Tracer& t) override {
    EventTarget::trace(t);
    t.visit(context);
    t.visit(shownBy);
  }
  std::shared_ptr<CanvasBuffer> buffer;
  js::Object* context = nullptr;
  NodeWrapper* shownBy = nullptr;  // the <canvas> that has given it away
  bool isGone = false;             // handed over to somebody else
  std::shared_ptr<const CanvasLink> link;  // likewise, for one from elsewhere
  bool isShowDue = false;
};
// What a <canvas> has once it is used; one of the parts of its wrapper.
class CanvasPart final : public Wrapper {
 public:
  CanvasPart(js::Shape* shape, Id i, std::shared_ptr<CanvasBuffer> b) : Wrapper(shape, i), buffer(std::move(b)) {}
  void trace(js::Tracer& t) override {
    Wrapper::trace(t);
    t.visit(context);
  }
  const std::shared_ptr<CanvasBuffer> buffer;
  js::Object* context = nullptr;
  bool isGivenAway = false;
};
CanvasPart* canvasPart(Context& c, dom::Element& canvas);

// The canvas looks different now.
void canvasChanged(Context& c, js::Object* owner);

std::string toCanvasText(gfx::Color color);
std::optional<gfx::Color> canvasColor(Context& c, const dom::Element* canvas, const std::string& text);

// In canvas_text.cc.
bool setCanvasFont(Context& c, CanvasContext& self, const std::string& text);
void drawText(Context& c, CanvasContext& self, const std::string& text, double x, double y, std::optional<double> maxWidth, bool isStroke);

// In canvas.cc: fills a shape on the canvas.
void paintShape(Context& c, CanvasContext& self, const std::vector<gfx::Contour>& contours, gfx::FillRule rule, const CanvasState::Style& style);
// The outline of a line along a path that is in the coordinates of scripts.
std::vector<gfx::Contour> strokeOf(const CanvasState& s, const gfx::Path& path);
constexpr double kCanvasTolerance = 0.05;  // in pixels

}  // namespace twb::bindings
