#pragma once

#include <algorithm>
#include <memory>
#include <string>
#include <vector>

#include "css/style.h"
#include "dom/dom.h"
#include "gfx/font.h"
#include "gfx/geometry.h"

namespace twb::layout {

struct Box;
struct InlineContent;  // see inline.cc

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
  // For the text of form controls: the offset of each byte in Box::text, and of the end.
  std::vector<uint32_t> sources;
};

struct Line {
  float top = 0, height = 0, baseline = 0;
  std::vector<Fragment> fragments;
  // For the text of form controls: what of it is on this line.
  float startX = 0;
  uint32_t sourceBegin = 0, sourceEnd = 0;
  bool endsHard = false;  // with a line break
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

  Kind kind = Kind::Block;
  const dom::Node* node = nullptr;  // for anonymous boxes, whose content it is
  std::shared_ptr<const css::ComputedStyle> style;  // Text: that of the parent
  Box* parent = nullptr;
  std::vector<std::unique_ptr<Box>> children;
  std::string text;    // Text only
  std::string marker;  // text such as "3." outside a list item; empty for a bullet
  bool hasMarker = false;
  std::unique_ptr<Fragment> markerFragment;  // text, or the area of the bullet
  bool anonymous = false;
  bool isControlText = false;  // what a form control has for its value
  std::string widest;  // for a <select>: the label that it needs to have room for
  float scrollX = 0, scrollY = 0;  // how far the contents have been moved, in form controls
  std::vector<css::TextDecoration> decorations;  // that apply to text in here

  // The border box, relative to that of the box that placed this one.
  float x = 0, y = 0, width = 0, height = 0;
  css::Edges<float> margin, borderWidth, padding;  // as used
  // What this box and those in it cover, in the same coordinates as `x`.
  gfx::Rect overflow;
  uint32_t order = 0;  // position in the document

  // Blocks: exactly one of these two is in use, if there is content.
  std::vector<Line> lines;
  std::vector<Box*> blocks;
  // Floats and absolutely positioned boxes that this block placed.
  std::vector<Box*> floats;
  std::vector<Box*> positioned;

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
  bool isFloating() const { return hasOwnStyle() && style->floating != css::Float::None && !isOutOfFlow(); }
  bool isOutOfFlow() const {
    return hasOwnStyle() && (style->position == css::Position::Absolute ||
                          style->position == css::Position::Fixed);
  }
  bool isPositioned() const { return hasOwnStyle() && style->position != css::Position::Static; }
  bool isInlineLevel() const;
  bool clipsContents() const;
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
