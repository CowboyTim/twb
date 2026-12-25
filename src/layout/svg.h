#pragma once

#include <array>
#include <memory>
#include <optional>
#include <string>
#include <vector>

#include "css/style_engine.h"
#include "gfx/path.h"
#include "gfx/raster.h"
#include "layout/layout.h"

// Pictures made of SVG. From the elements comes a tree that knows nothing of them any
// more, other than for finding them again. It is drawn without the GPU, into a bitmap.

namespace twb::layout {

struct SvgFilter;  // see svg_filter.h
struct SvgNode;
struct SvgPicture;

// Which picture something is: what looks the same has the same.
using Fingerprint = std::array<uint64_t, 2>;

// A gradient or pattern.
struct SvgServer {
  bool isPattern = false;
  // The lengths are parts of the box around the shape, rather than lengths.
  bool isOfBox = true;
  gfx::Affine transform;
  // Gradients. The transform and the opacity of the shape are still missing.
  gfx::Paint paint;
  // Patterns.
  gfx::Rect tile;
  bool hasContentOfBox = false;                 // its contents are in parts of the box as well
  std::optional<gfx::Rect> viewBox;             // of the contents, which are made to fit then
  bool isStretched = false;
  std::shared_ptr<const SvgNode> contents;
  Fingerprint fingerprint = {};
};

struct SvgPaint {
  enum class Kind : uint8_t { None, Color, Server };
  Kind kind = Kind::None;
  gfx::Color color;
  std::shared_ptr<const SvgServer> server;
};

struct SvgClip {
  bool isOfBox = false;
  std::shared_ptr<const SvgNode> contents;
  std::shared_ptr<const SvgClip> clip;  // that this one has itself
  Fingerprint fingerprint = {};
};

struct SvgMask {
  bool isOfBox = true, hasContentOfBox = false, isLuminance = true;
  gfx::Rect area;
  std::shared_ptr<const SvgNode> contents;
  std::shared_ptr<const SvgMask> mask;
  Fingerprint fingerprint = {};
};

struct SvgNode {
  enum class Kind : uint8_t { Group, Shape, Image };
  enum class Hit : uint8_t { None, Fill, Stroke, Painted, All };
  Kind kind = Kind::Group;
  const dom::Element* element = nullptr;
  gfx::Affine transform;           // to what is around it
  std::optional<gfx::Rect> clip;   // before the transform
  // What is done to it as a whole.
  float opacity = 1;
  gfx::BlendMode blend = gfx::BlendMode::Normal;
  bool isIsolated = false;
  std::vector<gfx::Filter> filters;  // lengths are its own
  std::shared_ptr<const SvgFilter> filter;  // instead of them
  std::shared_ptr<const SvgClip> clipPath;
  std::shared_ptr<const SvgMask> mask;

  // Shapes.
  gfx::Path path;
  gfx::FillRule fillRule = gfx::FillRule::NonZero, clipRule = gfx::FillRule::NonZero;
  SvgPaint fill, stroke;
  float fillOpacity = 1, strokeOpacity = 1;
  gfx::StrokeStyle line;
  bool hasFixedLine = false;    // as wide as it says, whatever the transform
  bool isStrokeFirst = false;
  bool isVisible = true;
  Hit hit = Hit::Painted;
  // Text is as large as its characters are, not their shapes, and a gradient goes over all of it.
  std::optional<gfx::Rect> textBox, paintBox;

  // Images, drawn into this area.
  std::shared_ptr<const gfx::Bitmap> bitmap;
  std::shared_ptr<const SvgPicture> picture;
  gfx::Rect place;
  bool isSmooth = true;

  css::Cursor cursor = css::Cursor::Auto;
  std::vector<SvgNode> children;

