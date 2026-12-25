#pragma once

#include <array>
#include <optional>
#include <vector>

#include "css/matrix.h"
#include "css/terms.h"
#include "layout/layout.h"
#include "gfx/display_list.h"
#include "layout/box.h"

// Computed values as what is needed to draw them. Lengths are CSS pixels.

namespace twb::layout {

// Of a border box this large. Corners that would overlap are made smaller.
gfx::Corners cornersOf(const css::ComputedStyle& style, float width, float height);
gfx::Corners fitted(gfx::Corners c, float width, float height);
// Of a shape that is this much larger on all sides.
gfx::Corners spread(const gfx::Corners& c, float by);

struct Shadow {
  gfx::Color color;
  float x = 0, y = 0, blur = 0, spread = 0;
  bool isInside = false;
};
// Of box-shadow or text-shadow, the topmost first.
std::vector<Shadow> shadowsOf(const css::ComputedStyle& style, css::Prop prop);

// Of filter or backdrop-filter. Lengths become device pixels.
std::vector<gfx::Filter> filtersOf(const css::ComputedStyle& style, css::Prop prop, float scale);
// As matrices of gfx::Filter.
std::array<float, 20> saturation(float amount);
std::array<float, 20> hueRotation(double degrees);
gfx::BlendMode blendModeOf(const css::Term& word);

// For an area at (0, 0). Nothing if it is no gradient.
std::optional<gfx::Gradient> gradientOf(const css::Term& image, float width, float height, gfx::Color current);
struct ImageChoice {
  const css::Term* image = nullptr;  // a URL or a gradient; null for none
  float density = 1;                 // how many of its pixels are one CSS pixel
};
// Takes the best one of an image-set().
ImageChoice imageOf(const css::Term& image, float scale);

// A point given by a computed position or origin.
struct Point {
  float x = 0, y = 0;
};
Point placeOf(const css::Term& position, float width, float height);

// ---- Transforms ----

bool isTransformed(const css::ComputedStyle& style);
// Whether the element is drawn as one thing, for a reason other than its position.
bool isGroup(const css::ComputedStyle& style);
// Whether fixed descendants are positioned by it as well.
bool holdsFixed(const css::ComputedStyle& style);
// Where the points of a box go, for a border box at (x, y).
css::Matrix transformOf(const css::ComputedStyle& style, const gfx::Rect& border);
// What the box's perspective does to its children.
css::Matrix perspectiveOf(const css::ComputedStyle& style, const gfx::Rect& border);
bool keepsDepth(const css::ComputedStyle& style);

// ---- Shapes ----

// What the lengths of clip-path refer to.
gfx::Rect clipBoxOf(const css::ComputedStyle& style, const gfx::Rect& border, const css::Edges<float>& borderWidth,
                    const css::Edges<float>& padding, const css::Edges<float>& margin);
// Of clip-path, as far as it is a rounded rectangle.
struct ClipShape {
  gfx::Rect rect;
  gfx::Corners corners;
};
std::optional<ClipShape> clipShapeOf(const css::ComputedStyle& style, const gfx::Rect& border, const css::Edges<float>& borderWidth,
                                     const css::Edges<float>& padding, const css::Edges<float>& margin);

// Says which image to draw, for one that takes up `whole` in device pixels and is `width`
// by `height` in CSS pixels. `draw` has everything else already. False if there is none.
bool findImage(gfx::DrawImage& draw, const ImageInfo& info, ImageProvider& images, float width, float height, const gfx::Rect& whole);

}  // namespace twb::layout
