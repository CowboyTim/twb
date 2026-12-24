#include <cmath>
#include <functional>

#include "dom/forms.h"
#include "layout/control_text.h"
#include "layout/layout.h"
#include "layout/placed.h"

namespace twb::layout {

using namespace css;
using gfx::Color;
using gfx::Rect;

namespace {

// Text may stick out of its box, by accents or slanted letters for example.
constexpr float kInkMargin = 32;
// Keeps device coordinates in the range that the GPU process accepts.
constexpr float kFarAway = 1 << 17;

float bounded(float v) {
  if (!(v > -kFarAway)) return -kFarAway;  // also for NaN
  return std::min(v, kFarAway);
}

Color shade(Color c, float factor) {
  const auto one = [&](uint8_t v) { return static_cast<uint8_t>(std::min(255.f, static_cast<float>(v) * factor)); };
  return {one(c.r), one(c.g), one(c.b), c.a};
}

float cornerRadius(const Box& box, const Rect& r) {
  const auto& radii = box.style->borderRadius;
  // Corners that differ are not supported, and shown square.
  for (int i = 1; i < 4; ++i) {
    if (!(radii[i] == radii[0])) return 0;
  }
  const float side = std::min(r.w, r.h);
  return std::clamp(radii[0].resolve(side), 0.f, side / 2);
}

class PagePainter {
 public:
  PagePainter(gfx::Canvas& canvas, const Viewport& viewport, float scrollX, float scrollY,
              const Box* canvasBox, ImageProvider& images, const Focus& focus)
      : canvas_(canvas),
        scale_(viewport.scale),
        scrollX_(scrollX),
        scrollY_(scrollY),
        visible_{scrollX, scrollY, viewport.width, viewport.height},
        canvasBox_(canvasBox),
        images_(images),
        focus_(focus) {}

  void run(const Box& root) {
    if (canvasBox_) {
      const ComputedStyle& s = *canvasBox_->style;
      fill(visible_, 0, s.backgroundColor);
      paintBackgroundImage(s, visible_, {root.x, root.y, root.width, root.height}, 0);
    }
    paintBox({&root, root.x, root.y}, true);
  }

  // A list or message on top of everything.
  void overlay(const Box& box, float maxScroll) {
    const Rect r{box.x, box.y, box.width, box.height};
    fill({r.x - 1, r.y, r.w + 2, r.h + 3}, 3, {0, 0, 0, 40});
    const Placed placed{&box, box.x, box.y};
    paintDecorations(placed);
    clipped(Rect{r.x + 1, r.y + 1, r.w - 2, r.h - 2}, [&] {
      paintBlocks(placed);
      paintContents(placed);
      if (maxScroll <= 0 || box.blocks.empty()) return;
      const float length = std::max(16.f, r.h * r.h / (r.h + maxScroll));
      const float at = std::clamp((box.borderWidth.top - box.blocks.front()->y) / maxScroll, 0.f, 1.f);
      fill({r.right() - 8, r.y + 2 + (r.h - length - 4) * at, 5, length}, 2.5f, {0, 0, 0, 110});
    });
  }

  // Around what has the focus, if it was reached with the keyboard.
  void focusRing(const Rect& around) {
    const Rect r{around.x - 2, around.y - 2, around.w + 4, around.h + 4};
    canvas_.strokeRect(device(r), 3 * scale_, std::max(1.f, std::round(2 * scale_)), Color::rgb(0x0060DF));
  }

  void scrollbar(float pageHeight) {
    if (pageHeight <= visible_.h + 0.5f || visible_.h < 40) return;
    const float length = std::max(24.f, visible_.h * visible_.h / pageHeight);
    const float travel = visible_.h - length - 4;
    const float at = std::clamp(scrollY_ / (pageHeight - visible_.h), 0.f, 1.f);
    fill({visible_.right() - 9, visible_.y + 2 + travel * at, 7, length}, 3.5f, {0, 0, 0, 110});
  }

 private:
  // ---- Primitives, in page coordinates ----

