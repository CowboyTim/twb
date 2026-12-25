#pragma once

#include <optional>
#include <vector>

#include "css/matrix.h"
#include "layout/box.h"

// Shared by painting and hit testing, which visit boxes in opposite order.

namespace twb::layout {

// What contents are cut off at.
struct Clip {
  gfx::Rect rect;
  gfx::Corners corners;
  bool contains(float x, float y) const;
};

// Several of them, which all count.
struct Clips {
  std::optional<gfx::Rect> square;  // all without round corners, as one
  std::vector<Clip> rounded;
  void add(const Clip& c);
  bool contains(float x, float y) const;
};

// A box and the position of its border box on the page.
struct Placed {
  const Box* box = nullptr;
  float x = 0, y = 0;

  Placed child(const Box& b) const { return {&b, x + b.x, y + b.y}; }
  gfx::Rect rect() const { return {x, y, box->width, box->height}; }
  // What the box and everything in it covers, as it is drawn.
  gfx::Rect ink() const { return box->ink.translated(x - box->x, y - box->y); }
  std::optional<Clip> clip() const;
  // Of a box that placed this one, or that placed the box that did, and so on.
  std::optional<gfx::Rect> rectOf(const Box& ancestor) const;
};

struct Layer {
  Placed placed;
  Clips clips;  // of the boxes between it and the context
  int z = 0;
};

// The layers of a stacking context, from back to front.
std::vector<Layer> layersIn(const Placed& context, float scrollX, float scrollY);

// Runs visit(box) for every box that this one placed.
template <typename Visit>
void eachPlaced(const Box& box, Visit visit) {
  for (Box* b : box.blocks) visit(*b);
  for (Box* b : box.floats) visit(*b);
  for (const Line& line : box.lines) {
    for (const Fragment& f : line.fragments) {
      if (f.kind == Fragment::Kind::Atomic) visit(*f.box);
    }
  }
  for (Box* b : box.positioned) visit(*b);
}

// Whether it stays where it is when the page scrolls.
inline bool isInViewport(const Box& b) {
  return !b.anonymous && b.style->position == css::Position::Fixed && b.placer && !b.placer->parent;
}

// How transforms change a box and what is in it.
struct Space {
  css::Matrix total;      // from the outermost box around it that keeps depth
  gfx::Transform onto;    // to what is around it
  bool isMoved = false;   // whether `onto` does anything
  bool isShown = true;    // false if its back is turned to us, or its edge
};
// `around` is the total of the box around it, if that keeps depth.
Space spaceOf(const Placed& box, const css::Matrix& around);
// Of a box that keeps depth, with this total. What is nearer to us comes later.
void sortByDepth(std::vector<Layer>& layers, const css::Matrix& total);

}  // namespace twb::layout
