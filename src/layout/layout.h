#pragma once

#include <deque>
#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <unordered_map>

#include "css/properties.h"
#include "css/style_engine.h"
#include "dom/dom.h"
#include "dom/range.h"
#include "gfx/canvas.h"
#include "gfx/raster.h"
#include "layout/box.h"
#include "layout/placed.h"

namespace twb::layout {

struct SvgPicture;  // see svg.h

// Fonts for the text of a page.
class FontProvider {
 public:
  virtual ~FontProvider() = default;
  // The best font at hand that has this character, or else the font that would
  // be used for a plain letter. Null only if there is no font at all.
  virtual const gfx::Font* fontFor(const css::ComputedStyle& style, char32_t character) = 0;
  // For this, it is the first one that is there, whose metrics lines have.
  static constexpr char32_t kAnyCharacter = 0;
};

// Text that is not part of the page, such as that in a <canvas>.
gfx::TextLine shapeLine(FontProvider& fonts, const css::ComputedStyle& style, const std::string& text);

// What anything replaced is given that has no size.
constexpr float kUsualWidth = 300, kUsualHeight = 150;

// An image that can be drawn at any size.
class ScalableImage {
 public:
  virtual ~ScalableImage() = default;
  // As it looks at this size, in CSS pixels. May be null.
  virtual std::shared_ptr<const SvgPicture> at(float width, float height) = 0;
};

struct ImageInfo {
  gfx::ImageId id = 0;  // 0: not available (yet)
  float width = 0, height = 0;  // CSS pixels
  bool failed = false;
  // Not made of pixels. Then the size is what the image is given where nothing says how
  // large it should be, and it may only have one of its own in part, or proportions.
  std::shared_ptr<ScalableImage> scalable = nullptr;
  bool hasWidth = true, hasHeight = true;
  float ratio = 0;  // 0: any

  float proportions() const { return scalable ? ratio : height > 0 ? width / height : 0; }
};

class ImageProvider {
 public:
  virtual ~ImageProvider() = default;
  virtual ImageInfo imageFor(const dom::Element& img) = 0;
  virtual ImageInfo backgroundFor(const std::string& url) = 0;
  // For drawing without the GPU. The address is as the element has it.
  struct Pixels {
    std::shared_ptr<const gfx::Bitmap> bitmap = nullptr;
    ImageInfo scalable = {};  // or else this
  };
  virtual Pixels pixelsAt(const std::string& /*url*/, const dom::Element& /*from*/) { return {}; }
  // Another document made of SVG, which a <use> takes a part of. It stays as long as
  // this does. Nulls while there is none.
  struct Shapes {
    const dom::Document* document = nullptr;
    const css::StyleEngine* styles = nullptr;
    ImageProvider* images = nullptr;  // for those in there
  };
  virtual Shapes shapesAt(const std::string& /*url*/) { return {}; }
  // A part of the picture, drawn at this size.
  virtual ImageInfo pictureFor(const std::shared_ptr<const SvgPicture>& /*picture*/, const gfx::Rect& /*area*/, int /*width*/, int /*height*/) { return {}; }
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

// What the keyboard goes to, and what is selected.
struct Focus {
  const dom::Element* element = nullptr;
  const dom::Between* selected = nullptr;
  // Where text would be put, in what can be edited.
  std::optional<gfx::Rect> caret = std::nullopt;
  gfx::Color caretColor = {};
};

// Whether users may select this text; see `user-select`.
bool isSelectable(const Box& text);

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

  // An element of which some properties have other values now, but nothing else.
  struct Restyle {
    const dom::Element* element = nullptr;
    std::optional<css::PseudoElement> pseudo;
    std::vector<css::Prop> props;
  };
  // Its style, given that of the box around it.
  using StyleOf = std::function<std::optional<css::ComputedStyle>(const Restyle&, const css::ComputedStyle* around)>;
  // Makes the best of the layout as it is. Returns false, with nothing changed, if it
  // takes a new one.
  bool restyle(std::span<const Restyle> changes, const StyleOf& styleOf, const css::StyleEngine& styles, FontProvider& fonts, ImageProvider& images);