  float deviceX(float x) const { return bounded(std::round((x - scrollX_) * scale_)); }
  float deviceY(float y) const { return bounded(std::round((y - scrollY_) * scale_)); }
  // Edges are moved to whole pixels, so that neighbours neither overlap nor gape.
  Rect device(const Rect& r) const {
    const float x = deviceX(r.x), y = deviceY(r.y);
    return {x, y, std::max(0.f, deviceX(r.right()) - x), std::max(0.f, deviceY(r.bottom()) - y)};
  }
  // Borders and lines never vanish, and are as thick everywhere.
  float deviceThickness(float width) const {
    return width <= 0 ? 0 : std::min(kFarAway, std::max(1.f, std::floor(width * scale_)));
  }

  Color faded(Color c) const {
    c.a = static_cast<uint8_t>(std::lround(static_cast<float>(c.a) * opacity_));
    return c;
  }

  void fillDevice(const Rect& r, float radius, Color c) {
    c = faded(c);
    if (c.a == 0 || r.empty()) return;
    canvas_.fillRoundedRect(r, radius, c);
  }
  void fill(const Rect& r, float radius, Color c) { fillDevice(device(r), radius * scale_, c); }

  bool isVisible(const Rect& r) const {
    return r.right() + kInkMargin > visible_.x && r.x - kInkMargin < visible_.right() &&
           r.bottom() + kInkMargin > visible_.y && r.y - kInkMargin < visible_.bottom();
  }

  template <typename Draw>
  void clipped(const std::optional<Rect>& clip, Draw draw) {
    if (!clip) return draw();
    const Rect d = device(*clip);
    if (d.empty()) return;
    canvas_.pushClip(d);
    draw();
    canvas_.popClip();
  }

  // ---- Boxes ----

  // Everything in the box, in the order of CSS 2.1 appendix E. Layers are
  // drawn by the stacking context that they belong to.
  void paintBox(const Placed& box, bool ownsLayers) {
    const float before = opacity_;
    opacity_ *= std::clamp(box.box->style->opacity, 0.f, 1.f);
    if (box.box->anonymous) opacity_ = before;
    if (opacity_ > 0) {
      std::vector<Layer> layers;
      if (ownsLayers) layers = layersIn(box, scrollX_, scrollY_);
      paintDecorations(box);
      auto layer = layers.begin();
      for (; layer != layers.end() && layer->z < 0; ++layer) paintLayer(*layer);
      clipped(box.clip(), [&] {
        paintBlocks(box);
        paintFloats(box);
        paintContents(box);
      });
      for (; layer != layers.end(); ++layer) paintLayer(*layer);
    }
    opacity_ = before;
  }

  void paintLayer(const Layer& layer) {
    if (!isVisible(layer.placed.overflow()) && !isStackingContext(*layer.placed.box)) return;
    clipped(layer.clip, [&] { paintBox(layer.placed, isStackingContext(*layer.placed.box)); });
  }

  // Runs visit(child) for the blocks inside that are drawn as part of this one.
  template <typename Visit>
  void eachBlock(const Placed& box, Visit visit) {
    for (const Box* b : box.box->blocks) {
      const Placed child = box.child(*b);
      if (isLayer(*b) || !isVisible(child.overflow())) continue;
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
      if (!isLayer(*b) && isVisible(child.overflow())) paintBox(child, false);
    }
    eachBlock(box, [&](const Placed& child) { clipped(child.clip(), [&] { paintFloats(child); }); });
  }

  void paintContents(const Placed& box) {
    const Box& b = *box.box;
    if (b.kind == Box::Kind::Replaced) paintReplaced(box);
    if (b.markerFragment) paintMarker(box);
    const dom::Element* e = b.anonymous || b.kind != Box::Kind::Block ? nullptr : dom::asElement(b.node);
    const bool isShown = e && e->ns() == dom::Namespace::Html && b.style->visibility == Visibility::Visible;
    const bool isEdited = isShown && e == focus_.element && dom::isTextControl(*e);
    if (isEdited) paintSelection(box, *e);
    if (isShown) paintControl(box, *e);
    for (const Line& line : b.lines) {
      for (const Fragment& f : line.fragments) paintFragment(box, f);
    }
    if (isEdited) paintCaret(box, *e);
    eachBlock(box, [&](const Placed& child) { clipped(child.clip(), [&] { paintContents(child); }); });
  }

  // ---- Form controls ----

  void paintSelection(const Placed& box, const dom::Element& e) {
    const dom::ControlState* s = e.controlState();
    if (!s || s->selectionStart >= s->selectionEnd) return;
    eachSelected(box, s->selectionStart, s->selectionEnd, [&](const Rect& r) { fill(r, 0, {0, 117, 255, 90}); });
  }