  // Around the shapes, without lines, and everything that is drawn, both before the transform.
  std::optional<gfx::Rect> box, ink;
};

struct SvgPicture {
  SvgNode root;
  float width = 0, height = 0;  // CSS pixels
  gfx::Rect ink;                // what there is to draw
  Fingerprint fingerprint = {};
  size_t nodes = 0;             // about how many there are, in the images as well
};

struct SvgSources {
  const css::StyleEngine& styles;
  FontProvider& fonts;
  ImageProvider& images;
  css::Viewport viewport;
  bool isWhole = false;  // nothing else draws the background of the <svg>
};

// Of an <svg> that is not within another one, this large.
std::shared_ptr<const SvgPicture> buildSvg(const dom::Element& svg, const css::ComputedStyle& style, float width, float height,
                                           const SvgSources& sources);

// Of clip-path: a polygon or path in the box, or a <clipPath>. Null if it is none of them.
std::shared_ptr<const SvgPicture> clipPictureOf(const dom::Element& of, const css::ComputedStyle& style, const gfx::Rect& border, const gfx::Rect& box,
                                                const SvgSources& sources);
// Of a <mask>. Null if the mask is something else.
std::shared_ptr<const SvgPicture> maskPictureOf(const dom::Element& of, const css::ComputedStyle& style, const gfx::Rect& border, const SvgSources& sources);

// Of a filter that is a <filter>, as far as the GPU can do the same.
std::vector<gfx::Filter> filtersFromSvg(const dom::Element& of, const css::ComputedStyle& style, const gfx::Rect& border, const SvgSources& sources);

// What the attributes say about the size. Percentages do not count.
struct SvgSize {
  std::optional<float> width, height;
  float ratio = 0;  // 0: any
};
SvgSize sizeOfSvg(const dom::Element& svg);

// Part of a picture, in its CSS pixels, as a bitmap of this size.
gfx::Bitmap paintSvg(const SvgPicture& picture, const gfx::Rect& area, int width, int height);

// The topmost element at a point of the picture.
struct SvgHit {
  const dom::Element* element = nullptr;
  css::Cursor cursor = css::Cursor::Auto;
};
SvgHit hitSvg(const SvgPicture& picture, float x, float y);

// The places of all elements in there, in its coordinates.
struct SvgPlace {
  const dom::Element* element;
  // To the picture, from the coordinates around the element and from its own ones.
  gfx::Affine around, transform;
  gfx::Rect box;          // around the shapes, in its own coordinates
  gfx::Rect seen;         // around them in the picture, lines included
};
std::vector<SvgPlace> placesInSvg(const SvgPicture& picture);
// That of what is in the outermost <svg>.
SvgPlace placeOfWhole(const SvgPicture& picture);

// What a shape has, wherever it is, with this much room for percentages.
struct SvgOutline {
  gfx::Path path;
  gfx::FillRule rule = gfx::FillRule::NonZero;
  gfx::StrokeStyle line;
};
SvgOutline outlineOf(const dom::Element& shape, const css::ComputedStyle& style, float width, float height, const css::Viewport& viewport);

// ---- Between the parts ----

namespace svg {

// Reads and combines what decides what something looks like.
class Hasher {
 public:
  void add(uint64_t v);
  void add(double v);
  void add(const gfx::Rect& r);
  void add(const gfx::Affine& t);
  void add(const Fingerprint& f);
  Fingerprint value() const { return state_; }

 private:
  Fingerprint state_ = {0x9E3779B97F4A7C15u, 0xC2B2AE3D27D4EB4Fu};
};

gfx::Rect mapped(const gfx::Rect& r, const gfx::Affine& t);
void unite(std::optional<gfx::Rect>& all, const std::optional<gfx::Rect>& r);

// From a viewBox to an area at (0, 0).
gfx::Affine fitted(const gfx::Rect& viewBox, float width, float height, std::string_view preserveAspectRatio, bool* slices = nullptr);
std::optional<gfx::Rect> viewBoxOf(const dom::Element& e);

// The numbers of a list, as far as they can be read.
std::vector<double> numbersOf(std::string_view s);

// What there is to know for a length.
struct Room {
  float width = 0, height = 0;  // of the viewport that percentages refer to
  const css::ComputedStyle* style = nullptr;
  float rootFontSize = 16;
  css::Viewport viewport;
};
enum class Along : uint8_t { X, Y, Both };
double basisOf(const Room& room, Along along);
// Of a value such as "1.5em"; a part of `basis` for a percentage.
std::optional<double> parseLength(std::string_view s, const Room& room, double basis);

// Text as shapes. `look` fills in what a style says.
class TextTree {
 public:
  virtual ~TextTree() = default;
  virtual std::shared_ptr<const css::ComputedStyle> styleOf(const dom::Element& e, const css::ComputedStyle& parent) = 0;
  // The path that a <textPath> refers to, and its length as the author has it.
  virtual std::optional<gfx::Path> pathOf(const dom::Element& textPath, double& scale) = 0;
  virtual void look(SvgNode& shape, const css::ComputedStyle& style) = 0;
  virtual FontProvider& fonts() = 0;
  virtual bool mayAdd() = 0;  // false once there is too much
};
void addText(const dom::Element& text, const std::shared_ptr<const css::ComputedStyle>& style, const Room& room, TextTree& tree, std::vector<SvgNode>& out);

}  // namespace svg

}  // namespace twb::layout
