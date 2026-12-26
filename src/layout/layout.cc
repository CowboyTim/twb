#include "layout/layout.h"

#include <cmath>
#include <functional>
#include <map>
#include <unordered_map>
#include <unordered_set>

#include "css/mix.h"
#include "css/properties.h"
#include "css/terms.h"
#include "dom/forms.h"
#include "layout/control_text.h"
#include "layout/paint_values.h"
#include "layout/placed.h"
#include "layout/svg.h"

namespace twb::layout {

using namespace css;
using gfx::Rect;

static bool hidesOverflow(const ComputedStyle& s) { return s.overflowX != Overflow::Visible || s.overflowY != Overflow::Visible; }

bool Box::clipsContents() const {
  if (isCut) return true;
  if (anonymous || !parent || kind == Kind::Inline || kind == Kind::Text) return false;
  const dom::Element* e = dom::asElement(node);
  if (e && dom::isTextControl(*e)) return true;  // whatever the page says
  // Applies to the page instead, unless that of <html> does.
  if (e && e->isHtml("body") && parent && !parent->parent && !hidesOverflow(*parent->style)) return false;
  return hidesOverflow(*style);
}

bool Box::isScroller() const {
  if (kind != Kind::Block || inside == Inside::TableRow || inside == Inside::TableGroup || isCut || !clipsContents() || (style->overflowX == Overflow::Clip && style->overflowY == Overflow::Clip)) return false;
  const dom::Element* e = dom::asElement(node);
  return e && !dom::isTextControl(*e) && !pseudo;
}

std::optional<float> firstBaseline(const Box& box) {
  if (!box.lines.empty()) return box.lines.front().baseline;
  for (const Box* b : box.blocks) {
    if (const auto y = firstBaseline(*b)) return b->y + *y;
  }
  return std::nullopt;
}

namespace {

// ---- The last steps of layout ----

struct Role {
  bool isContext = false, isLayer = false, holdsFixed = false;
  bool operator==(const Role&) const = default;
};

Role roleOf(const Box& box, const ComputedStyle& s) {
  const bool stands = isGroup(s) || box.hasOwnZIndex() || s.position == Position::Fixed || s.position == Position::Sticky;
  const Box* parent = box.parent;
  while (parent && parent->anonymous) parent = parent->parent;
  // What is in a space with depth has a place of its own there.
  const bool isDeep = parent && (!isInitial(*parent->style, Prop::TransformStyle) || !isInitial(*parent->style, Prop::Perspective));
  Role out;
  out.isContext = stands || isDeep || !isInitial(s, Prop::BackfaceVisibility) || !box.parent;
  out.isLayer = out.isContext || box.isPositioned();
  out.holdsFixed = holdsFixed(s) && box.parent;
  return out;
}

// Has to be done before layout, as it says what positioned boxes are relative to.
void number(Box& box, uint32_t& next, const Box* context) {
  box.order = next++;
  box.context = context;
  if (box.hasOwnStyle() && box.kind != Box::Kind::Inline) {
    const Role role = roleOf(box, *box.style);
    box.isContext = role.isContext;
    box.isLayer = role.isLayer;
    box.holdsFixed = role.holdsFixed;
  }
  for (const auto& child : box.children) number(*child, next, box.isContext ? &box : context);
}

constexpr Rect kEverywhere{-1e6f, -1e6f, 2e6f, 2e6f};

// Also what is empty only in one direction.
void reachTo(Rect& all, const Rect& r) {
  if (r.w <= 0 && r.h <= 0) return;
  const float right = std::max(all.right(), r.right()), bottom = std::max(all.bottom(), r.bottom());
  all.x = std::min(all.x, r.x);
  all.y = std::min(all.y, r.y);
  all.w = right - all.x;
  all.h = bottom - all.y;
}

void include(Rect& all, const Rect& r) {
  if (!r.empty()) reachTo(all, r);
}

Rect grownBy(const Rect& r, float by) { return {r.x - by, r.y - by, r.w + 2 * by, r.h + 2 * by}; }
Rect grown(const Rect& r, float by) { return {r.x - by, r.y - by, r.w + 2 * by, r.h + 2 * by}; }

struct Offset {
  float x = 0, y = 0;
};

Offset relativeOffset(const Box& box, float containerWidth, float containerHeight) {
  if (box.anonymous || box.style->position != Position::Relative) return {};
  const auto& inset = box.style->inset;
  Offset out;
  if (!inset.left.isAuto) {
    out.x = inset.left.resolve(containerWidth);
  } else if (!inset.right.isAuto) {
    out.x = -inset.right.resolve(containerWidth);
  }
  if (!inset.top.isAuto) {
    out.y = inset.top.resolve(containerHeight);
  } else if (!inset.bottom.isAuto) {
    out.y = -inset.bottom.resolve(containerHeight);
  }
  return out;
}

class Finisher {
 public:
  explicit Finisher(FontProvider& fonts) : fonts_(fonts) {}

  // Moves relatively positioned boxes, places list markers, and computes how
  // far contents extend.
  void finish(Box& box) {
    const float width = box.contentWidth();
    const float height = std::max(0.f, box.height - box.verticalEdges());
    if (box.hasMarker) placeMarker(box);
    for (Line& line : box.lines) {
      for (Fragment& f : line.fragments) {
        Offset o;
        // An atomic box's own offset is applied below, with those of blocks.
        const bool isAtomic = f.kind == Fragment::Kind::Atomic;
        for (const Box* b = isAtomic ? f.box->parent : f.box; b && b != &box; b = b->parent) {
          if (b->kind != Box::Kind::Inline) continue;
          const Offset one = relativeOffset(*b, width, height);
          o.x += one.x;
          o.y += one.y;
        }
        f.rect = f.rect.translated(o.x, o.y);
        f.baseline += o.y;
        if (isAtomic) {
          f.box->x += o.x;
          f.box->y += o.y;
        }
      }
    }
    if (box.hasOwnStyle() && !isInitial(*box.style, Prop::TextOverflow) && box.clipsContents()) {
      for (Line& line : box.lines) shorten(box, line, false);
    }
    if (!box.lines.empty() && box.lines.back().hasMore) shorten(box, box.lines.back(), true);
    const Box* const context = box.isContext ? &box : box.context;
    eachPlaced(box, [&](Box& child) {
      const Offset o = relativeOffset(child, width, height);
      child.x += o.x;
      child.y += o.y;
      child.placer = &box;
      if (!child.anonymous && child.style->position == Position::Relative) child.insetArea = {0, 0, width, height};
      finish(child);
      if (child.context != context) {
        Box& holder = const_cast<Box&>(*child.context);  // one of ours
        holder.escaped.push_back(&child);
        holder.ink = kEverywhere;
      }
    });
    measureExtent(box);
  }

