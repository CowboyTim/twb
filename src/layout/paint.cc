#include <cmath>
#include <functional>
#include <numbers>

#include "css/properties.h"
#include "dom/forms.h"
#include "layout/control_text.h"
#include "layout/decorate.h"
#include "layout/layout.h"
#include "layout/placed.h"
#include "layout/svg.h"

namespace twb::layout {

using namespace css;
using gfx::Color;
using gfx::Corners;
using gfx::Rect;

namespace {

Rect grown(const Rect& r, float by) { return {r.x - by, r.y - by, r.w + 2 * by, r.h + 2 * by}; }

class PagePainter {
 public:
  PagePainter(gfx::Canvas& canvas, const Viewport& viewport, float scrollX, float scrollY,
              const Box* canvasBox, ImageProvider& images, const Focus& focus)
      : pen_(canvas, {viewport.scale, -scrollX * viewport.scale, -scrollY * viewport.scale, {scrollX, scrollY, viewport.width, viewport.height}}),
        decorator_(pen_, images, {scrollX, scrollY, viewport.width, viewport.height}),
        scale_(viewport.scale),
        scrollX_(scrollX),
        scrollY_(scrollY),
        visible_{scrollX, scrollY, viewport.width, viewport.height},
        canvasBox_(canvasBox),
        images_(images),
        focus_(focus) {}

  void run(const Box& root) {
    const Placed placed{&root, root.x, root.y};
    if (canvasBox_) decorator_.background(*canvasBox_->style, {placed.rect(), {}, {}, true, true, &visible_}, {});
    paintGroup(placed, {});
  }

  // A list or message on top of everything.
  void overlay(const Box& box, float maxScroll) {
    const Rect r{box.x, box.y, box.width, box.height};
    pen_.fill({r.x - 1, r.y, r.w + 2, r.h + 3}, 3, {0, 0, 0, 40});
    const Placed placed{&box, box.x, box.y};
    paintDecorations(placed);
    pen_.clipped({r.x + 1, r.y + 1, r.w - 2, r.h - 2}, {}, [&] {
      paintBlocks(placed);
      paintContents(placed);
      if (maxScroll <= 0 || box.blocks.empty()) return;
      const float length = std::max(16.f, r.h * r.h / (r.h + maxScroll));
      const float at = std::clamp((box.borderWidth.top - box.blocks.front()->y) / maxScroll, 0.f, 1.f);
      pen_.fill({r.right() - 8, r.y + 2 + (r.h - length - 4) * at, 5, length}, 2.5f, {0, 0, 0, 110});
    });
  }

  void scrollbar(const Rect& thumb) { pen_.fill(thumb.translated(visible_.x, visible_.y), 3.5f, {0, 0, 0, 110}); }


  void paintCaretAt(const Rect& r, Color c) {
    Rect d = pen_.device(r);
    d.w = std::max(1.f, std::round(pen_.scale()));
    pen_.fillDevice(d, 0, c);
  }

 private:
  static Decorator::Area areaOf(const Box& box, const Rect& r) { return {r, box.borderWidth, box.padding}; }

  template <typename Draw>
  void clipped(const std::optional<Clip>& clip, Draw draw) {
    if (!clip) return draw();
    pen_.clipped(clip->rect, clip->corners, draw);
  }

  // ---- Boxes ----

  // `around` is what transforms do to the box around it; see Space.
  void paintLayer(const Layer& layer, const Matrix& around) {
    const Box& b = *layer.placed.box;
    if (!pen_.isVisible(layer.placed.ink())) return;
    const Space space = spaceOf(layer.placed, around);
    if (!space.isShown) return;
    const Clips& clips = layer.clips;
    if (clips.square) {
      const Rect d = pen_.device(*clips.square);
      if (d.empty()) return;
      pen_.canvas().pushClip(d);
    }
    for (const Clip& c : clips.rounded) pen_.canvas().pushClip(pen_.device(c.rect), pen_.device(c.corners));
    const auto draw = [&] { b.isContext ? paintGroup(layer.placed, space.total) : paintBox(layer.placed, {}, {}); };
    if (space.isMoved) {
      pen_.transformed(space.onto, layer.placed.x + b.width / 2, layer.placed.y + b.height / 2, draw);
    } else {
      draw();
    }
    for (size_t i = clips.rounded.size() + (clips.square ? 1 : 0); i-- > 0;) pen_.canvas().pop();
  }

