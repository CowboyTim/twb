#pragma once

#include <functional>

#include "layout/layout.h"
#include "layout/paint_values.h"
#include "layout/pen.h"

// Backgrounds, borders, shadows and outlines.

namespace twb::layout {

class Decorator {
 public:
  // A box, or the part of an inline one that is on a line.
  struct Area {
    gfx::Rect border;  // the border box
    css::Edges<float> widths, padding;
    bool hasLeft = true, hasRight = true;
    // If set, the background covers this instead.
    const gfx::Rect* everywhere = nullptr;
  };

  Decorator(Pen& pen, ImageProvider& images, const gfx::Rect& viewport) : pen_(pen), images_(images), viewport_(viewport) {}

  // drawText() draws the text in the box, for backgrounds that only show there.
  void background(const css::ComputedStyle& s, const Area& a, const std::function<void()>& drawText);
  void shadows(const css::ComputedStyle& s, const Area& a, bool isInside);
  void border(const css::ComputedStyle& s, const Area& a);
  void outline(const css::ComputedStyle& s, const Area& a);
  // Draws what says how much of the box is shown, by its opacity.
  void mask(const css::ComputedStyle& s, const Area& a);
  // One straight side, in device pixels.
  void side(const css::BorderSide& side, const gfx::Rect& r, bool isHorizontal, bool isTopLeft);

 private:
  struct Tiles {
    const css::Term *x, *y;             // where the first is
    std::span<const css::Term> size, repeat;
    gfx::Rect origin, clip;
    gfx::Corners corners;               // of the clip
  };
  struct Shape {
    gfx::Rect rect;
    gfx::Corners corners;
  };
  struct Image {
    ImageInfo info;           // or else:
    const css::Term* gradient = nullptr;
    bool isKnown() const { return gradient || (info.id != 0 && info.width > 0 && info.height > 0); }
  };
  gfx::Corners cornersFor(const css::ComputedStyle& s, const Area& a) const;
  Shape shapeFor(const css::Term& word, const css::ComputedStyle& s, const Area& a) const;
  Image imageFor(const css::Term& term);
  void drawTiles(const css::ComputedStyle& s, const Image& image, const Tiles& t);
  void drawImage(const css::ComputedStyle& s, const Image& image, const gfx::Rect& tile, const gfx::Rect& rect, const gfx::Corners& corners, bool repeats, bool isRound);
  void drawBorder(const css::BorderSide (&sides)[4], const gfx::Rect& r, const gfx::Corners& corners, bool hasLeft, bool hasRight);
  bool borderImage(const css::ComputedStyle& s, const Area& a);
  void curved(const css::BorderSide& side, int which, const gfx::Rect& d, const gfx::Corners& corners, const gfx::Widths& w);

  Pen& pen_;
  ImageProvider& images_;
  const gfx::Rect viewport_;
};

}  // namespace twb::layout
