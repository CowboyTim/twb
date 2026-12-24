#pragma once

#include <memory>
#include <optional>
#include <string>
#include <unordered_map>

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
  // Draws what is in an <iframe>. The place is in device pixels, and clipped
  // already.
  virtual void paintFrame(const dom::Element& /*iframe*/, gfx::Canvas& /*canvas*/, const gfx::Rect& /*place*/) {}
};

// What is shown on top of the document. At most one of them is.
struct Overlay {
  const dom::Element* list = nullptr;  // a <select> whose options are shown
  int highlighted = -1;                // the one that would be chosen
  float listScroll = 0;
  const dom::Element* control = nullptr;  // that something is wrong with
  std::string message;
};

// What the keyboard goes to.
struct Focus {
  const dom::Element* element = nullptr;
  bool showsRing = false;
};

// The positions of everything on a page. Lengths are CSS pixels, relative to
// the top left of the page.
class Layout {
 public:
  ~Layout();
  static std::unique_ptr<Layout> create(const dom::Document& document,
                                        const css::StyleEngine& styles,
                                        const css::Viewport& viewport, FontProvider& fonts,
                                        ImageProvider& images, const Overlay& overlay = {},
                                        float scrollY = 0);

  const Box* root() const { return root_.get(); }
  // The area that can be scrolled to, at least as large as the viewport.
  float width() const { return width_; }
  float height() const { return height_; }

  // Draws the part that is visible at this scroll position, on white paper or on
  // what is there already.
  void paint(gfx::Canvas& canvas, float scrollX, float scrollY, ImageProvider& images, const Focus& focus = {},
             bool hasPaper = true) const;
  struct Hit {
    const dom::Node* node = nullptr;
    css::Cursor cursor = css::Cursor::Auto;
  };
  // The innermost node at a point of the page.
  Hit nodeAt(float x, float y, float scrollX, float scrollY) const;
  // Where an element is, or if it has no box, what comes after it.
  std::optional<gfx::Rect> boundsOf(const dom::Element& element) const;
  struct Found {
    gfx::Rect rect;  // around all its boxes
    const Box* box = nullptr;  // the first of them
    float x = 0, y = 0;        // of that
    bool isFixed = false;      // the position is the one when nothing is scrolled
  };
  const Found* find(const dom::Element& element) const;

  // ---- Text in form controls ----

  // On the page. Nothing if the control is not shown.
  std::optional<gfx::Rect> caretRect(const dom::Element& control, size_t offset) const;
  std::optional<size_t> textOffsetAt(const dom::Element& control, float x, float y) const;
  // Moves the text within the control, as far as there is any. Returns where it is.
  std::pair<float, float> scrollControl(const dom::Element& control, float x, float y);
  // The visible part of the control, on the page.
  std::optional<gfx::Rect> controlArea(const dom::Element& control) const;

  // The list or message on top, if there is one.
  std::optional<gfx::Rect> overlayRect() const;
  float maxListScroll() const { return maxListScroll_; }

 private:
  Layout();
  void index() const;
  void addOverlay(const Overlay& overlay, float scrollY, FontProvider& fonts, ImageProvider& images);
  std::unique_ptr<Box> root_;
  std::unique_ptr<Box> overlay_;
  float overlayHeight_ = 0, maxListScroll_ = 0;
  mutable std::unordered_map<const dom::Node*, Found> found_;  // filled when needed
  mutable bool isIndexed_ = false;
  const Box* canvasBox_ = nullptr;  // whose background covers the whole canvas
  css::Viewport viewport_;
  float width_ = 0, height_ = 0;
};

// ---- Internal steps ----

// Boxes for the document, or null if it has none.
std::unique_ptr<Box> buildBoxes(const dom::Document& document, const css::StyleEngine& styles,
                                ImageProvider& images);

std::unique_ptr<Box> buildList(const dom::Element& select, const css::ComputedStyle& around, int highlighted);
std::unique_ptr<Box> buildMessage(const dom::Element& about, const css::ComputedStyle& around, const std::string& text);

bool isImage(const dom::Element& e);  // also <input type=image>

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

constexpr float kIndefinite = -1;  // for heights, and for widths of containers

// Of the first line in there, relative to the border box.
std::optional<float> firstBaseline(const Box& box);

class BlockLayout {
 public:
  BlockLayout(const css::Viewport& viewport, FontProvider& fonts, ImageProvider& images)
      : viewport_(viewport), fonts_(fonts), images_(images) {}

  void layoutRoot(Box& root);
  // A box of its own, as wide as it needs to be.
  void layoutPanel(Box& box, float minWidth) {
    box.width = std::max(minWidth, shrinkToFit(box, viewport_.width, viewport_.width));
    box.width = constrainWidth(box, box.width, viewport_.width);
    layoutAsRoot(box, viewport_.height);
  }