  // Whether nothing in it is drawn on top of something else in it.
  static bool isSimple(const Box& b, bool hasLayers) {
    const ComputedStyle& s = *b.style;
    if (hasLayers || !b.floats.empty() || !b.blocks.empty()) return false;
    const auto& w = b.borderWidth;
    int n = s.backgroundColor.a != 0;
    n += !isInitial(s, Prop::BackgroundImage) + !isInitial(s, Prop::BoxShadow) + !isInitial(s, Prop::OutlineStyle);
    n += w.top > 0 || w.right > 0 || w.bottom > 0 || w.left > 0;
    if (b.kind == Box::Kind::Replaced) return n == 0;
    const dom::Element* e = dom::asElement(b.node);
    if (e && (dom::isTextControl(*e) || e->isHtml("input") || e->isHtml("progress") || e->isHtml("meter"))) return false;
    if (b.lines.empty() && !b.markerFragment) return n <= 1;
    if (n > 0 || !isInitial(s, Prop::TextShadow)) return false;
    for (const Line& line : b.lines) {
      for (const Fragment& f : line.fragments) {
        if (f.kind != Fragment::Kind::Text) return false;
      }
    }
    return true;
  }

  // Leaves as much of what is drawn as this picture is opaque, which is from the border box.
  template <typename Draw>
  void masked(const std::shared_ptr<const SvgPicture>& by, const Placed& p, Draw draw) {
    static constexpr float kMaxSide = 4096;
    Rect part = by->ink;
    if (std::max(part.w, part.h) * pen_.scale() > kMaxSide) part = part.intersected(pen_.state().view.translated(-p.x, -p.y));
    const float left = std::floor(part.x), top = std::floor(part.y);
    part = {left, top, std::ceil(part.right()) - left, std::ceil(part.bottom()) - top};
    if (part.empty() || !pen_.isVisible(part.translated(p.x, p.y))) return;
    const Rect d = pen_.device(part.translated(p.x, p.y));
    const auto size = [](float v) { return static_cast<int>(std::clamp(std::ceil(v), 1.f, kMaxSide)); };
    const ImageInfo image = images_.pictureFor(by, part, size(d.w), size(d.h));
    gfx::PushLayer whole;
    whole.bounds = d;
    pen_.canvas().pushLayer(std::move(whole));
    draw();
    pen_.canvas().beginMask();
    if (image.id != 0) pen_.canvas().drawImage({d, image.id, 255, {}});
    pen_.canvas().pop();
  }

  // A stacking context, with what is done to it as a whole.
  void paintGroup(const Placed& p, const Matrix& total) {
    if (const auto& clip = p.box->clipPicture) return masked(clip, p, [&] { paintClipped(p, total); });
    paintClipped(p, total);
  }
  void paintClipped(const Placed& p, const Matrix& total) {
    const Box& b = *p.box;
    const ComputedStyle& s = *b.style;
    const float opacity = std::clamp(s.opacity, 0.f, 1.f);
    if (opacity <= 0) return;
    auto layers = layersIn(p, scrollX_, scrollY_);
    if (!layers.empty() && keepsDepth(s)) sortByDepth(layers, total);

    gfx::Canvas& canvas = pen_.canvas();
    const Pen::State before = pen_.state();
    const auto shape = clipShapeOf(s, p.rect(), b.borderWidth, b.padding, b.margin);
    if (shape) {
      const Rect d = pen_.unsnapped(shape->rect);
      if (d.empty()) return;
      canvas.pushClip(d, pen_.device(shape->corners));
    }
    const auto backdrop = filtersOf(s, Prop::BackdropFilter, pen_.scale());
    if (!backdrop.empty() && s.visibility == Visibility::Visible) {
      pen_.clipped(p.rect(), cornersOf(s, b.width, b.height), [&] {
        gfx::PushLayer l;
        l.bounds = pen_.device(p.rect());
        l.opacity = static_cast<uint8_t>(std::lround(255 * opacity * before.opacity));
        l.backdrop = backdrop;
        canvas.pushLayer(std::move(l));
        canvas.pop();
      });
    }

    gfx::PushLayer whole;
    whole.filters = filtersOf(s, Prop::Filter, pen_.scale());
    for (gfx::Filter f : b.svgFilters) {
      for (float* const length : {&f.sigma, &f.dx, &f.dy}) *length *= pen_.scale();
      whole.filters.push_back(f);
    }
    whole.blend = blendModeOf(termsOf(s, Prop::MixBlendMode)[0]);
    const bool isMasked = !isInitial(s, Prop::MaskImage) && !b.maskPicture;
    const bool hasBlending = b.parent && std::any_of(layers.begin(), layers.end(), [](const Layer& l) { return !isInitial(*l.placed.box->style, Prop::MixBlendMode); });
    const bool isWhole = !whole.filters.empty() || whole.blend != gfx::BlendMode::Normal || isMasked || hasBlending ||
                         (opacity < 1 && !isSimple(b, !layers.empty()));
    if (isWhole) {
      // What cannot be seen itself may still have a shadow that can.
      float reach = 0;
      for (const gfx::Filter& f : whole.filters) reach += 3 * f.sigma + std::max(std::abs(f.dx), std::abs(f.dy));
      pen_.state().view = grown(before.view, reach / pen_.scale());
      const bool isMoved = isTransformed(s);  // then `ink` is what comes out of that
      whole.bounds = pen_.device((isMoved ? pen_.state().view : grown(p.ink(), Pen::kInkMargin).intersected(pen_.state().view)));
      whole.opacity = static_cast<uint8_t>(std::lround(255 * opacity * before.opacity));
      pen_.state().opacity = 1;
      canvas.pushLayer(std::move(whole));
    } else {
      pen_.state().opacity *= opacity;
    }
    if (b.maskPicture) {
      masked(b.maskPicture, p, [&] { paintBox(p, total, layers); });
    } else {
      paintBox(p, total, layers);
    }
    if (isMasked) {
      canvas.beginMask(isWord(s, Prop::MaskMode, "luminance"));
      decorator_.mask(s, areaOf(b, p.rect()));
    }
    if (isWhole) canvas.pop();
    if (shape) canvas.pop();
    pen_.state() = before;
  }

