#pragma once

#include <algorithm>
#include <memory>
#include <optional>
#include <string>
#include <vector>

#include "css/style.h"
#include "css/style_engine.h"
#include "dom/dom.h"
#include "gfx/display_list.h"
#include "gfx/font.h"
#include "gfx/geometry.h"

namespace twb::layout {

struct Box;
struct InlineContent;  // see inline.cc
struct SvgPicture;     // see svg.h

// Part of a line. Positions are relative to the border box of the block that
// contains the line.
struct Fragment {
  enum class Kind {
    Text,
    Atomic,     // an image or inline-block; `box` has the position
    InlineBox,  // the background and borders of an inline element on this line
  };
  Kind kind = Kind::Text;
  Box* box = nullptr;
  gfx::Rect rect;      // Text: from ascent to descent. InlineBox: the border box
  float baseline = 0;  // Text only
  const gfx::Font* font = nullptr;
  gfx::ShapedText shaped;
  bool first = true, last = true;  // InlineBox: has the element's start or end
  bool rtl = false;                // Text only
  // Where its bytes come from in the text of the node or the form control: this many from
  // there on. None if it is no such text.
  uint32_t source = 0, sourceLength = 0;
  std::vector<uint32_t> sources;  // for each byte, and the end, if they do not just follow each other
  bool hasSource() const { return sourceLength > 0; }
  uint32_t sourceBegin() const { return source; }
  uint32_t sourceEnd() const { return source + sourceLength; }
  uint32_t sourceAt(uint32_t byte) const {
    if (sources.empty()) return source + std::min(byte, sourceLength);
    return byte < sources.size() ? sources[byte] : sources.back();
  }
};

struct Line {
  float top = 0, height = 0, baseline = 0;
  std::vector<Fragment> fragments;
  // For the text of form controls: what of it is on this line.
  float startX = 0;
  uint32_t sourceBegin = 0, sourceEnd = 0;
  bool endsHard = false;  // with a line break
  bool hasMore = false;   // lines after it are not shown
  const Box* loneBreak = nullptr;  // the <br> that is all there is on it
};

// A line along text, with what it looks like.
struct Decoration : css::TextDecoration {
  enum class Look : uint8_t { Solid, Double, Dotted, Dashed, Wavy };
  Look look = Look::Solid;
  std::optional<float> thickness, offset;  // the font's, if not given
};

struct ContentSizes {
  float min = 0, max = 0;  // of the border box
};

// Where the rows and columns of a table are; see table.cc.
struct TableGrid {
  struct Cell {
    Box* box = nullptr;
    int row = 0, column = 0, rowSpan = 1, columnSpan = 1;
  };
  struct Column {
    Box* box = nullptr;     // <col>, if there is one
    float min = 0, max = 0, percent = 0;
    bool isFixed = false;   // has a width of its own
    bool isCollapsed = false;
    float x = 0, width = 0;  // from the start of the grid, as used
  };
  struct Row {
    Box* box = nullptr;
    Box* group = nullptr;
    float y = 0, height = 0, ascent = 0;
    bool isCollapsed = false;
  };
  struct Group {
    Box* box = nullptr;
    size_t begin = 0, end = 0;  // its rows
  };
  std::vector<Column> columns;
  std::vector<Row> rows;
  std::vector<Cell> cells;
  std::vector<Box*> captions;
  std::vector<Group> groups;           // in the order in which they are shown
  bool isMeasured = false;             // the columns have their sizes
  // A piece of a border that cells share.
  struct Edge {
    css::BorderSide side;
    bool isHorizontal = false;
    int row = 0, column = 0, length = 1;  // where it starts, in rows and columns
    gfx::Rect rect;                       // relative to the table
  };
  std::vector<Edge> edges;
};

// A node of the layout tree. It lives until the next layout, which starts
// over from the document.
struct Box {
  enum class Kind {
    Block,      // contains either blocks or lines; inline-blocks are this too
    Inline,
    Text,
    Replaced,   // an image, or something else with content of its own
    Break,      // <br>
    WordBreak,  // <wbr>
  };

  // How a Block arranges its children.
  enum class Inside : uint8_t { Flow, Flex, Grid, Table, TableGroup, TableRow, TableColumns };

  Kind kind = Kind::Block;
  Inside inside = Inside::Flow;
  bool isItem = false;  // of a container that is not Flow; then neither float nor inline-level
  const dom::Node* node = nullptr;  // for anonymous boxes, whose content it is
  std::shared_ptr<const css::ComputedStyle> style;  // Text: that of the parent
  std::optional<css::PseudoElement> pseudo;  // which one of the node this is
  Box* parent = nullptr;
  std::vector<std::unique_ptr<Box>> children;
  std::string text;    // Text only
  std::string image;   // Replaced: the URL, if it comes from the style rather than being the element
  std::string marker;  // text such as "3." outside a list item; empty for a bullet
  bool hasMarker = false;
  std::string markerImage;  // its URL, if it is there; or else the above
  float markerWidth = 0, markerHeight = 0;
  std::unique_ptr<Fragment> markerFragment;  // text, or the area of the bullet
  bool anonymous = false;
  bool isControlText = false;  // what a form control has for its value
  std::string widest;  // for a <select>: the label that it needs to have room for
  float scrollX = 0, scrollY = 0;  // how far the contents have been moved to the left and up
  // What the contents cover before that, from the padding box, which is part of it.
  gfx::Rect reach;
  float stuckX = 0, stuckY = 0;  // how far a sticky box has been moved
  // Of a positioned box: the size of what its offsets are from. Out of the flow, also where it is in there.
  gfx::Rect insetArea;
  std::vector<Decoration> decorations;  // that apply to text in here