  void paintCaret(const Placed& box, const dom::Element& e) {
    const dom::ControlState* s = e.controlState();
    if (!dom::isEditable(e) || (s && s->selectionStart != s->selectionEnd)) return;
    const Rect r = caretIn(box, s ? s->selectionEnd : 0);
    Rect d = device(r);
    d.w = std::max(1.f, std::round(scale_));
    fillDevice(d, 0, box.box->style->color);
  }

  // A line made of dots, in parts of the rectangle.
  void stroke(const Rect& in, std::initializer_list<std::pair<float, float>> points, float width, Color c) {
    auto from = points.begin();
    for (auto to = from + 1; to != points.end(); from = to++) {
      const float dx = (to->first - from->first) * in.w, dy = (to->second - from->second) * in.h;
      const int steps = std::max(1, static_cast<int>(std::hypot(dx, dy) * scale_ * 2));
      for (int i = 0; i <= steps; ++i) {
        const float t = static_cast<float>(i) / static_cast<float>(steps), size = width * scale_;
        const float x = (in.x + from->first * in.w + dx * t - scrollX_) * scale_;
        const float y = (in.y + from->second * in.h + dy * t - scrollY_) * scale_;
        fillDevice({bounded(x - size / 2), bounded(y - size / 2), size, size}, size / 2, c);
      }
    }
  }

  void paintControl(const Placed& box, const dom::Element& e) {
    const Box& b = *box.box;
    const bool hasLook = b.style->appearance != Appearance::None;
    const Rect inner{box.x + b.contentX(), box.y + b.contentY(), b.contentWidth(), std::max(0.f, b.height - b.verticalEdges())};
    const Color accent = Color::rgb(0x0075FF), gray = Color::rgb(0x767676);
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
      return fill(part, 0, e.isHtml("meter") ? Color::rgb(0x107C10) : accent);
    }
    if (!e.isHtml("input")) return;
    switch (dom::inputType(e)) {
      case dom::InputType::Checkbox:
        if (!hasLook) return;
        if (e.controlState() && e.controlState()->isIndeterminate) {
          return fill({inner.x + inner.w * 0.2f, inner.y + inner.h / 2 - 1, inner.w * 0.6f, 2}, 0, Color::rgb(0xFFFFFF));
        }
        if (dom::isChecked(e)) stroke(inner, {{0.2f, 0.52f}, {0.42f, 0.75f}, {0.82f, 0.25f}}, 1.8f, dom::isDisabled(e) ? gray : Color::rgb(0xFFFFFF));
        return;
      case dom::InputType::Radio:
        if (hasLook && dom::isChecked(e)) {
          const float size = std::min(inner.w, inner.h) * 0.45f;
          fill({inner.x + (inner.w - size) / 2, inner.y + (inner.h - size) / 2, size, size}, size / 2, dom::isDisabled(e) ? gray : Color::rgb(0xFFFFFF));
        }
        return;
      case dom::InputType::Range: {
        if (!hasLook) return;
        const float at = static_cast<float>(dom::rangePosition(e)) * std::max(0.f, inner.w - 14);
        const float y = inner.y + inner.h / 2;
        fill({inner.x, y - 2, inner.w, 4}, 2, Color::rgb(0xC9CDD2));
        fill({inner.x, y - 2, at + 7, 4}, 2, dom::isDisabled(e) ? gray : accent);
        return fill({inner.x + at, y - 7, 14, 14}, 7, dom::isDisabled(e) ? gray : accent);
      }
      case dom::InputType::Color: {
        const std::string value = dom::valueOf(e);  // always #rrggbb
        fill(inner, 0, Color::rgb(static_cast<uint32_t>(std::strtoul(value.c_str() + 1, nullptr, 16))));
        return;
      }
      default: return;
    }
  }

  void paintFragment(const Placed& box, const Fragment& f) {
    if (f.kind == Fragment::Kind::Atomic) {
      const Placed child = box.child(*f.box);
      if (!isLayer(*f.box) && isVisible(child.overflow())) paintBox(child, false);
      return;
    }
    const Rect r = f.rect.translated(box.x, box.y);
    if (!isVisible(r) || f.box->style->visibility != Visibility::Visible) return;
    if (f.kind == Fragment::Kind::InlineBox) {
      paintBackground(*f.box, r);
      paintBorders(*f.box, r, f.first, f.last);
    } else {
      paintText(*f.box, f, r, box.y + f.baseline);
    }
  }