  // Everything in the box, in the order of CSS 2.1 appendix E. Layers are
  // drawn by the stacking context that they belong to.
  void paintBox(const Placed& box, const Matrix& total, const std::vector<Layer>& layers) {
    paintDecorations(box);
    auto layer = layers.begin();
    const bool hasDepth = !layers.empty() && keepsDepth(*box.box->style);
    for (; layer != layers.end() && layer->z < 0 && !hasDepth; ++layer) paintLayer(*layer, total);
    clipped(box.clip(), [&] {
      paintBlocks(box);
      paintFloats(box);
      paintContents(box);
    });
    paintThumbs(box);
    paintOutline(box);
    for (; layer != layers.end(); ++layer) paintLayer(*layer, total);
  }

  // Runs visit(child) for the blocks inside that are drawn as part of this one.
  template <typename Visit>
  void eachBlock(const Placed& box, Visit visit) {
    for (const Box* b : box.box->blocks) {
      const Placed child = box.child(*b);
      if (b->isLayer || !pen_.isVisible(child.ink())) continue;
      visit(child);
    }
  }

  void paintBlocks(const Placed& box) {
    eachBlock(box, [&](const Placed& child) {
      paintDecorations(child);
      clipped(child.clip(), [&] { paintBlocks(child); });
    });
    if (box.box->table && !box.box->table->edges.empty()) paintEdges(box);
  }

  void paintFloats(const Placed& box) {
    for (const Box* b : box.box->floats) {
      const Placed child = box.child(*b);
      if (!b->isLayer && pen_.isVisible(child.ink())) paintBox(child, {}, {});
    }
    eachBlock(box, [&](const Placed& child) { clipped(child.clip(), [&] { paintFloats(child); }); });
  }

  void paintContents(const Placed& box) {
    const Box& b = *box.box;
    if (b.kind == Box::Kind::Replaced && !isTextOnly_) {
      paintReplaced(box);
      if (focus_.selected && b.style->visibility == Visibility::Visible && focus_.selected->contains(b.node) && isSelectable(b)) pen_.fill(box.rect(), 0, kSelected);
    }
    if (b.markerFragment) paintMarker(box);
    const dom::Element* e = b.anonymous || b.kind != Box::Kind::Block ? nullptr : dom::asElement(b.node);
    const bool isShown = e && e->ns() == dom::Namespace::Html && b.style->visibility == Visibility::Visible && !isTextOnly_;
    const bool isEdited = isShown && e == focus_.element && dom::isTextControl(*e);
    if (isEdited) paintSelection(box, *e);
    if (isShown) paintControl(box, *e);
    for (const Line& line : b.lines) {
      for (const Fragment& f : line.fragments) paintFragment(box, line, f);
    }
    if (isEdited) paintCaret(box, *e);
    eachBlock(box, [&](const Placed& child) {
      clipped(child.clip(), [&] { paintContents(child); });
      paintThumbs(child);
      paintOutline(child);
    });
  }

  void paintThumbs(const Placed& box) {
    if (isTextOnly_ || box.box->kind != Box::Kind::Block || box.box->style->visibility != Visibility::Visible || !box.box->clipsContents()) return;
    for (const bool isVertical : {true, false}) {
      if (const auto r = Layout::thumbOf(*box.box, isVertical)) pen_.fill(r->translated(box.x, box.y), 3.5f, {0, 0, 0, 110});
    }
  }