  // What contents are seen through, from the border box.
  static Rect viewOf(const Box& box) {
    const auto& w = box.borderWidth;
    return {w.left, w.top, std::max(0.f, box.width - w.left - w.right), std::max(0.f, box.height - w.top - w.bottom)};
  }

  // Moves a box that has its place already.
  static void shift(Box& box, float dx, float dy) {
    box.x += dx;
    box.y += dy;
    box.overflow = box.overflow.translated(dx, dy);
    if (box.escaped.empty()) box.ink = box.ink.translated(dx, dy);
  }

  // How far everything in a box extends, once that is known of those that it placed.
  static void measureExtent(Box& box) {
    const Rect own{0, 0, box.width, box.height};
    Rect extent = own, ink{};
    const auto& w = box.borderWidth;
    const Rect view = viewOf(box);
    box.reach = {0, 0, view.w, std::max(view.h, box.naturalHeight - w.top - w.bottom)};
    const auto scrollsTo = [&](const Rect& r) {
      reachTo(box.reach, r.translated(box.scrollX - view.x, box.scrollY - view.y));
    };
    eachPlaced(box, [&](const Box& child) {
      const bool isFree = isInViewport(child);
      Rect r = child.overflow;
      if (child.isLayer) {
        const Space space = spaceOf({&child, child.x, child.y}, {});
        if (space.isMoved || !space.isShown) r = space.onto.boundsOf(r).value_or(Rect{});
      }
      // Fixed boxes move along with the viewport.
      if (!isFree) reachTo(extent, r);
      if (!isFree) scrollsTo(r.translated(-child.stuckX, -child.stuckY));
      include(ink, isFree ? kEverywhere : child.ink);
    });
    for (const Line& line : box.lines) {
      for (const Fragment& f : line.fragments) {
        if (f.kind == Fragment::Kind::Atomic) continue;
        include(extent, f.rect);
        scrollsTo(f.rect);
        include(ink, grown(f.rect, f.kind == Fragment::Kind::Text ? textReach(*f.box->style) : reach(*f.box->style)));
      }
    }
    if (box.clipsContents()) {
      extent = own;
      ink = {};
    }
    if (box.markerFragment) include(ink, box.markerFragment->rect);
    include(ink, box.hasOwnStyle() ? grown(own, reach(*box.style)) : own);
    if (box.hasOwnStyle() && !isInitial(*box.style, Prop::Filter)) ink = grown(ink, filterReach(box));
    box.overflow = extent.translated(box.x, box.y);
    box.ink = box.escaped.empty() ? ink.translated(box.x, box.y) : kEverywhere;
    if (box.svg && !box.clipsContents() && !box.svg->ink.empty()) {
      include(box.ink, box.svg->ink.translated(box.x + box.contentX(), box.y + box.contentY()));
    }
    if (!box.isLayer || !box.escaped.empty()) return;
    // What transforms make of it.
    const Space space = spaceOf({&box, box.x, box.y}, {});
    if (!space.isMoved && space.isShown) return;
    const Box* parent = box.parent;
    while (parent && parent->anonymous) parent = parent->parent;
    const bool isDeep = parent && keepsDepth(*parent->style);
    box.ink = isDeep ? kEverywhere : space.onto.boundsOf(box.ink).value_or(kEverywhere);
  }

  // Cuts off what does not fit on the line, and shows that with dots. Or adds
  // them in any case, as something follows that is not shown.
  void shorten(const Box& box, Line& line, bool always) {
    const float left = box.contentX(), right = left + box.contentWidth();
    const auto isText = [](const Fragment& f) { return f.kind == Fragment::Kind::Text && f.font; };
    float begin = right, end = left;
    for (const Fragment& f : line.fragments) {
      if (f.kind == Fragment::Kind::InlineBox) continue;
      begin = std::min(begin, f.rect.x);
      end = std::max(end, f.rect.right());
    }
    const bool rtl = box.style->direction == Direction::Rtl;
    if (!always && (rtl ? begin >= left - 0.01f : end <= right + 0.01f)) return;
    const Terms& how = termsOf(*box.style, Prop::TextOverflow);
    const Term& mark = how.back();
    if (!always && mark.isWord("clip")) return;
    const ComputedStyle& s = *box.style;
    const gfx::Font* font = fonts_.fontFor(s, U'\u2026');
    if (!font) return;
    Fragment dots;
    dots.box = const_cast<Box*>(&box);
    dots.font = font;
    dots.shaped = font->shape(mark.is(Term::Kind::String) ? mark.text : "\u2026", s.fontSize);
    const float room = dots.shaped.width;
    const float low = rtl ? left + room : left - 1e6f, high = rtl ? right + 1e6f : right - room;
    float at = rtl ? right : left;
    std::vector<Fragment> kept;
    bool isFirst = true;
    for (Fragment& f : line.fragments) {
      if (f.kind == Fragment::Kind::InlineBox) {
        const float x = std::max(f.rect.x, low), r = std::min(f.rect.right(), high);
        f.rect = {x, f.rect.y, std::max(0.f, r - x), f.rect.h};
      } else if (f.rect.x < low - 0.01f || f.rect.right() > high + 0.01f) {
        // The first thing on a line is cut off, but does not go away.
        if (!isText(f)) {
          if (!isFirst) continue;
        } else {
          std::erase_if(f.shaped.glyphs, [&](const gfx::ShapedGlyph& g) {
            const float x = f.rect.x + g.x;
            return rtl ? x < low - 0.01f : x + g.advance > high + 0.01f;
          });
          if (f.shaped.glyphs.empty()) continue;
          float x = f.rect.right(), r = f.rect.x;
          for (const gfx::ShapedGlyph& g : f.shaped.glyphs) {
            x = std::min(x, f.rect.x + g.x);
            r = std::max(r, f.rect.x + g.x + g.advance);
          }
          if (rtl) {
            for (gfx::ShapedGlyph& g : f.shaped.glyphs) g.x -= x - f.rect.x;
            f.rect.x = x;
          }
          f.rect.w = r - x;
        }
      }
      if (f.kind != Fragment::Kind::InlineBox) {
        at = rtl ? std::min(at, f.rect.x) : std::max(at, f.rect.right());
        isFirst = false;
      }
      kept.push_back(std::move(f));
    }
    dots.baseline = line.baseline;
    dots.rect = {rtl ? at - room : at, line.baseline - font->ascent(s.fontSize), room, font->ascent(s.fontSize) + font->descent(s.fontSize)};
    kept.push_back(std::move(dots));
    line.fragments = std::move(kept);
  }