  void paintText(const Box& box, const Fragment& f, const Rect& r, float baseline) {
    const ComputedStyle& s = *box.style;
    const gfx::Font& font = *f.font;
    const float y = (baseline - scrollY_) * scale_;
    const auto line = [&](float offset, Color c) {
      const float h = std::max(1.f, std::round(font.underlineThickness(s.fontSize) * scale_));
      Rect d = device(r);
      d.y = bounded(std::round(y + offset * scale_));
      d.h = h;
      fillDevice(d, 0, c);
    };
    for (const TextDecoration& d : box.decorations) {
      if (d.underline) line(font.underlinePosition(s.fontSize), d.color);
      if (d.overline) line(-font.ascent(s.fontSize), d.color);
    }
    const Color color = faded(s.color);
    if (color.a > 0) {
      canvas_.drawText(font, s.fontSize, (r.x - scrollX_) * scale_, y, color, f.shaped, scale_);
    }
    for (const TextDecoration& d : box.decorations) {
      if (d.lineThrough) line(-font.xHeight(s.fontSize) / 2, d.color);
    }
  }

  void paintMarker(const Placed& box) {
    const Box& b = *box.box;
    if (b.style->visibility != Visibility::Visible) return;
    const Fragment& f = *b.markerFragment;
    const Rect r = f.rect.translated(box.x, box.y);
    if (f.font) {
      const Color color = faded(b.style->color);
      canvas_.drawText(*f.font, b.style->fontSize, (r.x - scrollX_) * scale_,
                       (box.y + f.baseline - scrollY_) * scale_, color, f.shaped, scale_);
      return;
    }
    Rect d = device(r);
    d.h = d.w;
    const Color c = b.style->color;
    if (b.style->listStyleType == ListStyleType::Square) {
      fillDevice(d, 0, c);
    } else if (b.style->listStyleType == ListStyleType::Circle) {
      canvas_.strokeRect(d, d.w / 2, std::max(1.f, scale_), faded(c));
    } else {
      fillDevice(d, d.w / 2, c);
    }
  }

  void paintReplaced(const Placed& box) {
    const Box& b = *box.box;
    if (b.style->visibility != Visibility::Visible) return;
    const Rect content{box.x + b.contentX(), box.y + b.contentY(), b.contentWidth(),
                       std::max(0.f, b.height - b.verticalEdges())};
    const dom::Element& e = *dom::asElement(b.node);
    if (isImage(e)) {
      const ImageInfo info = images_.imageFor(e);
      const Rect d = device(content);
      if (info.id == 0 || d.empty()) return;
      const float inset = std::max(b.contentX(), b.contentY());
      const float radius = std::max(0.f, cornerRadius(b, box.rect()) - inset);
      canvas_.drawImage({d, info.id, faded({}).a, radius * scale_, {}});
    } else if (e.isHtml("iframe")) {
      if (isVisible(content)) clipped(content, [&] { images_.paintFrame(e, canvas_, device(content)); });
    } else if (e.ns() == dom::Namespace::Html) {
      fill(content, 0, {128, 128, 128, 40});  // not supported yet
    }
  }

  // ---- Backgrounds and borders ----

  void paintDecorations(const Placed& box) {
    const Box& b = *box.box;
    if (b.anonymous || b.style->visibility != Visibility::Visible || !isVisible(box.rect())) return;
    if (b.inside == Box::Inside::TableRow || b.inside == Box::Inside::TableGroup || b.inside == Box::Inside::TableColumns) {
      return paintBehindCells(box);
    }
    Rect r = box.rect();
    r.y += b.captionAbove;
    r.h -= b.captionAbove + b.captionBelow;
    if (b.style->emptyCells == EmptyCells::Hide && b.style->display == Display::TableCell && !b.sharedBorder &&
        b.lines.empty() && b.blocks.empty() && b.floats.empty()) {
      return;
    }
    if (&b != canvasBox_) paintBackground(b, r);
    if (!b.sharedBorder) paintBorders(b, r, true, true);
  }