  void paintOutline(const Placed& box) {
    const Box& b = *box.box;
    if (!b.hasOwnStyle() || isTextOnly_ || b.style->visibility != Visibility::Visible) return;
    decorator_.outline(*b.style, areaOf(b, box.rect()));
  }

  static constexpr Color kSelected{0, 117, 255, 90};

  // On top of the text, whose colours may be anything.
  void paintSelected(const Placed& box, const Line& line, const Fragment& f) {
    const dom::Node* const node = f.box->node;
    const auto it = f.hasSource() && dom::asText(node) ? focus_.selected->find(node) : focus_.selected->end();
    if (it == focus_.selected->end()) return;
    const auto from = std::max(f.sourceBegin(), static_cast<uint32_t>(it->second.first)), to = std::min(f.sourceEnd(), static_cast<uint32_t>(it->second.second));
    if (from >= to || !isSelectable(*f.box)) return;
    const float a = distanceTo(f, from), b = distanceTo(f, to);
    const float top = std::min(line.top, f.rect.y), bottom = std::max(line.top + line.height, f.rect.bottom());
    pen_.fill({box.x + f.rect.x + std::min(a, b), box.y + top, std::abs(b - a), bottom - top}, 0, kSelected);
  }

  // ---- Form controls ----

  void paintSelection(const Placed& box, const dom::Element& e) {
    const dom::ControlState* s = e.controlState();
    if (!s || s->selectionStart >= s->selectionEnd) return;
    eachSelected(box, s->selectionStart, s->selectionEnd, [&](const Rect& r) { pen_.fill(r, 0, kSelected); });
  }

  void paintCaret(const Placed& box, const dom::Element& e) {
    const dom::ControlState* s = e.controlState();
    if (!dom::isEditable(e) || (s && s->selectionStart != s->selectionEnd)) return;
    paintCaretAt(caretIn(box, s ? s->selectionEnd : 0), colorOf(*box.box->style, Prop::CaretColor, box.box->style->color));
  }

  static Color colorOf(const ComputedStyle& s, Prop prop, Color otherwise) {
    const Term& t = termsOf(s, prop)[0];
    return t.is(Term::Kind::Color) ? t.color : t.is(Term::Kind::CurrentColor) ? s.color : otherwise;
  }

  // A line made of dots, in parts of the rectangle.
  void stroke(const Rect& in, std::initializer_list<std::pair<float, float>> points, float width, Color c) {
    auto from = points.begin();
    for (auto to = from + 1; to != points.end(); from = to++) {
      const float dx = (to->first - from->first) * in.w, dy = (to->second - from->second) * in.h;
      const int steps = std::clamp(static_cast<int>(std::hypot(dx, dy) * pen_.scale() * 2), 1, 1000);
      for (int i = 0; i <= steps; ++i) {
        const float t = static_cast<float>(i) / static_cast<float>(steps), size = width * pen_.scale();
        const float x = pen_.exactX(in.x + from->first * in.w + dx * t), y = pen_.exactY(in.y + from->second * in.h + dy * t);
        pen_.fillDevice({Pen::bounded(x - size / 2), Pen::bounded(y - size / 2), size, size}, size / 2, c);
      }
    }
  }

