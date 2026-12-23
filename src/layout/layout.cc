#include "layout/layout.h"

#include <cmath>
#include <unordered_map>

#include "layout/placed.h"

namespace twb::layout {

using namespace css;
using gfx::Rect;

bool Box::clipsContents() const {
  if (anonymous || !parent || kind == Kind::Inline || kind == Kind::Text) return false;
  const dom::Element* e = dom::asElement(node);
  if (e && e->isHtml("body")) return false;  // applies to the page instead
  return style->overflowX != Overflow::Visible || style->overflowY != Overflow::Visible;
}

bool isLayer(const Box& box) {
  return !box.anonymous && (box.isPositioned() || box.style->opacity < 1);
}

bool isStackingContext(const Box& box) {
  if (!isLayer(box)) return false;
  const ComputedStyle& s = *box.style;
  return s.opacity < 1 || !s.zIndexAuto || s.position == Position::Fixed ||
         s.position == Position::Sticky;
}

namespace {

std::optional<Rect> bothClips(const std::optional<Rect>& a, const std::optional<Rect>& b) {
  if (!a || !b) return a ? a : b;
  return a->intersected(*b);
}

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

void collectLayers(const Placed& parent, const std::optional<Rect>& outerClip, float scrollX,
                   float scrollY, std::vector<Layer>& out) {
  const auto clip = bothClips(outerClip, parent.clip());
  eachPlaced(*parent.box, [&](const Box& b) {
    Placed p = parent.child(b);
    auto itsClip = clip;
    if (!b.anonymous && b.style->position == Position::Fixed) {
      p.x += scrollX;
      p.y += scrollY;
      itsClip.reset();
    }
    if (isLayer(b)) out.push_back({p, itsClip, b.style->zIndexAuto || !b.isPositioned() ? 0 : b.style->zIndex});
    if (!isStackingContext(b)) collectLayers(p, itsClip, scrollX, scrollY, out);
  });
}

// ---- The last steps of layout ----

void number(Box& box, uint32_t& next) {
  box.order = next++;
  for (const auto& child : box.children) number(*child, next);
}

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
    Rect extent{0, 0, box.width, box.height};
    const auto include = [&](const Rect& r) {
      if (r.empty()) return;
      const float right = std::max(extent.right(), r.right());
      const float bottom = std::max(extent.bottom(), r.bottom());
      extent.x = std::min(extent.x, r.x);
      extent.y = std::min(extent.y, r.y);
      extent.w = right - extent.x;
      extent.h = bottom - extent.y;
    };
    eachPlaced(box, [&](Box& child) {
      const Offset o = relativeOffset(child, width, height);
      child.x += o.x;
      child.y += o.y;
      finish(child);
      // Fixed boxes move along with the viewport.
      if (child.anonymous || child.style->position != Position::Fixed) include(child.overflow);
    });
    for (const Line& line : box.lines) {
      for (const Fragment& f : line.fragments) {
        if (f.kind != Fragment::Kind::Atomic) include(f.rect);
      }
    }
    if (box.clipsContents()) extent = {0, 0, box.width, box.height};
    box.overflow = extent.translated(box.x, box.y);
  }

 private:
  static std::optional<float> firstBaseline(const Box& box) {
    if (!box.lines.empty()) return box.lines.front().baseline;
    for (const Box* b : box.blocks) {
      if (const auto y = firstBaseline(*b)) return b->y + *y;
    }
    return std::nullopt;
  }

  void placeMarker(Box& box) {
    const ComputedStyle& s = *box.style;
    const gfx::Font* font = fonts_.fontFor(s, U'0');
    if (!font) return;
    auto f = std::make_unique<Fragment>();
    f->box = &box;
    f->baseline = firstBaseline(box).value_or(box.contentY() + font->ascent(s.fontSize));
    const bool rtl = s.direction == Direction::Rtl;
    float gap = s.fontSize * 0.5f;
    if (box.marker.empty()) {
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
    return b.style->backgroundColor.a != 0 || !b.style->backgroundImage.empty();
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
  HitTester(float x, float y, float scrollX, float scrollY)
      : x_(x), y_(y), scrollX_(scrollX), scrollY_(scrollY) {}

  const Box* hitBox(const Placed& box, bool ownsLayers) const {
    std::vector<Layer> layers;
    if (ownsLayers) layers = layersIn(box, scrollX_, scrollY_);
    auto layer = layers.rbegin();
    for (; layer != layers.rend() && layer->z >= 0; ++layer) {
      if (const Box* b = hitLayer(*layer)) return b;
    }
    if (isInside(box.clip())) {
      if (const Box* b = hitContents(box)) return b;
      if (const Box* b = hitFloats(box)) return b;
      if (const Box* b = hitBlocks(box)) return b;
    }
    for (; layer != layers.rend(); ++layer) {
      if (const Box* b = hitLayer(*layer)) return b;
    }
    return hitSelf(box);
  }

 private:
  bool isInside(const std::optional<Rect>& r) const {
    return !r || (x_ >= r->x && x_ < r->right() && y_ >= r->y && y_ < r->bottom());
  }
  static bool isShown(const Box& b) { return b.style->visibility == Visibility::Visible; }

  const Box* hitSelf(const Placed& box) const {
    return isInside(box.rect()) && isShown(*box.box) ? box.box : nullptr;
  }

  const Box* hitLayer(const Layer& layer) const {
    return isInside(layer.clip) ? hitBox(layer.placed, isStackingContext(*layer.placed.box)) : nullptr;
  }

  // The result of hit(child) for the last block that has one.
  template <typename Hit>
  const Box* lastBlock(const Placed& box, Hit hit) const {
    for (auto it = box.box->blocks.rbegin(); it != box.box->blocks.rend(); ++it) {
      const Placed child = box.child(**it);
      if (isLayer(**it) || !isInside(child.overflow())) continue;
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
      if (isLayer(**f)) continue;
      if (const Box* b = hitBox(box.child(**f), false)) return b;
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
          if (isLayer(*f->box)) continue;
          if (const Box* b = hitBox(box.child(*f->box), false)) return b;
        } else if (isInside(f->rect.translated(box.x, box.y)) && isShown(*f->box)) {
          return f->box;
        }
      }
    }
    return nullptr;
  }

