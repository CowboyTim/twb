#include "layout/placed.h"

#include <cmath>

#include "css/properties.h"
#include "css/terms.h"
#include "layout/paint_values.h"

namespace twb::layout {

using gfx::Rect;

bool Clip::contains(float px, float py) const {
  if (!(px >= rect.x && px < rect.right() && py >= rect.y && py < rect.bottom())) return false;
  for (int i = 0; i < 4; ++i) {
    const float rx = corners.x[i], ry = corners.y[i];
    if (rx <= 0 || ry <= 0) continue;
    const bool isRight = i == 1 || i == 2, isBelow = i >= 2;
    const float dx = isRight ? px - (rect.right() - rx) : rect.x + rx - px, dy = isBelow ? py - (rect.bottom() - ry) : rect.y + ry - py;
    if (dx > 0 && dy > 0 && dx * dx / (rx * rx) + dy * dy / (ry * ry) > 1) return false;
  }
  return true;
}

void Clips::add(const Clip& c) {
  if (!c.corners.areSquare()) {
    rounded.push_back(c);
  } else {
    square = square ? square->intersected(c.rect) : c.rect;
  }
}

bool Clips::contains(float x, float y) const {
  if (square && !Clip{*square, {}}.contains(x, y)) return false;
  return std::all_of(rounded.begin(), rounded.end(), [&](const Clip& c) { return c.contains(x, y); });
}

std::optional<Clip> Placed::clip() const {
  if (!box->clipsContents()) return std::nullopt;
  const auto& w = box->borderWidth;
  Clip out{{x + w.left, y + w.top, std::max(0.f, box->width - w.left - w.right), std::max(0.f, box->height - w.top - w.bottom)}, {}};
  if (box->hasOwnStyle()) out.corners = cornersOf(*box->style, box->width, box->height).inside(w.top, w.right, w.bottom, w.left);
  return out;
}

std::optional<Rect> Placed::rectOf(const Box& ancestor) const {
  float left = x, top = y;
  for (const Box* b = box; b; b = b->placer) {
    if (b == &ancestor) return Rect{left, top, b->width, b->height};
    left -= b->x;
    top -= b->y;
  }
  return std::nullopt;
}

Space spaceOf(const Placed& p, const css::Matrix& around) {
  Space out;
  const Box& b = *p.box;
  if (b.anonymous || !b.isLayer) return out;
  const Box* parent = b.parent;
  while (parent && parent->anonymous) parent = parent->parent;
  const bool isDeep = parent && parent->isContext && keepsDepth(*parent->style);
  const bool isInPerspective = parent && !css::isInitial(*parent->style, css::Prop::Perspective);
  const bool hidesBack = css::isWord(*b.style, css::Prop::BackfaceVisibility, "hidden");
  if (!isTransformed(*b.style) && !isDeep && !isInPerspective) return out;
  out.total = transformOf(*b.style, p.rect());
  if (isInPerspective) {
    if (const auto r = p.rectOf(*parent)) out.total = perspectiveOf(*parent->style, *r) * out.total;
  }
  if (isDeep) out.total = around * out.total;
  const gfx::Transform plane = out.total.onPlane();
  const double determinant = plane.determinant();
  if (!(std::abs(determinant) > 1e-12) || (hidesBack && determinant < 0)) out.isShown = false;
  out.onto = plane;
  if (isDeep) {
    const auto back = around.onPlane().inverse();
    if (back) out.onto = *back * plane;
    if (!back) out.isShown = false;
  }
  const gfx::Transform& t = out.onto;
  out.isMoved = !(t.isTranslation() && t.e == 0 && t.f == 0);
  return out;
}

namespace {

void collectLayers(const Placed& parent, const Box& context, const Clips& outerClips, float scrollX, float scrollY, std::vector<Layer>& out);

void addLayer(Placed p, const Box& context, const Clips& clips, float scrollX, float scrollY, std::vector<Layer>& out) {
  const Box& b = *p.box;
  const bool isFree = isInViewport(b);
  if (isFree) {
    p.x += scrollX;
    p.y += scrollY;
  }
  static const Clips kNone;
  const Clips& own = isFree ? kNone : clips;
  if (b.isLayer) out.push_back({p, own, b.hasOwnZIndex() ? b.style->zIndex : 0});
  if (!b.isContext) collectLayers(p, context, own, scrollX, scrollY, out);
}

void collectLayers(const Placed& parent, const Box& context, const Clips& outerClips, float scrollX, float scrollY, std::vector<Layer>& out) {
  Clips more;
  const Clips* clips = &outerClips;
  if (const auto c = parent.clip()) {
    more = outerClips;
    more.add(*c);
    clips = &more;
  }
  eachPlaced(*parent.box, [&](const Box& b) {
    if (b.context == &context) addLayer(parent.child(b), context, *clips, scrollX, scrollY, out);
  });
}

}  // namespace

std::vector<Layer> layersIn(const Placed& context, float scrollX, float scrollY) {
  std::vector<Layer> out;
  // The context's own clip counts, too, but not for what is fixed.
  collectLayers(context, *context.box, {}, scrollX, scrollY, out);
  for (const Box* b : context.box->escaped) {
    // Where the box is that placed it. The root does not move with the viewport.
    const Box& placer = *b->placer;
    Placed p{&placer, placer.x, placer.y};
    if (placer.parent) {
      const auto r = context.rectOf(placer);
      if (!r) continue;
      p = {&placer, r->x, r->y};
    }
    addLayer(p.child(*b), *context.box, {}, scrollX, scrollY, out);
  }
  std::sort(out.begin(), out.end(), [](const Layer& a, const Layer& b) {
    return a.z != b.z ? a.z < b.z : a.placed.box->order < b.placed.box->order;
  });
  return out;
}

// What is nearer to us comes later.
void sortByDepth(std::vector<Layer>& layers, const css::Matrix& total) {
  std::vector<std::pair<double, size_t>> order;
  for (size_t i = 0; i < layers.size(); ++i) {
    const css::Matrix m = spaceOf(layers[i].placed, total).total;
    const Rect r = layers[i].placed.rect();
    const double x = static_cast<double>(r.x + r.w / 2), y = static_cast<double>(r.y + r.h / 2);
    const double w = m.m[3] * x + m.m[7] * y + m.m[15];
    const double depth = (m.m[2] * x + m.m[6] * y + m.m[14]) / (std::abs(w) > 1e-9 ? w : 1);
    order.emplace_back(std::isfinite(depth) ? std::round(depth * 1000) : 0, i);  // not by rounding errors
  }
  std::stable_sort(order.begin(), order.end(), [](const auto& a, const auto& b) { return a.first < b.first; });
  std::vector<Layer> sorted;
  for (const auto& [depth, i] : order) sorted.push_back(std::move(layers[i]));
  layers = std::move(sorted);
}

}  // namespace twb::layout