  void paintControl(const Placed& box, const dom::Element& e) {
    const Box& b = *box.box;
    const bool hasLook = b.style->appearance != Appearance::None;
    const Rect inner{box.x + b.contentX(), box.y + b.contentY(), b.contentWidth(), std::max(0.f, b.height - b.verticalEdges())};
    const Color accent = colorOf(*b.style, Prop::AccentColor, Color::rgb(0x0075FF)), gray = Color::rgb(0x767676);
    if (e.isHtml("select") && hasLook && dom::isDropDown(e)) {
      const float x = box.x + b.width - b.borderWidth.right - 14, y = box.y + b.height / 2;
      return stroke({x, y - 2, 8, 4}, {{0, 0}, {0.5f, 1}, {1, 0}}, 1.5f, b.style->color);
    }
    if (e.isHtml("progress") || e.isHtml("meter")) {
      if (!hasLook) return;
      const auto number = [&](const char* name) { return dom::parseNumber(e.attributeOrEmpty(name)); };
      const double low = e.isHtml("meter") ? number("min").value_or(0) : 0, high = number("max").value_or(1);
      const auto value = number("value");
      if (!value || !(high > low)) return;
      Rect part = inner;
      part.w *= static_cast<float>(std::clamp((*value - low) / (high - low), 0.0, 1.0));
      return pen_.fill(part, 0, e.isHtml("meter") ? Color::rgb(0x107C10) : accent);
    }
    if (!e.isHtml("input")) return;
    switch (dom::inputType(e)) {
      case dom::InputType::Checkbox:
        if (!hasLook) return;
        if (e.controlState() && e.controlState()->isIndeterminate) {
          return pen_.fill({inner.x + inner.w * 0.2f, inner.y + inner.h / 2 - 1, inner.w * 0.6f, 2}, 0, Color::rgb(0xFFFFFF));
        }
        if (dom::isChecked(e)) stroke(inner, {{0.2f, 0.52f}, {0.42f, 0.75f}, {0.82f, 0.25f}}, 1.8f, dom::isDisabled(e) ? gray : Color::rgb(0xFFFFFF));
        return;
      case dom::InputType::Radio:
        if (hasLook && dom::isChecked(e)) {
          const float size = std::min(inner.w, inner.h) * 0.45f;
          pen_.fill({inner.x + (inner.w - size) / 2, inner.y + (inner.h - size) / 2, size, size}, size / 2, dom::isDisabled(e) ? gray : Color::rgb(0xFFFFFF));
        }
        return;
      case dom::InputType::Range: {
        if (!hasLook) return;
        const float at = static_cast<float>(dom::rangePosition(e)) * std::max(0.f, inner.w - 14);
        const float y = inner.y + inner.h / 2;
        pen_.fill({inner.x, y - 2, inner.w, 4}, 2, Color::rgb(0xC9CDD2));
        pen_.fill({inner.x, y - 2, at + 7, 4}, 2, dom::isDisabled(e) ? gray : accent);
        return pen_.fill({inner.x + at, y - 7, 14, 14}, 7, dom::isDisabled(e) ? gray : accent);
      }
      case dom::InputType::Color: {
        const std::string value = dom::valueOf(e);  // always #rrggbb
        pen_.fill(inner, 0, Color::rgb(static_cast<uint32_t>(std::strtoul(value.c_str() + 1, nullptr, 16))));
        return;
      }
      default: return;
    }
  }

  void paintFragment(const Placed& box, const Line& line, const Fragment& f) {
    // Inline boxes are no layers, so that parts of them that overlap show.
    const float before = pen_.state().opacity;
    for (const Box* b = f.kind == Fragment::Kind::Atomic ? f.box->parent : f.box; b && b != box.box; b = b->parent) {
      if (b->kind == Box::Kind::Inline) pen_.state().opacity *= std::clamp(b->style->opacity, 0.f, 1.f);
    }
    if (pen_.state().opacity > 0) paintPart(box, line, f);
    pen_.state().opacity = before;
  }

  void paintPart(const Placed& box, const Line& line, const Fragment& f) {
    if (f.kind == Fragment::Kind::Atomic) {
      const Placed child = box.child(*f.box);
      if (!f.box->isLayer && pen_.isVisible(child.ink())) paintBox(child, {}, {});
      return;
    }
    const Rect r = f.rect.translated(box.x, box.y);
    const ComputedStyle& s = *f.box->style;
    if (s.visibility != Visibility::Visible) return;
    if (f.kind == Fragment::Kind::Text) {
      if (pen_.isVisible(r) || !isInitial(s, Prop::TextShadow)) {
        paintText(*f.box, f, r, box.y + f.baseline);
        if (focus_.selected && !isTextOnly_) paintSelected(box, line, f);
      }
      return;
    }
    if (isTextOnly_) return;
    Decorator::Area area = areaOf(*f.box, r);
    area.hasLeft = f.first;
    area.hasRight = f.last;
    decorate(s, area, [&] {
      for (const Fragment& other : line.fragments) {
        if (other.kind != Fragment::Kind::Text) continue;
        const Box* b = other.box;
        while (b && b != f.box && b != box.box) b = b->parent;
        if (b == f.box) paintText(*other.box, other, other.rect.translated(box.x, box.y), box.y + other.baseline);
      }
    });
    decorator_.outline(s, area);
  }

  // What is behind the contents. drawText() is for backgrounds that are only in the text.
  void decorate(const ComputedStyle& s, const Decorator::Area& area, const std::function<void()>& drawText, bool hasBackground = true) {
    decorator_.shadows(s, area, false);
    if (hasBackground) {
      decorator_.background(s, area, [&] {
        const bool before = std::exchange(isTextOnly_, true);
        const float opacity = std::exchange(pen_.state().opacity, 1.f);
        drawText();
        pen_.state().opacity = opacity;
        isTextOnly_ = before;
      });
    }
    decorator_.shadows(s, area, true);
    decorator_.border(s, area);
  }

