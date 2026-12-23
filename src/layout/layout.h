#pragma once

#include <memory>
#include <optional>
#include <string>

#include "css/style_engine.h"
#include "dom/dom.h"
#include "gfx/canvas.h"
#include "layout/box.h"

namespace twb::layout {

// Fonts for the text of a page.
class FontProvider {
 public:
  virtual ~FontProvider() = default;
  // The best font at hand that has this character, or else the font that would
  // be used for a plain letter. Null only if there is no font at all.
  virtual const gfx::Font* fontFor(const css::ComputedStyle& style, char32_t character) = 0;
};

struct ImageInfo {
  gfx::ImageId id = 0;  // 0: not available (yet)
  float width = 0, height = 0;  // CSS pixels
  bool failed = false;
};

class ImageProvider {
 public:
  virtual ~ImageProvider() = default;
  virtual ImageInfo imageFor(const dom::Element& img) = 0;
  virtual ImageInfo backgroundFor(const std::string& url) = 0;
};

// The positions of everything on a page. Lengths are CSS pixels, relative to
// the top left of the page.
class Layout {
 public:
  ~Layout();
  static std::unique_ptr<Layout> create(const dom::Document& document,
                                        const css::StyleEngine& styles,
                                        const css::Viewport& viewport, FontProvider& fonts,
                                        ImageProvider& images);

  const Box* root() const { return root_.get(); }
  // The area that can be scrolled to, at least as large as the viewport.
  float width() const { return width_; }
  float height() const { return height_; }

  // Draws the part that is visible at this scroll position.
  void paint(gfx::Canvas& canvas, float scrollX, float scrollY, ImageProvider& images) const;
  struct Hit {
    const dom::Node* node = nullptr;
    css::Cursor cursor = css::Cursor::Auto;
  };
  // The innermost node at a point of the page.
  Hit nodeAt(float x, float y, float scrollX, float scrollY) const;
  std::optional<gfx::Rect> boundsOf(const dom::Element& element) const;

 private:
  Layout();
  std::unique_ptr<Box> root_;
  const Box* canvasBox_ = nullptr;  // whose background covers the whole canvas
  css::Viewport viewport_;
  float width_ = 0, height_ = 0;
};

// ---- Internal steps ----

// Boxes for the document, or null if it has none.
std::unique_ptr<Box> buildBoxes(const dom::Document& document, const css::StyleEngine& styles,
                                ImageProvider& images);

// Positions floats within a block formatting context. Coordinates are relative
// to the border box of the context's root.
class Floats {
 public:
  struct Band {
    float left, right;
  };
  // The free space between floats, within [left, right], over a range of y.
  Band bandAt(float y, float height, float left, float right) const;
  // Finds a place for a float's margin box and records it. Returns its top left.
  gfx::Rect place(css::Float side, float width, float height, float minY, float left, float right);
  // The first y at or below `y` where a float ends, or y itself.
  float nextEdge(float y) const;
  float clearance(css::Clear clear) const;  // the bottom of the floats to clear
  float bottom() const { return clearance(css::Clear::Both); }
  bool empty() const { return placed_.empty(); }

 private:
  struct Placed {
    css::Float side;
    gfx::Rect rect;
  };
  std::vector<Placed> placed_;
  float lastTop_ = 0;  // a float never starts above an earlier one
};

struct ContentSizes {
  float min = 0, max = 0;  // of the border box
};

class BlockLayout {
 public:
  BlockLayout(const css::Viewport& viewport, FontProvider& fonts, ImageProvider& images)
      : viewport_(viewport), fonts_(fonts), images_(images) {}

  void layoutRoot(Box& root);

  // For use by inline layout.
  void layoutAtomic(Box& box, float containerWidth, float containerHeight);
  void placeFloat(Box& box, Box& container, Floats& floats, float originX, float originY,
                  float y);
  void addOutOfFlow(Box& box, Box& container, float staticX, float staticY);
  ContentSizes contentSizes(Box& box);

  const css::Viewport& viewport() const { return viewport_; }
  FontProvider& fonts() { return fonts_; }

 private:
  // Adjoining margins: the largest positive and the most negative one count.
  struct Margins {
    float positive = 0, negative = 0;
    void add(float m) {
      positive = std::max(positive, m);
      negative = std::min(negative, m);
    }
    void add(const Margins& m) {
      positive = std::max(positive, m.positive);
      negative = std::min(negative, m.negative);
    }
    float sum() const { return positive + negative; }
  };
  struct OutOfFlow {
    Box* box;
    Box* container;  // the block it would have been in
    float x, y;      // where, relative to that block
  };

  void resolveEdges(Box& box, float containerWidth);
  float constrainWidth(const Box& box, float borderBoxWidth, float containerWidth) const;
  std::optional<float> definiteHeight(const Box& box, float containerHeight) const;
  float constrainHeight(const Box& box, float borderBoxHeight, float containerHeight) const;
  float shrinkToFit(Box& box, float available, float containerWidth);
  void sizeReplaced(Box& box, float containerWidth, float containerHeight);

  // Lays out what is inside a box whose width and edges are set, and sets its
  // height. (originX, originY) is the box's border box within the context of
  // `floats`. Returns margins that stick out at the bottom.
  Margins layoutContents(Box& box, float containerHeight, Floats& floats, float originX,
                         float originY);
  Margins layoutBlockChildren(Box& box, float innerHeight, Floats& floats, float originX,
                              float originY, float& contentBottom);
  void layoutAsRoot(Box& box, float containerHeight);
  void layoutPositioned(Box& container, size_t firstPending);

  Margins marginsAtTop(const Box& box, float containerWidth) const;
  bool isCollapsedThrough(const Box& box) const;
  static bool collapsesWithFirstChild(const Box& box);
  static bool collapsesWithLastChild(const Box& box);

  css::Viewport viewport_;
  FontProvider& fonts_;
  ImageProvider& images_;
  std::vector<OutOfFlow> pending_;
};

// Breaks the inline content of `block` into lines, starting at its content
// box. Returns the bottom of the last line, relative to the border box.
float layoutLines(BlockLayout& layout, Box& block, float innerHeight, Floats& floats, float originX,
                  float originY);
ContentSizes inlineContentSizes(BlockLayout& layout, Box& block);
bool hasInlineContent(const Box& block);  // anything that creates a line

}  // namespace twb::layout