 private:
  static float filterReach(const Box& b) {
    float out = 0;
    for (const gfx::Filter& f : b.svgFilters.empty() ? filtersOf(*b.style, Prop::Filter, 1) : b.svgFilters) out += 3 * f.sigma + std::max(std::abs(f.dx), std::abs(f.dy));
    return out;
  }
  static float shadowReach(const ComputedStyle& s, Prop prop) {
    float out = 0;
    for (const Shadow& one : shadowsOf(s, prop)) {
      if (!one.isInside) out = std::max(out, std::max(std::abs(one.x), std::abs(one.y)) + 1.5f * one.blur + one.spread);
    }
    return out;
  }
  // How far decorations stick out of the border box.
  static float reach(const ComputedStyle& s) {
    float out = shadowReach(s, Prop::BoxShadow);
    if (!isInitial(s, Prop::OutlineStyle)) {
      out = std::max(out, std::max(2.f, termsOf(s, Prop::OutlineWidth)[0].toLength().px) + termsOf(s, Prop::OutlineOffset)[0].toLength().px);
    }
    if (!isInitial(s, Prop::BorderImageOutset)) {
      const auto& b = s.border;
      const float widest = std::max({b.top.width, b.right.width, b.bottom.width, b.left.width});
      for (const Term& t : termsOf(s, Prop::BorderImageOutset)) out = std::max(out, t.is(Term::Kind::Number) ? finite(t.number) * widest : t.toLength().px);
    }
    return out;
  }
  static float textReach(const ComputedStyle& s) { return shadowReach(s, Prop::TextShadow); }

  void placeMarker(Box& box) {
    const ComputedStyle& s = *box.style;
    const gfx::Font* font = fonts_.fontFor(s, U'0');
    if (!font) return;
    auto f = std::make_unique<Fragment>();
    f->box = &box;
    f->baseline = firstBaseline(box).value_or(box.contentY() + font->ascent(s.fontSize));
    const bool rtl = s.direction == Direction::Rtl;
    float gap = s.fontSize * 0.5f;
    if (!box.markerImage.empty()) {
      f->rect = {0, f->baseline - box.markerHeight, box.markerWidth, box.markerHeight};
    } else if (box.marker.empty()) {
      const float size = std::max(4.f, s.fontSize * 0.36f);
      f->rect = {0, f->baseline - font->xHeight(s.fontSize) / 2 - size / 2, size, size};
    } else {
      f->font = font;
      f->shaped = font->shape(box.marker, s.fontSize);
      f->rect = {0, f->baseline - font->ascent(s.fontSize), f->shaped.width,
                 font->ascent(s.fontSize) + font->descent(s.fontSize)};
      gap = s.fontSize * 0.3f;
    }
    f->rect.x = rtl ? box.width - box.padding.right - box.borderWidth.right + gap
                    : box.contentX() - gap - f->rect.w;
    box.markerFragment = std::move(f);
  }

  FontProvider& fonts_;
};

// The box whose background is that of the whole page: <html>, or else <body>.
const Box* findCanvasBox(const Box& root) {
  const auto hasBackground = [](const Box& b) {
    return b.style->backgroundColor.a != 0 || !css::isInitial(*b.style, css::Prop::BackgroundImage);
  };
  if (hasBackground(root)) return &root;
  for (const auto& child : root.children) {
    const dom::Element* e = dom::asElement(child->node);
    if (!child->anonymous && e && e->isHtml("body")) return hasBackground(*child) ? child.get() : nullptr;
  }
  return nullptr;
}

// ---- Hit testing ----

class HitTester {
 public:
  // `passed` are boxes to look through.
  HitTester(float x, float y, float scrollX, float scrollY, const std::unordered_set<const Box*>* passed = nullptr, SvgHit* svg = nullptr)
      : x_(x), y_(y), scrollX_(scrollX), scrollY_(scrollY), passed_(passed), svg_(svg) {}

  // `total` is what transforms do to the box; see Space.
  const Box* hitBox(const Placed& box, const Matrix& total = {}) const {
    std::vector<Layer> layers;
    if (box.box->isContext) layers = layersIn(box, scrollX_, scrollY_);
    if (!layers.empty() && keepsDepth(*box.box->style)) sortByDepth(layers, total);
    auto layer = layers.rbegin();
    for (; layer != layers.rend() && layer->z >= 0; ++layer) {
      if (const Box* b = hitLayer(*layer, total)) return b;
    }
    if (!isInShape(box)) return nullptr;
    if (isInside(box.clip())) {
      if (const Box* b = hitContents(box)) return b;
      if (const Box* b = hitFloats(box)) return b;
      if (const Box* b = hitBlocks(box)) return b;
    }
    for (; layer != layers.rend(); ++layer) {
      if (const Box* b = hitLayer(*layer, total)) return b;
    }
    return hitSelf(box);
  }

 private:
  bool isInside(const Rect& r) const { return x_ >= r.x && x_ < r.right() && y_ >= r.y && y_ < r.bottom(); }
  bool isInside(const std::optional<Clip>& c) const { return !c || c->contains(x_, y_); }
  bool isShown(const Box& b) const {
    if (passed_ && passed_->contains(&b)) return false;
    return b.style->visibility == Visibility::Visible && !isWord(*b.style, Prop::PointerEvents, "none");
  }
  bool isInShape(const Placed& box) const {
    const Box& b = *box.box;
    if (!b.isLayer) return true;
    if (b.clipPicture) return hitSvg(*b.clipPicture, x_ - box.x, y_ - box.y).element != nullptr;
    const auto shape = clipShapeOf(*b.style, box.rect(), b.borderWidth, b.padding, b.margin);
    return !shape || Clip{shape->rect, shape->corners}.contains(x_, y_);
  }

  const Box* hitSelf(const Placed& box) const {
    if (const Box& b = *box.box; b.svg && !(passed_ && passed_->contains(&b)) && (!b.clipsContents() || isInside(box.rect()))) {
      const SvgHit hit = hitSvg(*b.svg, x_ - box.x - b.contentX(), y_ - box.y - b.contentY());
      if (hit.element) {
        if (svg_) *svg_ = hit;
        return &b;
      }
    }
    if (!isInside(box.rect()) || !isShown(*box.box)) return nullptr;
    if (box.box->hasOwnStyle() && !Clip{box.rect(), cornersOf(*box.box->style, box.box->width, box.box->height)}.contains(x_, y_)) return nullptr;
    return box.box;
  }

  const Box* hitLayer(const Layer& layer, const Matrix& around) const {
    if (!layer.clips.contains(x_, y_)) return nullptr;
    const Space space = spaceOf(layer.placed, around);
    if (!space.isShown) return nullptr;
    if (!space.isMoved) return hitBox(layer.placed, space.total);
    const auto back = space.onto.inverse();
    float x, y;
    if (!back || !back->map(x_, y_, x, y)) return nullptr;
    return HitTester(x, y, scrollX_, scrollY_, passed_, svg_).hitBox(layer.placed, space.total);
  }