  void paintText(const Box& box, const Fragment& f, const Rect& r, float baseline) {
    const ComputedStyle& s = *box.style;
    if (!isTextOnly_ && !isInitial(s, Prop::TextShadow)) {
      const auto shadows = shadowsOf(s, Prop::TextShadow);
      for (size_t i = shadows.size(); i-- > 0;) {
        const Shadow& one = shadows[i];
        const Rect at = r.translated(one.x, one.y);
        if (one.color.a == 0 || !pen_.isVisible(grown(at, one.blur * 1.5f))) continue;
        if (one.blur > 0) {
          gfx::PushLayer l;
          gfx::Filter blur;
          blur.kind = gfx::Filter::Kind::Blur;
          blur.sigma = std::min(1000.f, one.blur * pen_.scale() / 2);
          l.filters.push_back(blur);
          l.bounds = pen_.device(grown(at, Pen::kInkMargin / 2));
          pen_.canvas().pushLayer(std::move(l));
        }
        drawText(box, f, at, baseline + one.y, one.color);
        if (one.blur > 0) pen_.canvas().pop();
      }
    }
    drawText(box, f, r, baseline, isTextOnly_ ? std::optional(Color{}) : std::nullopt);
  }

  // With this colour for everything, if it is given.
  void drawText(const Box& box, const Fragment& f, const Rect& r, float baseline, std::optional<Color> only) {
    const ComputedStyle& s = *box.style;
    const gfx::Font& font = *f.font;
    const auto line = [&](const Decoration& d, float offset, bool isBelow) {
      const float thick = std::max(1.f, std::round(d.thickness.value_or(font.underlineThickness(s.fontSize)) * pen_.scale()));
      drawLine(d, r, pen_.exactY(baseline + offset), thick, isBelow, only.value_or(d.color));
    };
    for (const Decoration& d : box.decorations) {
      if (d.underline) line(d, d.offset ? *d.offset : font.underlinePosition(s.fontSize), true);
      if (d.overline) line(d, -font.ascent(s.fontSize), false);
    }
    const Color color = pen_.faded(only.value_or(colorOf(s, Prop::TextFillColor, s.color)));
    if (color.a > 0) pen_.canvas().drawText(font, s.fontSize, pen_.exactX(r.x), pen_.exactY(baseline), color, f.shaped, pen_.scale());
    for (const Decoration& d : box.decorations) {
      if (d.lineThrough) line(d, -font.xHeight(s.fontSize) / 2, true);
    }
  }

  // Along text, with its top at `y`. More of it goes below that, or above.
  void drawLine(const Decoration& d, const Rect& text, float y, float thick, bool isBelow, Color c) {
    Rect r = pen_.device(text);
    r.y = Pen::bounded(pen_.snapped(y));
    r.h = thick;
    BorderSide side{thick, BorderStyle::Solid, c};
    switch (d.look) {
      case Decoration::Look::Solid: return pen_.fillDevice(r, 0, c);
      case Decoration::Look::Double:
        pen_.fillDevice(r, 0, c);
        r.y += isBelow ? 2 * thick : -2 * thick;
        return pen_.fillDevice(r, 0, c);
      case Decoration::Look::Dotted: side.style = BorderStyle::Dotted; break;
      case Decoration::Look::Dashed: side.style = BorderStyle::Dashed; break;
      case Decoration::Look::Wavy: {
        // Starts where it would be if the line went on, so that pieces fit together.
        const float length = 4 * thick + 2, height = thick * 1.2f;
        const Rect view = pen_.unsnapped(pen_.state().view);
        const float end = std::min(r.right(), view.right() + length);
        int left = 8000;
        for (float x = std::max(r.x, view.x - length); x < end && left-- > 0; x += 0.75f) {
          const float up = std::sin(x / length * 2 * std::numbers::pi_v<float>) * height;
          pen_.fillDevice({x, r.y + height + up, thick, thick}, thick / 2, c);
        }
        return;
      }
    }
    decorator_.side(side, r, true, true);
  }

  void paintMarker(const Placed& box) {
    const Box& b = *box.box;
    if (b.style->visibility != Visibility::Visible) return;
    const Fragment& f = *b.markerFragment;
    const Rect r = f.rect.translated(box.x, box.y);
    if (!b.markerImage.empty()) return paintImage(*b.style, images_.backgroundFor(b.markerImage), r, {});
    if (f.font) {
      pen_.canvas().drawText(*f.font, b.style->fontSize, pen_.exactX(r.x), pen_.exactY(box.y + f.baseline), pen_.faded(b.style->color), f.shaped, pen_.scale());
      return;
    }
    Rect d = pen_.device(r);
    d.h = d.w;
    const Color c = b.style->color;
    if (b.style->listStyleType == ListStyleType::Square) {
      pen_.fillDevice(d, 0, c);
    } else if (b.style->listStyleType == ListStyleType::Circle) {
      pen_.canvas().strokeRect(d, d.w / 2, std::max(1.f, pen_.scale()), pen_.faded(c));
    } else {
      pen_.fillDevice(d, d.w / 2, c);
    }
  }