  // ---- Scrolling ----

  // Where the contents of an element are, and where they can go.
  struct Scroll {
    float x = 0, y = 0, minX = 0, maxX = 0, maxY = 0;
    bool isForUsersX = false, isForUsersY = false;  // rather than just for scripts
    bool staysX = false, staysY = false;            // what is around it does not go on where it ends
  };
  std::optional<Scroll> scrollOf(const dom::Element& element) const;
  // As far as possible. Returns whether anything has moved.
  bool scrollTo(const dom::Element& element, float x, float y);
  // From the innermost one, which may be the element. The page is not one of them.
  std::vector<const dom::Element*> scrollersAround(const dom::Element& element) const;
  // How far it has been moved so that it stays in view, by itself or with what it is in.
  std::pair<float, float> stuckBy(const dom::Element& element) const;
  // Sticky boxes go along with the page.
  void scrollPage(float x, float y);
  struct Thumb {
    const dom::Element* element = nullptr;
    bool isVertical = true;
    float factor = 0;  // how far the contents move with it
  };
  // The part of a scrollbar that can be moved, at this point of the page.
  std::optional<Thumb> thumbAt(float x, float y, float scrollX, float scrollY) const;
  // Whether users can move the page, sideways and up and down.
  std::pair<bool, bool> pageScrolls() const;
  // Where the thumb of the page's own scrollbar is in the viewport.
  std::optional<gfx::Rect> pageThumb(float scrollY) const;
  static std::optional<gfx::Rect> thumbOf(const Box& box, bool isVertical);  // from the border box

  const Box* root() const { return root_.get(); }
  // The area that can be scrolled to, at least as large as the viewport.
  float width() const { return width_; }
  float height() const { return height_; }

  // Draws the part that is visible at this scroll position, on white paper or on
  // what is there already.
  void paint(gfx::Canvas& canvas, float scrollX, float scrollY, ImageProvider& images, const Focus& focus = {},
             bool hasPaper = true) const;
  // How much of an element is not cut off by what is around it, up to `root`, or to an
  // area of the viewport if that is null. All from the top left of the viewport.
  struct Overlap {
    bool isIntersecting = false;  // even if it is only an edge
    gfx::Rect target, seen, root;
  };
  using Margins = std::array<css::Length, 4>;
  // `shape`: where the target is on the screen, if it is part of a picture.
  Overlap overlapOf(const dom::Element& target, const std::optional<gfx::Rect>& shape, const dom::Element* root, const gfx::Rect& viewport, float scrollX, float scrollY,
                    const Margins& margin, const Margins& ofScrollers) const;
  struct Hit {
    const dom::Node* node = nullptr;
    css::Cursor cursor = css::Cursor::Auto;
  };
  // The innermost node at a point of the page.
  Hit nodeAt(float x, float y, float scrollX, float scrollY) const;
  // All of them, from the front to the back.
  std::vector<const dom::Node*> nodesAt(float x, float y, float scrollX, float scrollY) const;
  // Where an element is, or if it has no box, what comes after it.
  std::optional<gfx::Rect> boundsOf(const dom::Element& element) const;
  struct Found {
    gfx::Rect rect;  // around all its boxes, as they are seen
    gfx::Rect area;  // the same without transforms
    const Box* box = nullptr;  // the first of them
    float x = 0, y = 0;        // of that
    bool isFixed = false;      // the position is the one when nothing is scrolled
    // From where the box is to where it is seen, if there is any transform.
    const gfx::Transform* transform = nullptr;
  };
  const Found* find(const dom::Element& element) const;
  // An element within a picture made of SVG, or one that is a picture.
  struct InPicture {
    gfx::Rect box;          // around the shapes, in its own coordinates
    gfx::Affine toPicture;  // from there
    float x = 0, y = 0;                         // of the picture on the page
    const gfx::Transform* transform = nullptr;  // as above
    bool isFixed = false;
  };
  const InPicture* findInPicture(const dom::Element& element) const;
  // Null if it has no box.
  std::shared_ptr<const css::ComputedStyle> styleOf(const dom::Element& element, std::optional<css::PseudoElement> pseudo) const;