  // For use by inline layout.
  void layoutAtomic(Box& box, float containerWidth, float containerHeight);
  void placeFloat(Box& box, Box& container, Floats& floats, float originX, float originY,
                  float y);
  void addOutOfFlow(Box& box, Box& container, float staticX, float staticY);
  // How wide the box may usefully be. Percentages refer to a width that is not
  // known here, so they do not count. Leaves the edges as if they were zero.
  ContentSizes contentSizes(Box& box);

  const css::Viewport& viewport() const { return viewport_; }
  FontProvider& fonts() { return fonts_; }

 private:
  friend class FlexLayout;
  friend class GridLayout;
  friend class TableLayout;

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
    // Which point of the box goes there: 0 is its start, 1 its end.
    float alignX = 0, alignY = 0;
    // What it is positioned by, if that is not all of the block.
    std::optional<gfx::Rect> area = {};
  };

  void resolveEdges(Box& box, float containerWidth);
  // The width that a box has by itself: nothing for auto.
  std::optional<float> ownWidth(Box& box, const css::Length& width, float containerWidth);
  // What follows from the height, if that is known and there is an aspect ratio.
  std::optional<float> widthFromHeight(Box& box, float containerHeight);
  float intrinsicWidth(Box& box, css::Intrinsic kind, float containerWidth);
  float constrainWidth(Box& box, float borderBoxWidth, float containerWidth);
  std::optional<float> definiteHeight(const Box& box, float containerHeight);
  float constrainHeight(const Box& box, float borderBoxHeight, float containerHeight);
  void setHeight(Box& box, float containerHeight);
  // Whether the length is known. Remembers when that depends on the container.
  bool isUsable(const css::Length& l, float containerHeight);
  // Without the limits of the box itself.
  ContentSizes innerContentSizes(Box& box);
  float shrinkToFit(Box& box, float available, float containerWidth);
  // With what is given of the border box, the rest follows from the proportions.
  // Its own limits do not count in a direction in which the container applies them.
  struct Limits {
    bool width = true, height = true;
  };
  void sizeReplaced(Box& box, float containerWidth, float containerHeight, std::optional<float> width = {},
                    std::optional<float> height = {}, Limits limits = {true, true});

  // Lays out what is inside a box whose width and edges are set, and sets its
  // height. (originX, originY) is the box's border box within the context of
  // `floats`. Returns margins that stick out at the bottom.
  Margins layoutContents(Box& box, float containerHeight, Floats& floats, float originX,
                         float originY);
  Margins layoutBlockChildren(Box& box, float innerHeight, Floats& floats, float originX,
                              float originY, float& contentBottom);
  void layoutAsRoot(Box& box, float containerHeight);
  // Finds out how high the box gets, and where its baseline is then. What is
  // inside still has to be laid out.
  std::optional<float> measure(Box& box, float containerHeight);
  static bool isSame(const Box& box, const Box::LaidOut& l, float containerHeight);
  void layoutPositioned(Box& container, size_t firstPending);

  Margins marginsAtTop(const Box& box, float containerWidth) const;
  bool isCollapsedThrough(const Box& box) const;
  static bool collapsesWithFirstChild(const Box& box);
  static bool collapsesWithLastChild(const Box& box);

  css::Viewport viewport_;
  FontProvider& fonts_;
  ImageProvider& images_;
  std::vector<OutOfFlow> pending_;
  bool usesHeight_ = false;  // whether what is laid out depends on the height around it
};

// Breaks the inline content of `block` into lines, starting at its content
// box. Returns the bottom of the last line, relative to the border box.
float layoutLines(BlockLayout& layout, Box& block, float innerHeight, Floats& floats, float originX,
                  float originY);
ContentSizes inlineContentSizes(BlockLayout& layout, Box& block);
bool hasInlineContent(const Box& block);  // anything that creates a line

// How much goes before the first of `n` things, and between them, to use up the free space.
struct Distribution {
  float before = 0, between = 0;
};
Distribution distribute(css::Alignment how, float free, size_t n, bool isReversed);

// The same for flex containers.
float layoutFlex(BlockLayout& layout, Box& box, float containerHeight, float innerHeight);
ContentSizes flexContentSizes(BlockLayout& layout, Box& box);  // without the edges

float layoutGrid(BlockLayout& layout, Box& box, float containerHeight, float innerHeight);
ContentSizes gridContentSizes(BlockLayout& layout, Box& box);

// And for tables. Here the height includes the captions and everything else.
void layoutTable(BlockLayout& layout, Box& box, float containerHeight);
ContentSizes tableContentSizes(BlockLayout& layout, Box& box);
void prepareTable(Box& box);  // finds the cells, and the borders that they share

}  // namespace twb::layout