  void paintReplaced(const Placed& box) {
    const Box& b = *box.box;
    const ComputedStyle& s = *b.style;
    if (s.visibility != Visibility::Visible) return;
    const Rect content{box.x + b.contentX(), box.y + b.contentY(), b.contentWidth(),
                       std::max(0.f, b.height - b.verticalEdges())};
    const Corners corners = cornersOf(s, b.width, b.height)
                                .inside(b.contentY(), b.borderWidth.right + b.padding.right, b.borderWidth.bottom + b.padding.bottom, b.contentX());
    const dom::Element& e = *dom::asElement(b.node);
    if (!b.image.empty()) {
      paintImage(s, images_.backgroundFor(b.image), content, corners);
    } else if (isImage(e) || e.isHtml("canvas")) {
      paintImage(s, images_.imageFor(e), content, corners);
    } else if (e.isHtml("iframe")) {
      if (!pen_.isVisible(content)) return;
      pen_.clipped(content, corners, [&] {
        const Rect d = pen_.device(content);
        const float by = pen_.scale() / scale_;
        if (std::abs(by - 1) < 1e-4f) return images_.paintFrame(e, pen_.canvas(), d);
        // The page in there knows nothing of how it is made larger or smaller.
        pen_.canvas().pushTransform({by, 0, 0, by, d.x, d.y});
        images_.paintFrame(e, pen_.canvas(), {0, 0, d.w / by, d.h / by});
        pen_.canvas().pop();
      });
    } else if (b.svg) {
      paintSvg(b, content, corners);
    } else if (e.ns() == dom::Namespace::Html) {
      pen_.fill(content, corners, {128, 128, 128, 40});  // not supported yet
    }
  }

  void paintSvg(const Box& b, const Rect& content, const Corners& corners) {
    const SvgPicture& picture = *b.svg;
    // Only the part that has something in it, and not much more of what cannot be seen.
    Rect part = picture.ink;
    const bool isClipped = b.clipsContents();
    if (isClipped) part = part.intersected({0, 0, picture.width, picture.height});
    const float left = std::floor(part.x), top = std::floor(part.y);
    part = {left, top, std::ceil(part.right()) - left, std::ceil(part.bottom()) - top};
    if (part.empty() || !pen_.isVisible(part.translated(content.x, content.y))) return;
    const Rect d = pen_.device(part.translated(content.x, content.y));
    static constexpr float kMaxSide = 4096;
    const auto size = [](float v) { return static_cast<int>(std::clamp(std::ceil(v), 1.f, kMaxSide)); };
    const ImageInfo image = images_.pictureFor(b.svg, part, size(d.w), size(d.h));
    if (image.id == 0) return;
    const auto draw = [&] { pen_.canvas().drawImage({d, image.id, pen_.alpha(), {}}); };
    isClipped && !corners.areSquare() ? pen_.clipped(content, corners, draw) : draw();
  }

  void paintImage(const ComputedStyle& s, const ImageInfo& info, const Rect& content, const Corners& corners) {
    if (info.id == 0 || content.empty()) return;
    Rect to = content;
    const Term& fit = termsOf(s, Prop::ObjectFit)[0];
    if (!fit.isWord("fill") && info.width > 0 && info.height > 0 && info.proportions() > 0) {
      const float x = content.w / info.width, y = content.h / info.height;
      const float by = fit.isWord("contain") ? std::min(x, y) : fit.isWord("cover") ? std::max(x, y) : fit.isWord("scale-down") ? std::min({1.f, x, y}) : 1;
      to.w = info.width * by;
      to.h = info.height * by;
      const Point p = placeOf(termsOf(s, Prop::ObjectPosition)[0], content.w - to.w, content.h - to.h);
      to.x += p.x;
      to.y += p.y;
    }
    const Rect whole = pen_.device(to), d = pen_.device(to.intersected(content));
    if (d.empty() || whole.empty()) return;
    const bool fills = to.x <= content.x && to.y <= content.y && to.right() >= content.right() && to.bottom() >= content.bottom();
    gfx::DrawImage draw{d, info.id, pen_.alpha(), fills ? pen_.device(corners) : Corners()};
    draw.part = {(d.x - whole.x) / whole.w, (d.y - whole.y) / whole.h, d.w / whole.w, d.h / whole.h};
    draw.isSharp = isWord(s, Prop::ImageRendering, "pixelated") || isWord(s, Prop::ImageRendering, "crisp-edges");
    if (!findImage(draw, info, images_, to.w, to.h, whole)) return;
    if (fills || corners.areSquare()) return pen_.canvas().drawImage(draw);
    pen_.clipped(content, corners, [&] { pen_.canvas().drawImage(draw); });
  }