  // Rows and their groups only show where there are cells.
  void paintBehindCells(const Placed& box) {
    const Box& b = *box.box;
    if (b.style->backgroundColor.a == 0 && b.style->backgroundImage.empty()) return;
    if (!b.hasGaps) return paintBackground(b, box.rect());
    for (const Box* inner : b.blocks) {
      const Placed child = box.child(*inner);
      if (inner->inside == Box::Inside::TableRow) {
        for (const Box* cell : inner->blocks) {
          clipped(child.child(*cell).rect(), [&] { paintBackground(b, box.rect()); });
        }
      } else {
        // Cells may reach below their row.
        const Rect r = child.rect();
        Rect all = box.rect();
        all.h = std::max(all.h, r.bottom() - all.y);
        clipped(r, [&] { paintBackground(b, all); });
      }
    }
  }

  // The borders between the cells of a table.
  void paintEdges(const Placed& box) {
    if (box.box->style->visibility != Visibility::Visible) return;
    for (const TableGrid::Edge& e : box.box->table->edges) {
      Rect r = e.rect.translated(box.x, box.y);
      if (!isVisible(r)) continue;
      Rect d = device(r);
      (e.isHorizontal ? d.h : d.w) = deviceThickness(e.side.width);
      BorderSide side = e.side;
      // These look the same from both sides.
      if (side.style == BorderStyle::Inset) side.style = BorderStyle::Ridge;
      if (side.style == BorderStyle::Outset) side.style = BorderStyle::Groove;
      paintSide(side, d, e.isHorizontal, true);
    }
  }

  void paintBackground(const Box& box, const Rect& r) {
    const ComputedStyle& s = *box.style;
    const float radius = cornerRadius(box, r);
    fill(r, radius, s.backgroundColor);
    const auto& w = box.borderWidth;
    paintBackgroundImage(s, r, {r.x + w.left, r.y + w.top, r.w - w.left - w.right,
                                r.h - w.top - w.bottom}, radius);
  }

  // Covers `area` with tiles, the first of which is at the start of `origin`.
  void paintBackgroundImage(const ComputedStyle& s, const Rect& area, const Rect& origin,
                            float radius) {
    if (s.backgroundImage.empty()) return;
    const ImageInfo info = images_.backgroundFor(s.backgroundImage);
    if (info.id == 0 || info.width <= 0 || info.height <= 0) return;
    const Rect tile{origin.x, origin.y, info.width, info.height};
    Rect r = area;
    if (s.backgroundRepeat == BackgroundRepeat::NoRepeat || s.backgroundRepeat == BackgroundRepeat::RepeatY) {
      r = r.intersected({tile.x, r.y, tile.w, r.h});
    }
    if (s.backgroundRepeat == BackgroundRepeat::NoRepeat || s.backgroundRepeat == BackgroundRepeat::RepeatX) {
      r = r.intersected({r.x, tile.y, r.w, tile.h});
    }
    const Rect d = device(r);
    if (d.empty()) return;
    Rect t = device(tile);
    t.w = std::max(1.f, std::round(tile.w * scale_));
    t.h = std::max(1.f, std::round(tile.h * scale_));
    canvas_.drawImage({d, info.id, faded({}).a, radius * scale_, t});
  }

  void paintBorders(const Box& box, const Rect& r, bool hasLeft, bool hasRight) {
    const auto& border = box.style->border;
    const BorderSide sides[4] = {border.top, border.right, border.bottom, border.left};
    const auto same = [](const BorderSide& a, const BorderSide& b) {
      return a.width == b.width && a.style == b.style && a.color.r == b.color.r &&
             a.color.g == b.color.g && a.color.b == b.color.b && a.color.a == b.color.a;
    };
    const Rect d = device(r);
    if (hasLeft && hasRight && sides[0].style == BorderStyle::Solid && same(sides[0], sides[1]) &&
        same(sides[0], sides[2]) && same(sides[0], sides[3])) {
      const Color c = faded(sides[0].color);
      const float t = deviceThickness(sides[0].width);
      if (t > 0 && c.a > 0 && !d.empty()) canvas_.strokeRect(d, cornerRadius(box, r) * scale_, t, c);
      return;
    }
    const float top = std::min(d.h, deviceThickness(sides[0].width));
    const float bottom = std::min(d.h - top, deviceThickness(sides[2].width));
    const float left = hasLeft ? std::min(d.w, deviceThickness(sides[3].width)) : 0;
    const float right = hasRight ? std::min(d.w - left, deviceThickness(sides[1].width)) : 0;
    const float middle = d.h - top - bottom;
    paintSide(sides[0], {d.x, d.y, d.w, top}, true, true);
    paintSide(sides[2], {d.x, d.bottom() - bottom, d.w, bottom}, true, false);
    paintSide(sides[3], {d.x, d.y + top, left, middle}, false, true);
    paintSide(sides[1], {d.right() - right, d.y + top, right, middle}, false, false);
  }