  // The border box, relative to that of the box that placed this one.
  float x = 0, y = 0, width = 0, height = 0;
  css::Edges<float> margin, borderWidth, padding;  // as used
  // The room that this box and those in it take, in the same coordinates as `x`,
  // with transforms. And where anything of them is drawn, such as shadows.
  gfx::Rect overflow, ink;
  const Box* placer = nullptr;  // the box that `x` and `y` are relative to
  uint32_t order = 0;  // position in the document

  // Whether the box is drawn as a whole, after normal content.
  bool isLayer = false;
  // Whether it also has its own order for the layers inside.
  bool isContext = false;
  const Box* context = nullptr;  // the one that this box is in
  // The layers of this context that are placed by a box outside of it.
  std::vector<const Box*> escaped;
  // Everything positioned in here is relative to this box, even if it is fixed.
  bool holdsFixed = false;

  // Blocks: exactly one of these two is in use, if there is content.
  std::vector<Line> lines;
  std::vector<Box*> blocks;
  // Floats and absolutely positioned boxes that this block placed.
  std::vector<Box*> floats;
  std::vector<Box*> positioned;

  // What the height of a Block would be if only its contents counted.
  float naturalHeight = 0;
  // The height of the border box, if the container has decided it; else negative.
  float givenHeight = -1;
  // How the contents are moved down in a cell that is higher than they are: by
  // this part of the free space, and this distance.
  float freeAbove = 0, contentOffset = 0;

  std::unique_ptr<TableGrid> table;
  std::shared_ptr<const SvgPicture> svg;  // what an <svg> shows
  // What clip-path and mask leave of it, if they are more than a rounded rectangle or an
  // image. As opaque as the box is to be shown there; from the border box.
  std::shared_ptr<const SvgPicture> clipPicture, maskPicture;
  std::vector<gfx::Filter> svgFilters;  // what a <filter> comes to
  // Of a grid: the style, but with the tracks that came out of it.
  std::shared_ptr<const css::GridContainer> usedGrid;
  // Of a table or cell whose borders are shared with others.
  std::optional<css::Edges<float>> sharedBorder;
  bool isCut = false;  // a cell of which rows or columns are not shown
  float captionAbove = 0, captionBelow = 0;  // Table: the room around the grid
  bool hasGaps = false;  // rows, columns and groups: does not fill the gaps between cells

  // What the contents need, without the box's own limits.
  std::optional<ContentSizes> contentSizes;
  // What a box was laid out with as the root of a formatting context, and what
  // came out. Doing it again with the same would not change anything.
  struct LaidOut {
    float width, containerHeight, givenHeight;
    css::Edges<float> padding;
    float freeAbove, contentOffset;
    bool usesHeight;  // whether anything inside depends on the two heights
    float naturalHeight;
    std::optional<float> baseline;  // of the first line
  };
  std::optional<LaidOut> laidOut;  // as it is now
  // All that were tried. Without them, every container that lays out its
  // children twice would double the work for those further in.
  std::vector<LaidOut> measured;

  std::unique_ptr<InlineContent> inlineContent;
  mutable signed char inlineState = -1;  // cached by hasInlineContent()

  Box();
  ~Box();

  bool isAtomic() const {
    return kind == Kind::Replaced || (kind == Kind::Block && isInlineLevel());
  }
  // Whether `style` is this box's own, rather than that of the element around it.
  bool hasOwnStyle() const {
    return !anonymous && kind != Kind::Text && kind != Kind::Break && kind != Kind::WordBreak;
  }
  bool isFloating() const { return !isItem && hasOwnStyle() && style->floating != css::Float::None && !isOutOfFlow(); }
  bool isOutOfFlow() const {
    return hasOwnStyle() && (style->position == css::Position::Absolute ||
                          style->position == css::Position::Fixed);
  }
  bool isPositioned() const { return hasOwnStyle() && style->position != css::Position::Static; }
  // Whether absolute positions in here are relative to this box.
  bool holdsPositioned() const { return isPositioned() || holdsFixed; }
  bool hasOwnZIndex() const {
    return !style->zIndexAuto && (isPositioned() || (isItem && (parent->inside == Inside::Flex || parent->inside == Inside::Grid)));
  }
  bool isInlineLevel() const;
  bool clipsContents() const;
  // Whether its contents can be moved, at least by scripts. Text in form controls has its own way.
  bool isScroller() const;
  // Floats inside never affect the outside, and margins do not collapse with it.
  bool isFormattingRoot() const;

  float contentX() const { return borderWidth.left + padding.left; }
  float contentY() const { return borderWidth.top + padding.top; }
  float horizontalEdges() const {
    return borderWidth.left + borderWidth.right + padding.left + padding.right;
  }
  float verticalEdges() const {
    return borderWidth.top + borderWidth.bottom + padding.top + padding.bottom;
  }
  float contentWidth() const { return std::max(0.f, width - horizontalEdges()); }
};

}  // namespace twb::layout