  const float x_, y_, scrollX_, scrollY_;
};

// ---- Finding elements ----

using Bounds = std::unordered_map<const dom::Node*, Rect>;

void addBounds(Bounds& bounds, const dom::Node* node, const Rect& r) {
  const auto [it, isNew] = bounds.try_emplace(node, r);
  if (isNew) return;
  Rect& all = it->second;
  const float right = std::max(all.right(), r.right()), bottom = std::max(all.bottom(), r.bottom());
  all.x = std::min(all.x, r.x);
  all.y = std::min(all.y, r.y);
  all.w = right - all.x;
  all.h = bottom - all.y;
}

void collectBounds(const Placed& p, Bounds& bounds) {
  const Box& box = *p.box;
  if (!box.anonymous) addBounds(bounds, box.node, p.rect());
  for (const Line& line : box.lines) {
    for (const Fragment& f : line.fragments) {
      const Rect r = f.rect.translated(p.x, p.y);
      for (const Box* b = f.box; b && b != &box; b = b->parent) addBounds(bounds, b->node, r);
    }
  }
  eachPlaced(box, [&](const Box& child) { collectBounds(p.child(child), bounds); });
}

}  // namespace

std::vector<Layer> layersIn(const Placed& context, float scrollX, float scrollY) {
  std::vector<Layer> out;
  // The context's own clip counts, too, but not for what is fixed.
  collectLayers(context, std::nullopt, scrollX, scrollY, out);
  std::sort(out.begin(), out.end(), [](const Layer& a, const Layer& b) {
    return a.z != b.z ? a.z < b.z : a.placed.box->order < b.placed.box->order;
  });
  return out;
}

Layout::Layout() = default;
Layout::~Layout() = default;

std::unique_ptr<Layout> Layout::create(const dom::Document& document, const StyleEngine& styles,
                                       const Viewport& viewport, FontProvider& fonts,
                                       ImageProvider& images) {
  std::unique_ptr<Layout> out(new Layout);
  out->viewport_ = viewport;
  out->width_ = viewport.width;
  out->height_ = viewport.height;
  out->root_ = buildBoxes(document, styles, images);
  if (!out->root_) return out;
  Box& root = *out->root_;
  uint32_t next = 0;
  number(root, next);
  BlockLayout(viewport, fonts, images).layoutRoot(root);
  Finisher(fonts).finish(root);
  out->canvasBox_ = findCanvasBox(root);
  out->width_ = std::max(out->width_, std::ceil(root.overflow.right()));
  out->height_ = std::max(
      out->height_, std::ceil(std::max(root.overflow.bottom(), root.y + root.height + root.margin.bottom)));
  return out;
}

Layout::Hit Layout::nodeAt(float x, float y, float scrollX, float scrollY) const {
  if (!root_) return {};
  const Box* b = HitTester(x, y, scrollX, scrollY).hitBox({root_.get(), root_->x, root_->y}, true);
  if (!b) b = root_.get();
  return {b->node, b->style->cursor};
}

std::optional<Rect> Layout::boundsOf(const dom::Element& element) const {
  if (!root_) return std::nullopt;
  Bounds bounds;
  collectBounds({root_.get(), root_->x, root_->y}, bounds);
  // An empty element has no box; what follows shows where it is.
  for (const dom::Node* n = &element; n; n = n->next(nullptr)) {
    if (const auto it = bounds.find(n); it != bounds.end()) return it->second;
  }
  return std::nullopt;
}

}  // namespace twb::layout