  // ---- Text ----

  // Offsets are in the UTF-8 of the node. What is fixed is where it is when nothing is scrolled.
  struct TextRect {
    gfx::Rect rect;
    bool isFixed = false;
  };
  // These also know each <br> that is alone on its line, with the offset 0.
  bool shows(const dom::Node& text) const;
  // One for each part of a line.
  std::vector<TextRect> rectsOf(const dom::Text& text, size_t from, size_t to) const;
  std::optional<TextRect> caretAt(const dom::Node& text, size_t offset) const;
  struct Spot {
    const dom::Node* text = nullptr;
    size_t offset = 0;
  };
  // What is nearest to a point of the page, perhaps only in a part of the document.
  std::optional<Spot> spotAt(float x, float y, float scrollX, float scrollY, const dom::Node* within = nullptr) const;
  // Where the line begins and ends that this is on.
  std::optional<std::pair<Spot, Spot>> lineAround(const dom::Node& text, size_t offset) const;
  // The box with that line and those around it, such as a paragraph.
  const Box* blockAround(const dom::Node& text) const;
  // The next or previous one that is shown, in the order of the document.
  const dom::Node* textBeside(const dom::Node* text, bool isAfter) const;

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
  struct TextPart {
    const dom::Node* text;
    const Line* line;
    const Fragment* fragment;  // null for a <br>
    size_t begin() const { return fragment ? fragment->sourceBegin() : 0; }
    size_t end() const { return fragment ? fragment->sourceEnd() : 0; }
    gfx::Rect rect() const { return fragment ? fragment->rect : gfx::Rect{line->startX, line->top, 0, line->height}; }
    Placed block;
    const gfx::Transform* transform;
    bool isFixed;
  };
  void indexText() const;
  const TextPart* partAt(const dom::Node& text, size_t offset, bool prefersBefore) const;
  static gfx::Rect rectIn(const TextPart& part, size_t from, size_t to);
  void finish();
  void measureAgain(std::map<uint32_t, Box*, std::greater<>> stale);  // by order
  void forgetPlaces();
  Box* scrollerOf(const dom::Element& element) const;
  void findSticky(Box& box);
  void findPictures(Box& box);
  void stick(const Box* moved, bool isAll);
  void addOverlay(const Overlay& overlay, float scrollY, FontProvider& fonts, ImageProvider& images);
  std::unique_ptr<Box> root_;
  std::unique_ptr<Box> overlay_;
  float overlayHeight_ = 0, maxListScroll_ = 0;
  mutable std::unordered_map<const dom::Node*, Found> found_;  // filled when needed
  mutable std::deque<gfx::Transform> transforms_;                // that are used there
  mutable bool isIndexed_ = false, isTextIndexed_ = false;
  mutable std::vector<TextPart> texts_;  // likewise
  mutable std::unordered_map<const dom::Node*, std::vector<size_t>> textsOf_;
  std::vector<Box*> sticky_;
  std::vector<Box*> pictures_;  // made of SVG
  std::vector<Box*> shaped_;    // of which a part is shown, as pictures say
  mutable std::unordered_map<const dom::Node*, InPicture> inPictures_;  // filled when needed
  float pageX_ = 0, pageY_ = 0;  // where the page is, for them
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
  static bool holdsEditing(const Box& box);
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
float emptyLineHeight(BlockLayout& layout, const css::ComputedStyle& style);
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