  // The result of hit(child) for the last block that has one.
  template <typename Hit>
  const Box* lastBlock(const Placed& box, Hit hit) const {
    for (auto it = box.box->blocks.rbegin(); it != box.box->blocks.rend(); ++it) {
      const Placed child = box.child(**it);
      if ((*it)->isLayer || !isInside(child.box->overflow.translated(child.x - child.box->x, child.y - child.box->y))) continue;
      if (const Box* b = hit(child)) return b;
    }
    return nullptr;
  }

  const Box* hitBlocks(const Placed& box) const {
    return lastBlock(box, [&](const Placed& child) {
      const Box* b = isInside(child.clip()) ? hitBlocks(child) : nullptr;
      return b ? b : hitSelf(child);
    });
  }

  const Box* hitFloats(const Placed& box) const {
    const Box* inner = lastBlock(box, [&](const Placed& child) {
      return isInside(child.clip()) ? hitFloats(child) : nullptr;
    });
    if (inner) return inner;
    for (auto f = box.box->floats.rbegin(); f != box.box->floats.rend(); ++f) {
      if ((*f)->isLayer) continue;
      if (const Box* b = hitBox(box.child(**f))) return b;
    }
    return nullptr;
  }

  const Box* hitContents(const Placed& box) const {
    const Box* inner = lastBlock(box, [&](const Placed& child) {
      return isInside(child.clip()) ? hitContents(child) : nullptr;
    });
    if (inner) return inner;
    const auto& lines = box.box->lines;
    for (auto line = lines.rbegin(); line != lines.rend(); ++line) {
      for (auto f = line->fragments.rbegin(); f != line->fragments.rend(); ++f) {
        if (f->kind == Fragment::Kind::Atomic) {
          if (f->box->isLayer) continue;
          if (const Box* b = hitBox(box.child(*f->box))) return b;
        } else if (isInside(f->rect.translated(box.x, box.y)) && isShown(*f->box)) {
          return f->box;
        }
      }
    }
    return nullptr;
  }

