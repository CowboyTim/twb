#pragma once

#include <optional>
#include <vector>

#include "layout/box.h"

// Shared by painting and hit testing, which visit boxes in opposite order.

namespace twb::layout {

// A box and the position of its border box on the page.
struct Placed {
  const Box* box = nullptr;
  float x = 0, y = 0;

  Placed child(const Box& b) const { return {&b, x + b.x, y + b.y}; }
  gfx::Rect rect() const { return {x, y, box->width, box->height}; }
  gfx::Rect overflow() const { return box->overflow.translated(x - box->x, y - box->y); }
  // What contents are cut off at.
  std::optional<gfx::Rect> clip() const {
    if (!box->clipsContents()) return std::nullopt;
    const auto& w = box->borderWidth;
    return gfx::Rect{x + w.left, y + w.top, std::max(0.f, box->width - w.left - w.right),
                     std::max(0.f, box->height - w.top - w.bottom)};
  }
};

// Whether the box is drawn as a whole, after normal content.
bool isLayer(const Box& box);
// Whether it also has its own order for the layers inside.
bool isStackingContext(const Box& box);

struct Layer {
  Placed placed;
  std::optional<gfx::Rect> clip;  // of the boxes between it and the context
  int z = 0;
};

// The layers of a stacking context, from back to front.
std::vector<Layer> layersIn(const Placed& context, float scrollX, float scrollY);

}  // namespace twb::layout