  void paintSide(const BorderSide& side, const Rect& r, bool horizontal, bool topLeft) {
    if (r.empty()) return;
    const float thickness = horizontal ? r.h : r.w;
    const auto strip = [&](float from, float size, Color c) {
      fillDevice(horizontal ? Rect{r.x, r.y + from, r.w, size} : Rect{r.x + from, r.y, size, r.h}, 0, c);
    };
    switch (side.style) {
      case BorderStyle::None:
      case BorderStyle::Hidden:
        return;
      case BorderStyle::Solid:
        return fillDevice(r, 0, side.color);
      case BorderStyle::Double: {
        const float line = std::max(1.f, std::round(thickness / 3));
        if (thickness < 3) return fillDevice(r, 0, side.color);
        strip(0, line, side.color);
        return strip(thickness - line, line, side.color);
      }
      case BorderStyle::Inset:
        return fillDevice(r, 0, topLeft ? shade(side.color, 0.6f) : side.color);
      case BorderStyle::Outset:
        return fillDevice(r, 0, topLeft ? side.color : shade(side.color, 0.6f));
      case BorderStyle::Groove:
      case BorderStyle::Ridge: {
        const float half = std::ceil(thickness / 2);
        const bool darkFirst = (side.style == BorderStyle::Groove) == topLeft;
        strip(0, half, darkFirst ? shade(side.color, 0.6f) : side.color);
        return strip(half, thickness - half, darkFirst ? side.color : shade(side.color, 0.6f));
      }
      case BorderStyle::Dashed:
      case BorderStyle::Dotted: {
        const bool dotted = side.style == BorderStyle::Dotted;
        const float dash = dotted ? thickness : 3 * thickness;
        const float start = horizontal ? r.x : r.y;
        const float length = horizontal ? r.w : r.h;
        // An odd number of dashes and gaps, to end with a dash.
        const float count = 2 * std::floor((length / dash + 1) / 2) - 1;
        const float step = count > 1 ? (length - dash) / (count - 1) * 2 : length;
        const float limit = (horizontal ? visible_.w : visible_.h) * scale_;
        const float skipped = std::max(0.f, std::floor(-start / step));
        for (float at = skipped * step; at < length && start + at < limit; at += step) {
          const float size = std::min(dash, length - at);
          fillDevice(horizontal ? Rect{start + at, r.y, size, r.h} : Rect{r.x, start + at, r.w, size},
                     dotted && thickness > 2 ? thickness / 2 : 0, side.color);
        }
        return;
      }
    }
  }

  gfx::Canvas& canvas_;
  const float scale_, scrollX_, scrollY_;
  const Rect visible_;  // in page coordinates
  const Box* const canvasBox_;
  ImageProvider& images_;
  const Focus focus_;
  float opacity_ = 1;
};

}  // namespace

void Layout::paint(gfx::Canvas& canvas, float scrollX, float scrollY, ImageProvider& images,
                   const Focus& focus, bool hasPaper) const {
  if (hasPaper) {
    canvas.fillRect({0, 0, viewport_.width * viewport_.scale, viewport_.height * viewport_.scale}, {255, 255, 255, 255});
  }
  PagePainter painter(canvas, viewport_, scrollX, scrollY, canvasBox_, images, focus);
  if (root_) painter.run(*root_);
  if (focus.element && focus.showsRing) {
    if (const Found* f = find(*focus.element)) {
      Rect r = f->rect;
      if (f->isFixed) r = r.translated(scrollX, scrollY);
      painter.focusRing(r);
    }
  }
  if (overlay_) painter.overlay(*overlay_, maxListScroll_);
  painter.scrollbar(height_);
}

}  // namespace twb::layout