  const float x_, y_, scrollX_, scrollY_;
  const std::unordered_set<const Box*>* const passed_;
  SvgHit* const svg_;  // what is hit in there
};

// ---- Finding elements ----

using Index = std::unordered_map<const dom::Node*, Layout::Found>;

// What transforms do to the boxes that are being looked at.
struct Seen {
  bool isFixed = false;
  const gfx::Transform* transform = nullptr;
  Matrix total;
};

Rect mapped(const Rect& r, const gfx::Transform* t) { return t ? t->boundsOf(r).value_or(r) : r; }

void addFound(Index& all, const dom::Node* node, const Rect& area, const Placed& p, const Seen& seen) {
  const Rect r = mapped(area, seen.transform);
  const auto [it, isNew] = all.try_emplace(node, Layout::Found{r, area, p.box, p.x, p.y, seen.isFixed, seen.transform});
  if (isNew) return;
  const auto extend = [](Rect& whole, const Rect& by) {
    const float right = std::max(whole.right(), by.right()), bottom = std::max(whole.bottom(), by.bottom());
    whole.x = std::min(whole.x, by.x);
    whole.y = std::min(whole.y, by.y);
    whole.w = right - whole.x;
    whole.h = bottom - whole.y;
  };
  extend(it->second.rect, r);
  extend(it->second.area, area);
}

void collectFound(const Placed& p, Seen seen, Index& all, std::deque<gfx::Transform>& transforms) {
  const Box& box = *p.box;
  seen.isFixed |= isInViewport(box);
  if (box.isLayer) {
    const Space space = spaceOf(p, seen.total);
    seen.total = space.total;
    if (space.isMoved) {
      transforms.push_back(seen.transform ? *seen.transform * space.onto : space.onto);
      seen.transform = &transforms.back();
    }
  }
  if (!box.anonymous) addFound(all, box.node, p.rect(), p, seen);
  if (box.svg) {
    for (const SvgPlace& s : placesInSvg(*box.svg)) addFound(all, s.element, s.seen.translated(p.x + box.contentX(), p.y + box.contentY()), p, seen);
  }
  for (const Line& line : box.lines) {
    for (const Fragment& f : line.fragments) {
      const Rect r = f.rect.translated(p.x, p.y);
      // Those with contents of their own come below, with their transforms.
      const Box* const from = f.kind == Fragment::Kind::Atomic && f.box ? f.box->parent : f.box;
      for (const Box* b = from; b && b != &box; b = b->parent) addFound(all, b->node, r, {b, r.x, r.y}, seen);
    }
  }
  eachPlaced(box, [&](const Box& child) { collectFound(p.child(child), seen, all, transforms); });
}

// How far the lines of a control reach, from its content box.
std::pair<float, float> textSize(const Box& box) {
  float right = 0, bottom = 0;
  for (const Line& line : box.lines) {
    for (const Fragment& f : line.fragments) right = std::max(right, f.rect.right());
    bottom = std::max(bottom, line.top + line.height);
  }
  return {right + box.scrollX - box.contentX(), bottom + box.scrollY - box.contentY()};
}

}  // namespace

Layout::Layout() = default;
Layout::~Layout() = default;

namespace {

// The pictures that say how much of the box is shown.
bool hasShape(const ComputedStyle& s) {
  if (!s.terms) return false;
  const auto isMadeOfSvg = [&](Prop p) {
    const Terms& all = termsOf(s, p);
    return std::any_of(all.begin(), all.end(), [](const Term& t) {
      return t.is(Term::Kind::Url) ? t.text.find('#') != std::string::npos : t.is(Term::Kind::Function) && (t.text == "polygon" || t.text == "path");
    });
  };
  return isMadeOfSvg(Prop::ClipPath) || isMadeOfSvg(Prop::MaskImage) || isMadeOfSvg(Prop::Filter);
}

void drawShapes(Box& box, const SvgSources& sources) {
  box.clipPicture = box.maskPicture = nullptr;
  box.svgFilters.clear();
  const dom::Node* node = box.node;
  if (node && !dom::asElement(node)) node = node->flatParent();
  if (!node || !box.hasOwnStyle() || !hasShape(*box.style)) return;
  const dom::Element& e = *dom::asElement(node);
  const Rect border{0, 0, box.width, box.height};
  box.clipPicture = clipPictureOf(e, *box.style, border, clipBoxOf(*box.style, border, box.borderWidth, box.padding, box.margin), sources);
  box.maskPicture = maskPictureOf(e, *box.style, border, sources);
  box.svgFilters = filtersFromSvg(e, *box.style, border, sources);
}

void drawSvg(Box& box, const SvgSources& sources) {
  box.svg = buildSvg(*dom::asElement(box.node), *box.style, box.contentWidth(), std::max(0.f, box.height - box.verticalEdges()), sources);
}

}  // namespace

std::unique_ptr<Layout> Layout::create(const dom::Document& document, const StyleEngine& styles,
                                       const Viewport& viewport, FontProvider& fonts,
                                       ImageProvider& images, const Overlay& overlay, float scrollY) {
  std::unique_ptr<Layout> out(new Layout);
  out->viewport_ = viewport;
  out->width_ = viewport.width;
  out->height_ = viewport.height;
  out->root_ = buildBoxes(document, styles, images);
  if (!out->root_) return out;
  Box& root = *out->root_;
  uint32_t next = 0;
  number(root, next, nullptr);
  BlockLayout(viewport, fonts, images).layoutRoot(root);
  out->findPictures(root);
  const SvgSources sources{styles, fonts, images, viewport};
  for (Box* const box : out->pictures_) drawSvg(*box, sources);
  for (Box* const box : out->shaped_) drawShapes(*box, sources);
  Finisher(fonts).finish(root);
  out->finish();
  out->findSticky(root);
  out->pageX_ = out->pageY_ = std::numeric_limits<float>::quiet_NaN();  // not known yet
  out->addOverlay(overlay, scrollY, fonts, images);
  return out;
}

void Layout::finish() {
  const Box& root = *root_;
  canvasBox_ = findCanvasBox(root);
  width_ = std::max(viewport_.width, std::ceil(root.overflow.right()));
  height_ = std::max(viewport_.height, std::ceil(std::max(root.overflow.bottom(), root.y + root.height + root.margin.bottom)));
}

void Layout::findPictures(Box& box) {
  const dom::Element* const e = box.kind == Box::Kind::Replaced ? dom::asElement(box.node) : nullptr;
  if (e && e->ns() == dom::Namespace::Svg) pictures_.push_back(&box);
  if (box.kind != Box::Kind::Inline && box.hasOwnStyle() && hasShape(*box.style)) shaped_.push_back(&box);
  for (const auto& child : box.children) findPictures(*child);
}

bool Layout::restyle(std::span<const Restyle> changes, const StyleOf& styleOf, const StyleEngine& styles, FontProvider& fonts, ImageProvider& images) {
  if (!root_ || overlay_) return false;
  std::unordered_multimap<const dom::Node*, const Restyle*> wanted;
  std::unordered_set<const dom::Node*> pictures;  // that look different
  bool hasSharedPart = false;                     // of a picture that others may show
  for (const Restyle& r : changes) {
    if (r.element->ns() == dom::Namespace::Svg) {
      const dom::Element* outer = r.element;
      while (outer->parentElement() && outer->parentElement()->ns() == dom::Namespace::Svg) outer = outer->parentElement();
      if (outer != r.element) {
        const bool isShown = std::any_of(pictures_.begin(), pictures_.end(), [&](const Box* b) { return b->node == outer; });
        pictures.insert(outer);
        hasSharedPart |= !isShown;
        continue;
      }
    }
    if (!std::all_of(r.props.begin(), r.props.end(), isPaintOnly)) return false;
    wanted.emplace(r.element, &r);
  }
  // First only find out, so that nothing is left half done.
  std::vector<std::pair<Box*, std::shared_ptr<const ComputedStyle>>> found;
  std::vector<Box*> pending{root_.get()};
  while (!pending.empty()) {
    Box& box = *pending.back();
    pending.pop_back();
    for (const auto& child : box.children) pending.push_back(child.get());
    if (!box.hasOwnStyle()) continue;
    const auto [begin, end] = wanted.equal_range(box.node);
    std::shared_ptr<ComputedStyle> style;
    for (auto it = begin; it != end; ++it) {
      const Restyle& r = *it->second;
      if (r.pseudo != box.pseudo) continue;
      const Box* around = box.parent;
      while (around && !around->hasOwnStyle()) around = around->parent;
      // Something without a box may be in between.
      const dom::Node* const parent = r.pseudo ? r.element : r.element->flatParent();
      if ((around ? around->node : nullptr) != parent || box.sharedBorder) return false;
      const auto now = styleOf(r, around ? around->style.get() : nullptr);
      if (!now) return false;
      if (!style) style = std::make_shared<ComputedStyle>(*box.style);
      for (const Prop p : r.props) copyProperty(p, *now, *style);
    }
    if (!style) continue;
    if (box.kind != Box::Kind::Inline && roleOf(box, *style) != Role{box.isContext, box.isLayer, box.holdsFixed}) return false;
    found.emplace_back(&box, std::move(style));
  }
  // From the innermost outwards; what is around a box comes before it.
  std::map<uint32_t, Box*, std::greater<>> stale;
  const SvgSources sources{styles, fonts, images, viewport_};
  for (auto& [box, style] : found) {
    box->style = std::move(style);
    if (box->svg) pictures.insert(box->node);
    if (box->kind != Box::Kind::Inline && hasShape(*box->style) && std::find(shaped_.begin(), shaped_.end(), box) == shaped_.end()) shaped_.push_back(box);
    while (box->kind == Box::Kind::Inline && box->parent) box = box->parent;
    while (box->anonymous && !box->placer && box->parent) box = box->parent;
    stale.emplace(box->order, box);
  }
  for (Box* const box : pictures_) {
    if (!hasSharedPart && !pictures.contains(box->node)) continue;
    drawSvg(*box, sources);
    stale.emplace(box->order, box);
  }
  for (Box* const box : shaped_) drawShapes(*box, sources);
  measureAgain(std::move(stale));
  return true;
}

void Layout::measureAgain(std::map<uint32_t, Box*, std::greater<>> stale) {
  while (!stale.empty()) {
    Box& box = *stale.begin()->second;
    stale.erase(stale.begin());
    Finisher::measureExtent(box);
    if (box.placer) stale.emplace(box.placer->order, const_cast<Box*>(box.placer));  // one of ours
  }
  forgetPlaces();
  finish();
}

void Layout::forgetPlaces() {
  found_.clear();
  inPictures_.clear();
  textsOf_.clear();
  texts_.clear();
  transforms_.clear();
  isIndexed_ = isTextIndexed_ = false;
}

// ---- Scrolling ----

namespace {

// The block that this box, which may be part of a line, is in.
Box* blockOf(const Box* box) {
  while (box && box->kind == Box::Kind::Inline && box->parent) box = box->parent;
  return const_cast<Box*>(box);  // one of ours
}

// The first scroller that moves it along, or null for the page.
const Box* scrollerAround(const Box& box) {
  const Box* b = box.placer;
  while (b && !b->isScroller()) b = b->placer;
  return b && b->parent ? b : nullptr;
}

}  // namespace

Layout::Overlap Layout::overlapOf(const dom::Element& target, const std::optional<Rect>& shape, const dom::Element* root, const Rect& viewport, float scrollX, float scrollY,
                                  const Margins& margin, const Margins& ofScrollers) const {
  Overlap out;
  const dom::Element* holder = &target;
  while (shape && holder && !find(*holder)) holder = holder->parentElement();
  const Found* const f = holder ? find(*holder) : nullptr;
  const Found* const outer = root ? find(*root) : nullptr;
  const auto onScreen = [&](const Found& of) { return of.isFixed ? of.rect : of.rect.translated(-scrollX, -scrollY); };
  const auto larger = [](const Rect& r, const Margins& m) {
    const float top = m[0].resolve(r.h), right = m[1].resolve(r.w), bottom = m[2].resolve(r.h), left = m[3].resolve(r.w);
    return Rect{r.x - left, r.y - top, std::max(0.f, r.w + left + right), std::max(0.f, r.h + top + bottom)};
  };
  const auto inside = [&](const Box& b, const Found& of) {
    const Rect r = onScreen(of);
    const auto& w = b.borderWidth;
    return Rect{r.x + w.left, r.y + w.top, std::max(0.f, r.w - w.left - w.right), std::max(0.f, r.h - w.top - w.bottom)};
  };
  const Box* const rootBox = outer ? blockOf(outer->box) : nullptr;
  const bool isPage = !root || (rootBox && !rootBox->parent);
  if (isPage) {
    out.root = larger(viewport, margin);  // it scrolls, too: see below
  } else if (outer) {
    out.root = larger(rootBox->clipsContents() ? inside(*rootBox, *outer) : onScreen(*outer), margin);
  }
  if (!f) return {};
  out.target = out.seen = shape ? *shape : onScreen(*f);
  if (root && (!outer || (f == outer && !shape))) return out;
  // Edges that only touch count, too.
  const auto cut = [&](const Rect& by) {
    const float left = std::max(out.seen.x, by.x), top = std::max(out.seen.y, by.y);
    const float right = std::min(out.seen.right(), by.right()), bottom = std::min(out.seen.bottom(), by.bottom());
    if (right < left || bottom < top) return false;
    out.seen = {left, top, right - left, bottom - top};
    return true;
  };
  const Box* b = shape ? f->box : f->box->kind == Box::Kind::Inline ? blockOf(f->box) : f->box->placer;
  if (shape && f->box->style->overflowX != Overflow::Visible) {
    const Rect r = onScreen(*f);
    if (!cut({r.x + f->box->contentX(), r.y + f->box->contentY(), f->box->contentWidth(), std::max(0.f, r.h - f->box->verticalEdges())})) return out;
  }
  for (; b && b != rootBox; b = b->placer) {
    const dom::Element* const e = dom::asElement(b->node);
    if (!b->parent || !b->clipsContents() || !e) continue;
    const Found* const at = find(*e);
    if (!at || at->box != b) continue;
    const Rect area = inside(*b, *at);
    if (!cut(b->isScroller() ? larger(area, ofScrollers) : area)) return out;
  }
  if (!isPage && b != rootBox) return out;  // it is not around it
  out.isIntersecting = cut(isPage ? larger(out.root, ofScrollers) : out.root);
  return out;
}

std::vector<const dom::Element*> Layout::scrollersAround(const dom::Element& element) const {
  std::vector<const dom::Element*> out;
  const Found* f = find(element);
  for (const Box* b = f ? blockOf(f->box) : nullptr; b && b->parent; b = b->placer) {
    if (b->isScroller()) out.push_back(dom::asElement(b->node));
  }
  return out;
}

Box* Layout::scrollerOf(const dom::Element& element) const {
  const Found* f = find(element);
  if (!f) return nullptr;
  Box* b = blockOf(f->box);
  return b->node == &element && b->isScroller() ? b : nullptr;
}

std::optional<Layout::Scroll> Layout::scrollOf(const dom::Element& element) const {
  const Box* b = scrollerOf(element);
  if (!b) return std::nullopt;
  const Rect view = Finisher::viewOf(*b);
  Scroll out{b->scrollX, b->scrollY};
  // What sticks out at the start can only be seen if that is where lines end.
  if (b->style->direction == Direction::Rtl) {
    out.minX = std::min(0.f, b->reach.x);
  } else {
    out.maxX = std::max(0.f, b->reach.right() - view.w);
  }
  out.maxY = std::max(0.f, b->reach.bottom() - view.h);
  if (b->style->overflowX == Overflow::Clip) out.minX = out.maxX = 0;
  if (b->style->overflowY == Overflow::Clip) out.maxY = 0;
  const auto isForUsers = [](Overflow o) { return o == Overflow::Auto || o == Overflow::Scroll; };
  out.isForUsersX = isForUsers(b->style->overflowX);
  out.isForUsersY = isForUsers(b->style->overflowY);
  out.staysX = !isInitial(*b->style, Prop::OverscrollBehaviorX);
  out.staysY = !isInitial(*b->style, Prop::OverscrollBehaviorY);
  return out;
}

bool Layout::scrollTo(const dom::Element& element, float x, float y) {
  const auto s = scrollOf(element);
  if (!s) return false;
  Box& b = *scrollerOf(element);
  x = std::clamp(x, s->minX, s->maxX);
  y = std::clamp(y, 0.f, s->maxY);
  const float dx = b.scrollX - x, dy = b.scrollY - y;
  if (dx == 0 && dy == 0) return false;
  b.scrollX = x;
  b.scrollY = y;
  for (Line& line : b.lines) {
    line.top += dy;
    line.baseline += dy;
    line.startX += dx;
    for (Fragment& f : line.fragments) {
      f.rect = f.rect.translated(dx, dy);
      f.baseline += dy;
    }
  }
  if (b.markerFragment) b.markerFragment->rect = b.markerFragment->rect.translated(dx, dy);
  eachPlaced(b, [&](Box& child) { Finisher::shift(child, dx, dy); });
  forgetPlaces();
  stick(&b, false);
  return true;
}

void Layout::scrollPage(float x, float y) {
  if (pageX_ == x && pageY_ == y) return;
  const bool isFirst = std::isnan(pageX_);
  pageX_ = x;
  pageY_ = y;
  stick(nullptr, isFirst);
}

void Layout::findSticky(Box& box) {
  if (box.hasOwnStyle() && box.placer && box.style->position == Position::Sticky) sticky_.push_back(&box);
  for (const auto& child : box.children) findSticky(*child);
}

// Those around others come first.
void Layout::stick(const Box* moved, bool isAll) {
  std::map<uint32_t, Box*, std::greater<>> stale;
  for (Box* const box : sticky_) {
    const Box* const scroller = scrollerAround(*box);
    if (scroller != moved && !isAll) continue;
    // Both in the coordinates of the scroller's border box, or of the page.
    const auto placeOf = [&](const Box& b) {
      Rect r{0, 0, b.width, b.height};
      for (const Box* p = &b; p && p != scroller; p = p->placer) r = r.translated(p->x, p->y);
      return r;
    };
    const Rect view = scroller ? Finisher::viewOf(*scroller) : Rect{pageX_, pageY_, viewport_.width, viewport_.height};
    // A header cell stays within its table.
    const Box* around = box->placer;
    while (around != scroller && around->placer && (around->anonymous || around->inside == Box::Inside::TableRow || around->inside == Box::Inside::TableGroup)) around = around->placer;
    Rect room;
    if (around == scroller && scroller) {
      room = scroller->reach.translated(view.x - scroller->scrollX, view.y - scroller->scrollY);
    } else {
      room = placeOf(*around);
      room = {room.x + around->contentX(), room.y + around->contentY(), around->contentWidth(), std::max(0.f, around->height - around->verticalEdges())};
    }
    const Rect r = placeOf(*box).translated(-box->stuckX, -box->stuckY);
    const auto& inset = box->style->inset;
    const auto& m = box->margin;
    box->insetArea = {0, 0, view.w, view.h};
    // How far to go so that it is seen, but not further than there is room.
    const auto along = [](const Length& start, const Length& end, float size, float viewStart, float viewSize, float at, float roomBefore, float roomAfter) {
      float out = 0;
      if (!end.isAuto) out = std::max(std::min(0.f, viewStart + viewSize - end.resolve(viewSize) - size - at), -std::max(0.f, roomBefore));
      if (!start.isAuto) {
        const float to = viewStart + start.resolve(viewSize) - at;
        if (to > out) out = std::min(to, std::max(0.f, roomAfter));
      }
      return out;
    };
    const float x = along(inset.left, inset.right, r.w, view.x, view.w, r.x, r.x - m.left - room.x, room.right() - r.right() - m.right);
    const float y = along(inset.top, inset.bottom, r.h, view.y, view.h, r.y, r.y - m.top - room.y, room.bottom() - r.bottom() - m.bottom);
    const float dx = x - std::exchange(box->stuckX, x), dy = y - std::exchange(box->stuckY, y);
    if (dx == 0 && dy == 0) continue;
    Finisher::shift(*box, dx, dy);
    if (box->placer) stale.emplace(box->placer->order, const_cast<Box*>(box->placer));
  }
  if (!stale.empty()) measureAgain(std::move(stale));
}

std::pair<bool, bool> Layout::pageScrolls() const {
  if (!root_) return {true, true};
  const ComputedStyle* s = root_->style.get();
  if (!hidesOverflow(*s)) {
    for (const auto& child : root_->children) {
      const dom::Element* e = child->anonymous ? nullptr : dom::asElement(child->node);
      if (e && e->isHtml("body")) s = child->style.get();
    }
  }
  const auto isOpen = [](Overflow o) { return o != Overflow::Hidden && o != Overflow::Clip; };
  return {isOpen(s->overflowX), isOpen(s->overflowY)};
}

std::optional<Rect> Layout::pageThumb(float scrollY) const {
  const float size = viewport_.height;
  if (!root_ || height_ <= size + 0.5f || size < 40 || !pageScrolls().second || isWord(*root_->style, Prop::ScrollbarWidth, "none")) return std::nullopt;
  const float length = std::max(24.f, size * size / height_), travel = size - length - 4;
  return Rect{viewport_.width - 9, 2 + travel * std::clamp(scrollY / (height_ - size), 0.f, 1.f), 7, length};
}

std::optional<Rect> Layout::thumbOf(const Box& b, bool isVertical) {
  if (!b.isScroller() || !b.parent || isWord(*b.style, Prop::ScrollbarWidth, "none")) return std::nullopt;
  const Overflow o = isVertical ? b.style->overflowY : b.style->overflowX;
  if (o != Overflow::Auto && o != Overflow::Scroll) return std::nullopt;
  const Rect view = Finisher::viewOf(b);
  const float size = isVertical ? view.h : view.w, whole = isVertical ? b.reach.h : b.reach.w;
  if (whole <= size + 0.5f || size < 24) return std::nullopt;
  const float length = std::max(20.f, size * size / whole), travel = size - length - 4;
  const float at = isVertical ? (b.scrollY - b.reach.y) / (whole - size) : (b.scrollX - b.reach.x) / (whole - size);
  const float start = 2 + travel * std::clamp(at, 0.f, 1.f);
  return isVertical ? Rect{view.right() - 9, view.y + start, 7, length} : Rect{view.x + start, view.bottom() - 9, length, 7};
}

std::optional<Layout::Thumb> Layout::thumbAt(float x, float y, float scrollX, float scrollY) const {
  const Hit hit = nodeAt(x, y, scrollX, scrollY);
  const dom::Node* n = hit.node;
  if (n && !dom::asElement(n)) n = n->flatParent();
  if (!n) return std::nullopt;
  for (const dom::Element* e : scrollersAround(*dom::asElement(n))) {
    const Found* f = find(*e);
    if (!f || f->transform) continue;
    const float left = f->x + (f->isFixed ? scrollX : 0), top = f->y + (f->isFixed ? scrollY : 0);
    for (const bool isVertical : {true, false}) {
      const auto r = thumbOf(*f->box, isVertical);
      if (!r || !Clip{grownBy(r->translated(left, top), 2), {}}.contains(x, y)) continue;
      const Rect view = Finisher::viewOf(*f->box);
      const float size = isVertical ? view.h : view.w, whole = isVertical ? f->box->reach.h : f->box->reach.w;
      const float travel = size - (isVertical ? r->h : r->w) - 4;
      return Thumb{e, isVertical, travel > 0 ? (whole - size) / travel : 0};
    }
  }
  return std::nullopt;
}

Layout::Hit Layout::nodeAt(float x, float y, float scrollX, float scrollY) const {
  if (!root_) return {};
  if (overlay_) {
    const Rect r = *overlayRect();
    if (x >= r.x && x < r.right() && y >= r.y && y < r.bottom()) {
      const Box* b = HitTester(x, y, scrollX, scrollY).hitBox({overlay_.get(), overlay_->x, overlay_->y});
      return {b ? b->node : overlay_->node, Cursor::Default};
    }
  }
  SvgHit svg;
  const Box* b = HitTester(x, y, scrollX, scrollY, nullptr, &svg).hitBox({root_.get(), root_->x, root_->y});
  if (b && svg.element) return {svg.element, svg.cursor};
  if (!b) b = root_.get();
  return {b->node, b->style->cursor};
}

std::vector<const dom::Node*> Layout::nodesAt(float x, float y, float scrollX, float scrollY) const {
  constexpr size_t kMax = 500;
  std::vector<const dom::Node*> out;
  std::unordered_set<const Box*> passed;
  while (root_ && passed.size() < kMax) {
    SvgHit svg;
    const Box* b = HitTester(x, y, scrollX, scrollY, &passed, &svg).hitBox({root_.get(), root_->x, root_->y});
    if (!b) break;
    passed.insert(b);
    if (svg.element) out.push_back(svg.element);
    if (b->node) out.push_back(b->node);
  }
  return out;
}

std::pair<float, float> Layout::stuckBy(const dom::Element& element) const {
  std::pair<float, float> out;
  const Found* f = find(element);
  for (const Box* b = f ? blockOf(f->box) : nullptr; b; b = b->placer) {
    if (b->isScroller() && b->node != &element) break;
    out.first += b->stuckX;
    out.second += b->stuckY;
  }
  return out;
}

void Layout::addOverlay(const Overlay& overlay, float scrollY, FontProvider& fonts, ImageProvider& images) {
  const dom::Element* e = overlay.list ? overlay.list : overlay.control;
  const Found* around = e ? find(*e) : nullptr;
  if (!around) return;
  const float top = scrollY + (around->isFixed ? -scrollY : 0), viewBottom = top + viewport_.height;
  const Rect r = around->rect;
  overlay_ = overlay.list ? buildList(*e, *around->box->style, overlay.highlighted)
                          : buildMessage(*e, *around->box->style, overlay.message);
  uint32_t next = 0;
  number(*overlay_, next, nullptr);
  BlockLayout(viewport_, fonts, images).layoutPanel(*overlay_, overlay.list ? r.w : 0);
  Finisher(fonts).finish(*overlay_);
  // Below the element, or above it if there is more room.
  const float below = viewBottom - r.bottom() - 4, above = r.y - top - 4;
  const float limit = overlay.list ? 420 : overlay_->height;
  const bool goesUp = overlay_->height > below && above > below;
  overlayHeight_ = std::min({overlay_->height, limit, std::max(40.f, goesUp ? above : below)});
  overlay_->x = std::clamp(r.x, 0.f, std::max(0.f, viewport_.width - overlay_->width));
  overlay_->y = goesUp ? r.y - overlayHeight_ : r.bottom();
  if (around->isFixed) overlay_->y += scrollY;
  overlay_->overflow = overlay_->ink = {overlay_->x, overlay_->y, overlay_->width, overlay_->height};
  maxListScroll_ = std::max(0.f, overlay_->height - overlayHeight_);
  shiftContents(*overlay_, 0, -std::clamp(overlay.listScroll, 0.f, maxListScroll_));
  overlay_->height = overlayHeight_;
}

std::optional<Rect> Layout::overlayRect() const {
  if (!overlay_) return std::nullopt;
  return Rect{overlay_->x, overlay_->y, overlay_->width, overlay_->height};
}

void Layout::index() const {
  if (std::exchange(isIndexed_, true) || !root_) return;
  collectFound({root_.get(), root_->x, root_->y}, {}, found_, transforms_);
}

const Layout::Found* Layout::find(const dom::Element& element) const {
  index();
  const auto it = found_.find(&element);
  return it == found_.end() ? nullptr : &it->second;
}

const Layout::InPicture* Layout::findInPicture(const dom::Element& element) const {
  if (inPictures_.empty()) {
    for (const Box* const box : pictures_) {
      const Found* const f = box->svg ? find(*dom::asElement(box->node)) : nullptr;
      if (!f) continue;
      const auto add = [&](const dom::Node* node, const SvgPlace& place) {
        inPictures_.try_emplace(node, InPicture{place.box, place.transform, f->x + box->contentX(), f->y + box->contentY(), f->transform, f->isFixed});
      };
      add(box->node, placeOfWhole(*box->svg));
      for (const SvgPlace& place : placesInSvg(*box->svg)) add(place.element, place);
    }
  }
  const auto it = inPictures_.find(&element);
  return it == inPictures_.end() ? nullptr : &it->second;
}

std::shared_ptr<const ComputedStyle> Layout::styleOf(const dom::Element& element, std::optional<css::PseudoElement> pseudo) const {
  const Found* f = find(element);
  if (!f) return nullptr;
  const Box* box = f->box;
  // The first of its boxes may be the one before it, or text in there.
  while (box->parent && box->parent->node == &element && !box->parent->anonymous) box = box->parent;
  if (box->svg && box->node != &element) return nullptr;
  if (!pseudo) return box->hasOwnStyle() && !box->pseudo ? box->style : nullptr;
  for (const auto& child : box->children) {
    if (child->node == &element && child->pseudo == pseudo) return child->style;
  }
  return nullptr;
}

std::optional<Rect> Layout::boundsOf(const dom::Element& element) const {
  index();
  // An empty element has no box; what follows shows where it is.
  for (const dom::Node* n = &element; n; n = n->nextWithShadows(nullptr)) {
    if (const auto it = found_.find(n); it != found_.end()) return it->second.rect;
  }
  return std::nullopt;
}

// ---- Text in form controls ----

std::optional<Rect> Layout::caretRect(const dom::Element& control, size_t offset) const {
  const Found* f = find(control);
  if (!f || !dom::isTextControl(control)) return std::nullopt;
  return mapped(caretIn({f->box, f->x, f->y}, offset), f->transform);
}

std::optional<size_t> Layout::textOffsetAt(const dom::Element& control, float x, float y) const {
  const Found* f = find(control);
  if (!f || !dom::isTextControl(control)) return std::nullopt;
  if (f->transform) {
    const auto back = f->transform->inverse();
    if (back) back->map(x, y, x, y);
  }
  return offsetIn({f->box, f->x, f->y}, x, y);
}

std::optional<Rect> Layout::controlArea(const dom::Element& control) const {
  const Found* f = find(control);
  if (!f) return std::nullopt;
  const Box& b = *f->box;
  return mapped({f->x + b.contentX(), f->y + b.contentY(), b.contentWidth(), std::max(0.f, b.height - b.verticalEdges())}, f->transform);
}

std::pair<float, float> Layout::scrollControl(const dom::Element& control, float x, float y) {
  const Found* f = find(control);
  if (!f || !dom::isTextControl(control)) return {0, 0};
  Box& b = const_cast<Box&>(*f->box);  // one of ours
  const auto [width, height] = textSize(b);
  // The cursor needs some room at the end.
  x = std::clamp(x, 0.f, std::max(0.f, width + 2 - b.contentWidth()));
  y = control.isHtml("textarea") ? std::clamp(y, 0.f, std::max(0.f, height - (b.height - b.verticalEdges()))) : 0;
  shiftContents(b, b.scrollX - x, b.scrollY - y);
  b.scrollX = x;
  b.scrollY = y;
  return {x, y};
}

}  // namespace twb::layout
