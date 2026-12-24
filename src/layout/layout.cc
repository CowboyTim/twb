#include "layout/layout.h"

#include <cmath>
#include <unordered_map>

#include "dom/forms.h"
#include "layout/control_text.h"
#include "layout/placed.h"

namespace twb::layout {

using namespace css;
using gfx::Rect;

bool Box::clipsContents() const {
  if (isCut) return true;
  if (anonymous || !parent || kind == Kind::Inline || kind == Kind::Text) return false;
  const dom::Element* e = dom::asElement(node);
  if (e && dom::isTextControl(*e)) return true;  // whatever the page says
  if (e && e->isHtml("body")) return false;  // applies to the page instead
  return style->overflowX != Overflow::Visible || style->overflowY != Overflow::Visible;
}

static bool hasOwnZIndex(const Box& b) {
  return !b.style->zIndexAuto && (b.isPositioned() || (b.isItem && (b.parent->inside == Box::Inside::Flex || b.parent->inside == Box::Inside::Grid)));
}

bool isLayer(const Box& box) {
  return !box.anonymous && (box.isPositioned() || box.style->opacity < 1 || hasOwnZIndex(box));
}

bool isStackingContext(const Box& box) {
  if (!isLayer(box)) return false;
  const ComputedStyle& s = *box.style;
  return s.opacity < 1 || !s.zIndexAuto || s.position == Position::Fixed ||
         s.position == Position::Sticky;
}

std::optional<float> firstBaseline(const Box& box) {
  if (!box.lines.empty()) return box.lines.front().baseline;
  for (const Box* b : box.blocks) {
    if (const auto y = firstBaseline(*b)) return b->y + *y;
  }
  return std::nullopt;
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
    if (isLayer(b)) out.push_back({p, itsClip, hasOwnZIndex(b) ? b.style->zIndex : 0});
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

using Index = std::unordered_map<const dom::Node*, Layout::Found>;

void addFound(Index& all, const dom::Node* node, const Rect& r, const Placed& p, bool isFixed) {
  const auto [it, isNew] = all.try_emplace(node, Layout::Found{r, p.box, p.x, p.y, isFixed});
  if (isNew) return;
  Rect& whole = it->second.rect;
  const float right = std::max(whole.right(), r.right()), bottom = std::max(whole.bottom(), r.bottom());
  whole.x = std::min(whole.x, r.x);
  whole.y = std::min(whole.y, r.y);
  whole.w = right - whole.x;
  whole.h = bottom - whole.y;
}

void collectFound(const Placed& p, bool isFixed, Index& all) {
  const Box& box = *p.box;
  isFixed |= !box.anonymous && box.style->position == Position::Fixed;
  if (!box.anonymous) addFound(all, box.node, p.rect(), p, isFixed);
  for (const Line& line : box.lines) {
    for (const Fragment& f : line.fragments) {
      const Rect r = f.rect.translated(p.x, p.y);
      for (const Box* b = f.box; b && b != &box; b = b->parent) addFound(all, b->node, r, {b, r.x, r.y}, isFixed);
    }
  }
  eachPlaced(box, [&](const Box& child) { collectFound(p.child(child), isFixed, all); });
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
                                       ImageProvider& images, const Overlay& overlay, float scrollY) {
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
  out->addOverlay(overlay, scrollY, fonts, images);
  return out;
}

Layout::Hit Layout::nodeAt(float x, float y, float scrollX, float scrollY) const {
  if (!root_) return {};
  if (overlay_) {
    const Rect r = *overlayRect();
    if (x >= r.x && x < r.right() && y >= r.y && y < r.bottom()) {
      const Box* b = HitTester(x, y, scrollX, scrollY).hitBox({overlay_.get(), overlay_->x, overlay_->y}, true);
      return {b ? b->node : overlay_->node, Cursor::Default};
    }
  }
  const Box* b = HitTester(x, y, scrollX, scrollY).hitBox({root_.get(), root_->x, root_->y}, true);
  if (!b) b = root_.get();
  return {b->node, b->style->cursor};
}

void Layout::addOverlay(const Overlay& overlay, float scrollY, FontProvider& fonts, ImageProvider& images) {
  const dom::Element* e = overlay.list ? overlay.list : overlay.control;
  const Found* around = e ? find(*e) : nullptr;
  if (!around) return;
  const float top = scrollY + (around->isFixed ? -scrollY : 0), viewBottom = top + viewport_.height;
  const Rect r = around->rect;
  overlay_ = overlay.list ? buildList(*e, *around->box->style, overlay.highlighted)
                          : buildMessage(*e, *around->box->style, overlay.message);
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
  overlay_->overflow = {overlay_->x, overlay_->y, overlay_->width, overlay_->height};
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
  collectFound({root_.get(), root_->x, root_->y}, false, found_);
}

const Layout::Found* Layout::find(const dom::Element& element) const {
  index();
  const auto it = found_.find(&element);
  return it == found_.end() ? nullptr : &it->second;
}

std::optional<Rect> Layout::boundsOf(const dom::Element& element) const {
  index();
  // An empty element has no box; what follows shows where it is.
  for (const dom::Node* n = &element; n; n = n->next(nullptr)) {
    if (const auto it = found_.find(n); it != found_.end()) return it->second.rect;
  }
  return std::nullopt;
}

// ---- Text in form controls ----

std::optional<Rect> Layout::caretRect(const dom::Element& control, size_t offset) const {
  const Found* f = find(control);
  if (!f || !dom::isTextControl(control)) return std::nullopt;
  return caretIn({f->box, f->x, f->y}, offset);
}

std::optional<size_t> Layout::textOffsetAt(const dom::Element& control, float x, float y) const {
  const Found* f = find(control);
  if (!f || !dom::isTextControl(control)) return std::nullopt;
  return offsetIn({f->box, f->x, f->y}, x, y);
}

std::optional<Rect> Layout::controlArea(const dom::Element& control) const {
  const Found* f = find(control);
  if (!f) return std::nullopt;
  const Box& b = *f->box;
  return Rect{f->x + b.contentX(), f->y + b.contentY(), b.contentWidth(), std::max(0.f, b.height - b.verticalEdges())};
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