  // ---- Backgrounds and borders ----

  void paintDecorations(const Placed& box) {
    const Box& b = *box.box;
    if (b.anonymous || isTextOnly_ || b.style->visibility != Visibility::Visible) return;
    if (b.inside == Box::Inside::TableRow || b.inside == Box::Inside::TableGroup || b.inside == Box::Inside::TableColumns) {
      return paintBehindCells(box);
    }
    Rect r = box.rect();
    r.y += b.captionAbove;
    r.h -= b.captionAbove + b.captionBelow;
    // Shadows reach further.
    if (!pen_.isVisible(r) && isInitial(*b.style, Prop::BoxShadow)) return;
    if (b.style->emptyCells == EmptyCells::Hide && b.style->display == Display::TableCell && !b.sharedBorder &&
        b.lines.empty() && b.blocks.empty() && b.floats.empty()) {
      return;
    }
    Decorator::Area area = areaOf(b, r);
    const auto drawText = [&] {
      paintFloats(box);
      paintContents(box);
    };
    if (!b.sharedBorder) return decorate(*b.style, area, drawText, &b != canvasBox_);
    decorator_.shadows(*b.style, area, false);
    if (&b != canvasBox_) decorator_.background(*b.style, area, {});
    decorator_.shadows(*b.style, area, true);
  }

  // Rows and their groups only show where there are cells.
  void paintBehindCells(const Placed& box) {
    const Box& b = *box.box;
    const ComputedStyle& s = *b.style;
    if (s.backgroundColor.a == 0 && isInitial(s, Prop::BackgroundImage)) return;
    if (!b.hasGaps) return decorator_.background(s, areaOf(b, box.rect()), {});
    for (const Box* inner : b.blocks) {
      const Placed child = box.child(*inner);
      if (inner->inside == Box::Inside::TableRow) {
        for (const Box* cell : inner->blocks) {
          pen_.clipped(child.child(*cell).rect(), {}, [&] { decorator_.background(s, areaOf(b, box.rect()), {}); });
        }
      } else {
        // Cells may reach below their row.
        const Rect r = child.rect();
        Rect all = box.rect();
        all.h = std::max(all.h, r.bottom() - all.y);
        pen_.clipped(r, {}, [&] { decorator_.background(s, areaOf(b, all), {}); });
      }
    }
  }

  // The borders between the cells of a table.
  void paintEdges(const Placed& box) {
    if (box.box->style->visibility != Visibility::Visible || isTextOnly_) return;
    for (const TableGrid::Edge& e : box.box->table->edges) {
      const Rect r = e.rect.translated(box.x, box.y);
      if (!pen_.isVisible(r)) continue;
      Rect d = pen_.device(r);
      (e.isHorizontal ? d.h : d.w) = pen_.thickness(e.side.width);
      BorderSide side = e.side;
      // These look the same from both sides.
      if (side.style == BorderStyle::Inset) side.style = BorderStyle::Ridge;
      if (side.style == BorderStyle::Outset) side.style = BorderStyle::Groove;
      decorator_.side(side, d, e.isHorizontal, true);
    }
  }

  Pen pen_;
  Decorator decorator_;
  const float scale_, scrollX_, scrollY_;
  const Rect visible_;  // in page coordinates
  const Box* const canvasBox_;
  ImageProvider& images_;
  const Focus focus_;
  bool isTextOnly_ = false;  // draws only text, as a mask
};

}  // namespace

void Layout::paint(gfx::Canvas& canvas, float scrollX, float scrollY, ImageProvider& images,
                   const Focus& focus, bool hasPaper) const {
  if (hasPaper) {
    canvas.fillRect({0, 0, viewport_.width * viewport_.scale, viewport_.height * viewport_.scale}, {255, 255, 255, 255});
  }
  PagePainter painter(canvas, viewport_, scrollX, scrollY, canvasBox_, images, focus);
  if (root_) painter.run(*root_);
  if (focus.caret) painter.paintCaretAt(*focus.caret, focus.caretColor);
  if (overlay_) painter.overlay(*overlay_, maxListScroll_);
  if (const auto thumb = pageThumb(scrollY)) painter.scrollbar(*thumb);
}

}  // namespace twb::layout
