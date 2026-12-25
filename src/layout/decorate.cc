#include "layout/decorate.h"

#include <algorithm>
#include <cmath>
#include <numbers>

#include "css/properties.h"

namespace twb::layout {

using namespace css;
using gfx::Color;
using gfx::Corners;
using gfx::Rect;
using gfx::Widths;
using Kind = Term::Kind;

namespace {

Color shade(Color c, float factor) {
  const auto one = [&](uint8_t v) { return static_cast<uint8_t>(std::min(255.f, static_cast<float>(v) * factor)); };
  return {one(c.r), one(c.g), one(c.b), c.a};
}

// The values of a property for each of several layers, which are repeated if there are too few.
class PerLayer {
 public:
  PerLayer(const ComputedStyle& s, Prop prop) : layers_(layersOf(termsOf(s, prop))) {}
  std::span<const Term> operator[](size_t i) const { return layers_[i % layers_.size()]; }
  size_t size() const { return layers_.size(); }

 private:
  std::vector<std::span<const Term>> layers_;
};

Rect inset(const Rect& r, const Edges<float>& e) {
  return {r.x + e.left, r.y + e.top, std::max(0.f, r.w - e.left - e.right), std::max(0.f, r.h - e.top - e.bottom)};
}
Rect inset(const Rect& r, const Widths& e) {
  return {r.x + e.left, r.y + e.top, std::max(0.f, r.w - e.left - e.right), std::max(0.f, r.h - e.top - e.bottom)};
}

// How an image is repeated in one direction.
struct Axis {
  float start = 0, size = 0, step = 0;
  bool repeats = false;
};

Axis axisFor(const Term& how, float start, float size, float origin, float room) {
  if (how.isWord("no-repeat")) return {start, size, size, false};
  if (how.isWord("space")) {
    const float n = std::floor(room / size + 0.001f);
    if (n < 2) return {start, size, size, false};
    return {origin, size, size + (room - n * size) / (n - 1), true};
  }
  return {start, size, size, true};
}

}  // namespace

Corners Decorator::cornersFor(const ComputedStyle& s, const Area& a) const {
  Corners c = cornersOf(s, a.border.w, a.border.h);
  if (!a.hasLeft) c.x[0] = c.y[0] = c.x[3] = c.y[3] = 0;
  if (!a.hasRight) c.x[1] = c.y[1] = c.x[2] = c.y[2] = 0;
  return c;
}

Decorator::Shape Decorator::shapeFor(const Term& word, const ComputedStyle& s, const Area& a) const {
  Shape out{a.border, cornersFor(s, a)};
  const auto shrink = [&](const Edges<float>& e) {
    out.rect = inset(out.rect, e);
    out.corners = out.corners.inside(e.top, e.right, e.bottom, e.left);
  };
  const bool isContent = word.isWord("content-box") || word.isWord("fill-box");
  if (isContent || word.isWord("padding-box")) shrink(a.widths);
  if (isContent) shrink(a.padding);
  return out;
}

Decorator::Image Decorator::imageFor(const Term& term) {
  Image out;
  const ImageChoice choice = imageOf(term, pen_.scale());
  if (!choice.image) return out;
  if (choice.image->is(Kind::Url)) {
    out.info = images_.backgroundFor(choice.image->text);
    out.info.width /= choice.density;
    out.info.height /= choice.density;
  } else if (choice.image->text.ends_with("gradient")) {
    out.gradient = choice.image;
  }
  return out;
}

// ---- Images and gradients ----

// `tile` is where the image is, `rect` what is covered with it.
void Decorator::drawImage(const ComputedStyle& s, const Image& image, const Rect& tile, const Rect& rect, const Corners& corners, bool repeats, bool isRound) {
  const Rect d = pen_.device(rect);
  if (d.empty() || pen_.alpha() == 0) return;
  Rect t = repeats ? pen_.unsnapped(tile) : pen_.device(tile);
  if (repeats && pen_.state().isExact) {
    t.x = std::round(t.x);
    t.y = std::round(t.y);
    if (isRound) {
      t.w = std::max(1.f, std::round(t.w));
      t.h = std::max(1.f, std::round(t.h));
    }
  }
  if (t.empty()) return;
  if (image.gradient) {
    auto g = gradientOf(*image.gradient, t.w / pen_.scale(), t.h / pen_.scale(), s.color);
    if (!g) return;
    const float k = pen_.scale();
    g->x = g->x * k + t.x;
    g->y = g->y * k + t.y;
    if (g->kind == gfx::Gradient::Kind::Linear) {
      g->x2 = g->x2 * k + t.x;
      g->y2 = g->y2 * k + t.y;
    } else if (g->kind == gfx::Gradient::Kind::Radial) {
      g->x2 *= k;
      g->y2 *= k;
    }
    for (float* v : {&g->x, &g->y, &g->x2, &g->y2}) *v = Pen::bounded(*v);
    pen_.canvas().fillGradient({d, pen_.device(corners), std::move(*g), pen_.alpha(), repeats ? t : Rect{}});
    return;
  }
  gfx::DrawImage draw{d, image.info.id, pen_.alpha(), pen_.device(corners)};
  draw.isSharp = isWord(s, Prop::ImageRendering, "pixelated") || isWord(s, Prop::ImageRendering, "crisp-edges");
  if (repeats) {
    draw.tile = t;
  } else {
    draw.part = {(d.x - t.x) / t.w, (d.y - t.y) / t.h, d.w / t.w, d.h / t.h};
  }
  if (findImage(draw, image.info, images_, tile.w, tile.h, t)) pen_.canvas().drawImage(draw);
}

void Decorator::drawTiles(const ComputedStyle& s, const Image& image, const Tiles& t) {
  if (t.clip.empty() || t.origin.empty() || !pen_.isVisible(t.clip)) return;
  // How large it is.
  // https://drafts.csswg.org/css-images/#default-sizing
  const bool isGradient = image.gradient != nullptr, hasNaturalW = !isGradient && image.info.hasWidth, hasNaturalH = !isGradient && image.info.hasHeight;
  const float ratio = isGradient ? 0 : image.info.proportions();
  const float naturalW = hasNaturalW ? image.info.width : hasNaturalH && ratio > 0 ? image.info.height * ratio : t.origin.w;
  const float naturalH = hasNaturalH ? image.info.height : ratio > 0 ? naturalW / ratio : t.origin.h;
  float w = naturalW, h = naturalH;
  const Term& first = t.size[0];
  if ((first.isWord("cover") || first.isWord("contain")) && ratio <= 0) {
    w = t.origin.w;
    h = t.origin.h;
  } else if (first.isWord("cover") || first.isWord("contain") || (!hasNaturalW && !hasNaturalH && ratio > 0 && first.isWord("auto") && (t.size.size() < 2 || t.size[1].isWord("auto")))) {
    const float x = t.origin.w / naturalW, y = t.origin.h / naturalH, by = first.isWord("cover") ? std::max(x, y) : std::min(x, y);
    w *= by;
    h *= by;
  } else {
    const bool hasW = first.is(Kind::Length), hasH = t.size.size() > 1 && t.size[1].is(Kind::Length);
    if (hasW) w = std::max(0.f, first.toLength().resolve(t.origin.w));
    if (hasH) h = std::max(0.f, t.size[1].toLength().resolve(t.origin.h));
    if (hasW && !hasH && ratio > 0) h = w / ratio;
    if (hasH && !hasW && ratio > 0) w = h * ratio;
  }
  static const Term kRepeat = Term::word("repeat"), kNoRepeat = Term::word("no-repeat");
  const Term& how = t.repeat[0];
  const bool isOneWay = how.isWord("repeat-x") || how.isWord("repeat-y");
  const Term& across = isOneWay ? (how.isWord("repeat-x") ? kRepeat : kNoRepeat) : how;
  const Term& down = isOneWay ? (how.isWord("repeat-y") ? kRepeat : kNoRepeat) : t.repeat.size() > 1 ? t.repeat[1] : how;
  const auto rounded = [](float room, float size) { return size > 0 ? room / std::max(1.f, std::round(room / size)) : size; };
  if (across.isWord("round")) w = rounded(t.origin.w, w);
  if (down.isWord("round")) h = rounded(t.origin.h, h);
  if (!(w * pen_.scale() > 0.01f && h * pen_.scale() > 0.01f)) return;
  const float x = t.origin.x + t.x->toLength().resolve(t.origin.w - w), y = t.origin.y + t.y->toLength().resolve(t.origin.h - h);
  const Axis ax = axisFor(across, x, w, t.origin.x, t.origin.w), ay = axisFor(down, y, h, t.origin.y, t.origin.h);

  const auto draw = [&](const Corners& corners) {
    // Which copies are visible, where they have to be drawn one by one.
    const Rect visible = t.clip.intersected(pen_.state().view);
    const auto range = [](const Axis& a, float from, float to, float& begin, float& count) {
      begin = 0;
      count = 1;
      if (!a.repeats || a.step <= a.size * 1.0001f) return;
      begin = std::floor((from - a.start) / a.step);
      count = std::clamp(std::floor((to - a.start) / a.step) - begin + 1, 0.f, 200.f);
    };
    float firstX, countX, firstY, countY;
    range(ax, visible.x, visible.right(), firstX, countX);
    range(ay, visible.y, visible.bottom(), firstY, countY);
    const bool hasGapsX = ax.step > ax.size * 1.0001f, hasGapsY = ay.step > ay.size * 1.0001f;
    for (float j = 0; j < countY; ++j) {
      for (float i = 0; i < countX; ++i) {
        const Rect tile{ax.start + (firstX + i) * ax.step, ay.start + (firstY + j) * ay.step, w, h};
        Rect r = t.clip;
        const bool fillsX = ax.repeats && !hasGapsX && !(tile.x <= r.x && tile.right() >= r.right());
        const bool fillsY = ay.repeats && !hasGapsY && !(tile.y <= r.y && tile.bottom() >= r.bottom());
        if (!fillsX) r = r.intersected({tile.x, r.y, tile.w, r.h});
        if (!fillsY) r = r.intersected({r.x, tile.y, r.w, tile.h});
        if (r.empty()) continue;
        drawImage(s, image, tile, r, corners, fillsX || fillsY, w == naturalW && h == naturalH);
      }
    }
  };
  const bool coversX = ax.repeats ? ax.step <= ax.size : x <= t.clip.x && x + w >= t.clip.right();
  const bool coversY = ay.repeats ? ay.step <= ay.size : y <= t.clip.y && y + h >= t.clip.bottom();
  if (t.corners.areSquare() || (coversX && coversY)) return draw(t.corners);
  pen_.clipped(t.clip, t.corners, [&] { draw({}); });
}

void Decorator::background(const ComputedStyle& s, const Area& a, const std::function<void()>& drawText) {
  const bool hasImages = !isInitial(s, Prop::BackgroundImage);
  if (s.backgroundColor.a == 0 && !hasImages) return;
  const auto shapeOf = [&](const Term& word) { return a.everywhere ? Shape{*a.everywhere, {}} : shapeFor(word, s, a); };
  if (!hasImages && isInitial(s, Prop::BackgroundClip)) {
    const Shape shape = shapeOf(termsOf(s, Prop::BackgroundClip)[0]);
    return pen_.fill(shape.rect, shape.corners, s.backgroundColor);
  }
  const PerLayer images(s, Prop::BackgroundImage), clips(s, Prop::BackgroundClip), origins(s, Prop::BackgroundOrigin), sizes(s, Prop::BackgroundSize),
      repeats(s, Prop::BackgroundRepeat), xs(s, Prop::BackgroundPositionX), ys(s, Prop::BackgroundPositionY), attachments(s, Prop::BackgroundAttachment),
      blends(s, Prop::BackgroundBlendMode);
  const bool blendsAny = !isInitial(s, Prop::BackgroundBlendMode);
  // One of them, below which nothing of the box is drawn yet.
  const auto drawAll = [&](bool isInText) {
    const auto& lowest = clips[images.size() - 1][0];
    if (lowest.isWord("text") == isInText) {
      const Shape shape = shapeOf(lowest);
      pen_.fill(shape.rect, shape.corners, s.backgroundColor);
    }
    for (size_t i = images.size(); i-- > 0;) {
      if (clips[i][0].isWord("text") != isInText) continue;
      const Image image = imageFor(images[i][0]);
      if (!image.isKnown()) continue;
      const Shape clip = shapeOf(clips[i][0]);
      const bool isFixed = attachments[i][0].isWord("fixed") && pen_.state().isExact;
      const Tiles tiles{&xs[i][0], &ys[i][0], sizes[i], repeats[i], isFixed ? viewport_ : shapeFor(origins[i][0], s, a).rect, clip.rect, clip.corners};
      const gfx::BlendMode blend = blendModeOf(blends[i][0]);
      if (blend != gfx::BlendMode::Normal) {
        gfx::PushLayer layer;
        layer.bounds = pen_.device(clip.rect);
        layer.blend = blend;
        pen_.canvas().pushLayer(std::move(layer));
      }
      drawTiles(s, image, tiles);
      if (blend != gfx::BlendMode::Normal) pen_.canvas().pop();
    }
  };
  const auto grouped = [&](bool isInText) {
    gfx::PushLayer layer;
    layer.bounds = pen_.device(a.everywhere ? *a.everywhere : a.border);
    pen_.canvas().pushLayer(std::move(layer));
    drawAll(isInText);
    if (isInText) {
      pen_.canvas().beginMask();
      drawText();
    }
    pen_.canvas().pop();
  };
  bool hasText = false, hasOther = false;
  for (size_t i = 0; i < images.size(); ++i) (clips[i][0].isWord("text") ? hasText : hasOther) = true;
  if (hasOther && blendsAny) grouped(false);
  if (hasOther && !blendsAny) drawAll(false);
  if (hasText && drawText) grouped(true);
}

void Decorator::mask(const ComputedStyle& s, const Area& a) {
  const PerLayer images(s, Prop::MaskImage), clips(s, Prop::MaskClip), origins(s, Prop::MaskOrigin), sizes(s, Prop::MaskSize), repeats(s, Prop::MaskRepeat),
      places(s, Prop::MaskPosition);
  for (size_t i = images.size(); i-- > 0;) {
    const Image image = imageFor(images[i][0]);
    const Shape clip = clips[i][0].isWord("no-clip") ? Shape{pen_.state().view, {}} : shapeFor(clips[i][0], s, a);
    if (!image.isKnown()) {
      // Something that is not there hides everything.
      continue;
    }
    const Term& place = places[i][0];
    if (place.parts.size() < 2) continue;
    drawTiles(s, image, {&place.parts[0], &place.parts[1], sizes[i], repeats[i], shapeFor(origins[i][0], s, a).rect, clip.rect, clip.corners});
  }
}

// ---- Shadows ----

void Decorator::shadows(const ComputedStyle& s, const Area& a, bool isInside) {
  if (isInitial(s, Prop::BoxShadow)) return;
  const auto all = shadowsOf(s, Prop::BoxShadow);
  const Corners corners = cornersFor(s, a);
  const Rect hole = isInside ? inset(a.border, a.widths) : a.border;
  const Corners holeCorners = isInside ? corners.inside(a.widths.top, a.widths.right, a.widths.bottom, a.widths.left) : corners;
  const bool isAny = std::any_of(all.begin(), all.end(), [&](const Shadow& one) { return one.isInside == isInside && one.color.a > 0; });
  const Rect clip = pen_.device(hole);
  if (!isAny || (isInside && clip.empty())) return;
  pen_.canvas().pushClip(clip, pen_.device(holeCorners), !isInside);
  for (size_t i = all.size(); i-- > 0;) {
    const Shadow& one = all[i];
    const Color c = pen_.faded(one.color);
    if (one.isInside != isInside || c.a == 0) continue;
    const float by = isInside ? -one.spread : one.spread;
    Rect r{hole.x + one.x - by, hole.y + one.y - by, hole.w + 2 * by, hole.h + 2 * by};
    if (!isInside && r.empty()) continue;
    r.w = std::max(0.f, r.w);
    r.h = std::max(0.f, r.h);
    gfx::DrawShadow d;
    d.shape = pen_.device(r);
    d.corners = pen_.device(fitted(spread(holeCorners, by), r.w, r.h));
    d.color = c;
    d.sigma = std::min(1000.f, one.blur * pen_.scale() / 2);
    if (isInside) d.inside = clip;
    pen_.canvas().drawShadow(d);
  }
  pen_.canvas().pop();
}

// ---- Borders ----

void Decorator::border(const ComputedStyle& s, const Area& a) {
  if (borderImage(s, a)) return;
  const auto& b = s.border;
  const BorderSide sides[4] = {b.top, b.right, b.bottom, b.left};
  if (sides[0].width <= 0 && sides[1].width <= 0 && sides[2].width <= 0 && sides[3].width <= 0) return;
  drawBorder(sides, a.border, cornersFor(s, a), a.hasLeft, a.hasRight);
}

void Decorator::drawBorder(const BorderSide (&sides)[4], const Rect& r, const Corners& pageCorners, bool hasLeft, bool hasRight) {
  const Rect d = pen_.device(r);
  if (d.empty()) return;
  const Corners corners = pen_.device(pageCorners);
  Widths w;
  w.top = std::min(d.h, pen_.thickness(sides[0].width));
  w.bottom = std::min(d.h - w.top, pen_.thickness(sides[2].width));
  w.left = hasLeft ? std::min(d.w, pen_.thickness(sides[3].width)) : 0;
  w.right = hasRight ? std::min(d.w - w.left, pen_.thickness(sides[1].width)) : 0;
  const float widths[4] = {w.top, w.right, w.bottom, w.left};

  // Most styles are one or two rings around each other. Sides that look the same are
  // drawn together, so that nothing shows where they meet.
  struct Ring {
    float from = 0, to = 0;  // parts of the width, from the outside
    Color color;
    bool operator==(const Ring&) const = default;
  };
  Ring rings[2][4];
  for (int i = 0; i < 4; ++i) {
    const Color c = pen_.faded(sides[i].color), dark = shade(c, 0.6f);
    const bool isTopLeft = i == 0 || i == 3;
    if (widths[i] <= 0) continue;
    switch (sides[i].style) {
      case BorderStyle::None:
      case BorderStyle::Hidden:
      case BorderStyle::Dotted:
      case BorderStyle::Dashed: break;
      case BorderStyle::Solid: rings[0][i] = {0, 1, c}; break;
      case BorderStyle::Double: {
        const float line = std::max(1.f, std::round(widths[i] / 3)) / widths[i];
        if (widths[i] < 3) {
          rings[0][i] = {0, 1, c};
        } else {
          rings[0][i] = {0, line, c};
          rings[1][i] = {1 - line, 1, c};
        }
        break;
      }
      case BorderStyle::Inset: rings[0][i] = {0, 1, isTopLeft ? dark : c}; break;
      case BorderStyle::Outset: rings[0][i] = {0, 1, isTopLeft ? c : dark}; break;
      case BorderStyle::Groove:
      case BorderStyle::Ridge: {
        const float half = std::ceil(widths[i] / 2) / widths[i];
        const bool isDarkFirst = (sides[i].style == BorderStyle::Groove) == isTopLeft;
        rings[0][i] = {0, half, isDarkFirst ? dark : c};
        rings[1][i] = {half, 1, isDarkFirst ? c : dark};
        break;
      }
    }
  }
  for (const auto& set : rings) {
    uint8_t done = 0;
    for (int i = 0; i < 4; ++i) {
      const Ring& one = set[i];
      if ((done >> i & 1) || one.to <= 0 || one.color.a == 0) continue;
      uint8_t mask = 0;
      for (int k = i; k < 4; ++k) {
        if (set[k] == one) mask |= static_cast<uint8_t>(1 << k);
      }
      done |= mask;
      // With the widths of the other sides, too, so that the corners are right.
      const auto part = [&](float by) { return Widths(w.top * by, w.right * by, w.bottom * by, w.left * by); };
      const Widths before = part(one.from);
      // Sides without a width do not have to be left out.
      for (int k = 0; k < 4; ++k) {
        if (widths[k] <= 0) mask |= static_cast<uint8_t>(1 << k);
      }
      pen_.canvas().strokeRect(inset(d, before), corners.inside(before.top, before.right, before.bottom, before.left), part(one.to - one.from), one.color, mask);
    }
  }
  for (int i = 0; i < 4; ++i) {
    if (widths[i] <= 0 || (sides[i].style != BorderStyle::Dotted && sides[i].style != BorderStyle::Dashed)) continue;
    if (!corners.areSquare()) {
      curved(sides[i], i, d, corners, w);
      continue;
    }
    const float middle = d.h - w.top - w.bottom;
    const Rect strips[4] = {{d.x, d.y, d.w, w.top},
                            {d.right() - w.right, d.y + w.top, w.right, middle},
                            {d.x, d.bottom() - w.bottom, d.w, w.bottom},
                            {d.x, d.y + w.top, w.left, middle}};
    side(sides[i], strips[i], i % 2 == 0, i == 0 || i == 3);
  }
}

// Dots or dashes along a side with round corners, half of each of which belongs to it.
void Decorator::curved(const BorderSide& side, int which, const Rect& d, const Corners& c, const Widths& w) {
  const float widths[4] = {w.top, w.right, w.bottom, w.left};
  const float thick = widths[which];
  const Color color = pen_.faded(side.color);
  if (color.a == 0) return;
  struct P {
    float x, y;
  };
  // The middle of the border, around a corner, from angle to angle in quarter turns.
  std::vector<P> path;
  const auto corner = [&](int i, float from, float to) {
    const bool isRight = i == 1 || i == 2, isBelow = i >= 2;
    const float wx = isRight ? w.right : w.left, wy = isBelow ? w.bottom : w.top;
    const float rx = std::max(0.f, c.x[i] - wx / 2), ry = std::max(0.f, c.y[i] - wy / 2);
    const float cx = isRight ? d.right() - wx / 2 - rx : d.x + wx / 2 + rx, cy = isBelow ? d.bottom() - wy / 2 - ry : d.y + wy / 2 + ry;
    const int steps = std::clamp(static_cast<int>((rx + ry) / 4), 1, 64);
    for (int k = 0; k <= steps; ++k) {
      const float angle = (from + (to - from) * static_cast<float>(k) / static_cast<float>(steps)) * std::numbers::pi_v<float> / 2;
      path.push_back({cx + rx * std::cos(angle), cy + ry * std::sin(angle)});
    }
  };
  // Angles are clockwise from the right. The top left corner is from 2 to 3.
  const auto start = static_cast<float>((which + 2) % 4);
  corner(which, start + 0.5f, start + 1);
  corner((which + 1) % 4, start + 1, start + 1.5f);
  float length = 0;
  for (size_t i = 1; i < path.size(); ++i) length += std::hypot(path[i].x - path[i - 1].x, path[i].y - path[i - 1].y);
  const bool isDotted = side.style == BorderStyle::Dotted;
  const float dash = isDotted ? thick : 3 * thick;
  // Half a gap at both ends, so that it goes on evenly on the next side.
  const float count = std::clamp(std::round(length / (2 * dash)), 1.f, 2000.f), step = length / count;
  if (!isDotted) {
    pen_.canvas().pushClip(d, c);
    pen_.canvas().pushClip(inset(d, w), c.inside(w.top, w.right, w.bottom, w.left), true);
  }
  float walked = 0, next = step / 2;
  for (size_t i = 1; i < path.size(); ++i) {
    const P a = path[i - 1], b = path[i];
    const float part = std::hypot(b.x - a.x, b.y - a.y);
    while (part > 0 && next <= walked + part && next < length) {
      const float t = (next - walked) / part, x = a.x + (b.x - a.x) * t, y = a.y + (b.y - a.y) * t;
      if (isDotted) {
        pen_.canvas().fillRoundedRect({x - thick / 2, y - thick / 2, thick, thick}, thick / 2, color);
      } else {
        const float cosine = (b.x - a.x) / part, sine = (b.y - a.y) / part, size = std::min(dash, step);
        pen_.canvas().pushTransform({cosine, sine, -sine, cosine, x, y});
        pen_.canvas().fillRect({-size / 2, -thick, size, 2 * thick}, color);
        pen_.canvas().pop();
      }
      next += step;
    }
    walked += part;
  }
  if (!isDotted) {
    pen_.canvas().pop();
    pen_.canvas().pop();
  }
}

void Decorator::side(const BorderSide& side, const Rect& r, bool horizontal, bool topLeft) {
  if (r.empty()) return;
  const float thickness = horizontal ? r.h : r.w;
  const auto strip = [&](float from, float size, Color c) {
    pen_.fillDevice(horizontal ? Rect{r.x, r.y + from, r.w, size} : Rect{r.x + from, r.y, size, r.h}, 0, c);
  };
  switch (side.style) {
    case BorderStyle::None:
    case BorderStyle::Hidden:
      return;
    case BorderStyle::Solid:
      return pen_.fillDevice(r, 0, side.color);
    case BorderStyle::Double: {
      const float line = std::max(1.f, std::round(thickness / 3));
      if (thickness < 3) return pen_.fillDevice(r, 0, side.color);
      strip(0, line, side.color);
      return strip(thickness - line, line, side.color);
    }
    case BorderStyle::Inset:
      return pen_.fillDevice(r, 0, topLeft ? shade(side.color, 0.6f) : side.color);
    case BorderStyle::Outset:
      return pen_.fillDevice(r, 0, topLeft ? side.color : shade(side.color, 0.6f));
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
      const Rect view = pen_.unsnapped(pen_.state().view);
      const float from = horizontal ? view.x : view.y, limit = horizontal ? view.right() : view.bottom();
      const float skipped = std::max(0.f, std::floor((from - start) / step));
      int left = 10000;
      for (float at = skipped * step; at < length && start + at < limit && left-- > 0; at += step) {
        const float size = std::min(dash, length - at);
        pen_.fillDevice(horizontal ? Rect{start + at, r.y, size, r.h} : Rect{r.x, start + at, r.w, size},
                        dotted && thickness > 2 ? thickness / 2 : 0, side.color);
      }
      return;
    }
  }
}

bool Decorator::borderImage(const ComputedStyle& s, const Area& a) {
  if (isInitial(s, Prop::BorderImageSource)) return false;
  const Image image = imageFor(termsOf(s, Prop::BorderImageSource)[0]);
  if (!image.isKnown()) return image.info.id != 0;
  // Of lists that go around the box, as with margins.
  const auto each = [](const Terms& t, size_t i) -> const Term& {
    size_t n = t.size();
    while (n > 1 && t[n - 1].isWord("fill")) --n;
    if (t[0].isWord("fill") && n > 1) return t[1 + (i < n - 1 ? i : i == 3 && n - 1 > 1 ? 1 : 0)];
    return t[i < n ? i : i == 3 && n > 1 ? 1 : 0];
  };
  const float borders[4] = {a.widths.top, a.widths.right, a.widths.bottom, a.widths.left};
  float outset[4], slice[4], width[4];
  for (size_t i = 0; i < 4; ++i) {
    const Term& t = each(termsOf(s, Prop::BorderImageOutset), i);
    outset[i] = t.is(Kind::Number) ? finite(t.number) * borders[i] : t.toLength().px;
  }
  const Rect area{a.border.x - outset[3], a.border.y - outset[0], a.border.w + outset[1] + outset[3], a.border.h + outset[0] + outset[2]};
  const bool isAnySize = image.gradient || (!image.info.hasWidth && !image.info.hasHeight && image.info.ratio <= 0);
  const float imageW = isAnySize ? area.w : image.info.width, imageH = isAnySize ? area.h : image.info.height;
  if (!(imageW > 0 && imageH > 0)) return true;
  const Terms& slices = termsOf(s, Prop::BorderImageSlice);
  const bool isFilled = std::any_of(slices.begin(), slices.end(), [](const Term& t) { return t.isWord("fill"); });
  for (size_t i = 0; i < 4; ++i) {
    const float base = i % 2 == 0 ? imageH : imageW, room = i % 2 == 0 ? area.h : area.w;
    const Term& t = each(slices, i);
    slice[i] = std::clamp(t.is(Kind::Number) ? finite(t.number) : t.toLength().resolve(base), 0.f, base);
    const Term& w = each(termsOf(s, Prop::BorderImageWidth), i);
    width[i] = w.is(Kind::Number) ? finite(w.number) * borders[i] : w.is(Kind::Length) ? w.toLength().resolve(room) : slice[i];
    width[i] = std::max(0.f, width[i]);
  }
  const float fit = std::min({1.f, area.w / std::max(1e-6f, width[1] + width[3]), area.h / std::max(1e-6f, width[0] + width[2])});
  for (float& w : width) w *= fit;
  const Terms& repeat = termsOf(s, Prop::BorderImageRepeat);
  const Term &across = repeat[0], &down = repeat.back();

  // Draws a part of the image at a place on the page.
  const auto drawPart = [&](const Rect& from, const Rect& to) {
    if (from.empty() || to.empty() || !pen_.isVisible(to)) return;
    if (!image.gradient) {
      gfx::DrawImage draw{pen_.device(to), image.info.id, pen_.alpha(), {}};
      draw.part = {from.x / imageW, from.y / imageH, from.w / imageW, from.h / imageH};
      draw.isSharp = isWord(s, Prop::ImageRendering, "pixelated");
      const Rect whole{0, 0, imageW * pen_.scale() * std::clamp(to.w / from.w, 1.f, 8.f), imageH * pen_.scale() * std::clamp(to.h / from.h, 1.f, 8.f)};
      if (!draw.rect.empty() && findImage(draw, image.info, images_, imageW, imageH, whole)) pen_.canvas().drawImage(draw);
      return;
    }
    pen_.clipped(to, {}, [&] {
      const float sx = to.w / from.w, sy = to.h / from.h;
      pen_.transformed({sx, 0, 0, sy, to.x - from.x * sx, to.y - from.y * sy}, 0, 0, [&] { drawImage(s, image, {0, 0, imageW, imageH}, {0, 0, imageW, imageH}, {}, false, false); });
    });
  };
  const float fromX[4] = {0, slice[3], imageW - slice[1], imageW}, fromY[4] = {0, slice[0], imageH - slice[2], imageH};
  const float toX[4] = {area.x, area.x + width[3], area.right() - width[1], area.right()}, toY[4] = {area.y, area.y + width[0], area.bottom() - width[2], area.bottom()};
  for (size_t row = 0; row < 3; ++row) {
    for (size_t column = 0; column < 3; ++column) {
      if (row == 1 && column == 1 && !isFilled) continue;
      const Rect from{fromX[column], fromY[row], fromX[column + 1] - fromX[column], fromY[row + 1] - fromY[row]};
      const Rect to{toX[column], toY[row], toX[column + 1] - toX[column], toY[row + 1] - toY[row]};
      if (from.empty() || to.empty()) continue;
      // How large a piece is, if it is repeated.
      const float sideScaleX = row == 1 ? (width[0] > 0 && slice[0] > 0 ? width[0] / slice[0] : width[2] > 0 && slice[2] > 0 ? width[2] / slice[2] : 1) : to.h / from.h;
      const float sideScaleY = column == 1 ? (width[3] > 0 && slice[3] > 0 ? width[3] / slice[3] : width[1] > 0 && slice[1] > 0 ? width[1] / slice[1] : 1) : to.w / from.w;
      struct Run {
        float start, size, step, count;
      };
      const auto runOf = [](const Term& how, bool isMiddle, float start, float room, float size) -> Run {
        if (!isMiddle || how.isWord("stretch") || !(size > 0.5f)) return {start, room, room, 1};
        if (how.isWord("round")) {
          const float n = std::max(1.f, std::round(room / size));
          return {start, room / n, room / n, std::min(n, 1000.f)};
        }
        if (how.isWord("space")) {
          const float n = std::min(1000.f, std::floor(room / size)), gap = (room - n * size) / (n + 1);
          return {start + gap, size, size + gap, n};
        }
        const float n = std::min(1000.f, 2 * std::ceil((room / size - 1) / 2) + 1);
        return {start + (room - n * size) / 2, size, size, std::max(1.f, n)};
      };
      const Run x = runOf(across, column == 1, to.x, to.w, from.w * sideScaleX), y = runOf(down, row == 1, to.y, to.h, from.h * sideScaleY);
      const auto drawAll = [&] {
        float left = 4000;
        for (float j = 0; j < y.count; ++j) {
          for (float i = 0; i < x.count && left-- > 0; ++i) drawPart(from, {x.start + i * x.step, y.start + j * y.step, x.size, y.size});
        }
      };
      if (x.count > 1 || y.count > 1) {
        pen_.clipped(to, {}, drawAll);
      } else {
        drawAll();
      }
    }
  }
  return true;
}

// ---- Outlines ----

void Decorator::outline(const ComputedStyle& s, const Area& a) {
  if (isInitial(s, Prop::OutlineStyle)) return;
  const Term& style = termsOf(s, Prop::OutlineStyle)[0];
  const Term& color = termsOf(s, Prop::OutlineColor)[0];
  const float offset = termsOf(s, Prop::OutlineOffset)[0].toLength().px;
  BorderSide side;
  side.width = termsOf(s, Prop::OutlineWidth)[0].toLength().px;
  const bool isAuto = style.isWord("auto");
  side.color = color.is(Kind::Color) ? color.color : isAuto && color.isWord("auto") ? Color::rgb(0x0060DF) : s.color;
  if (isAuto) side.width = 2;
  constexpr std::pair<std::string_view, BorderStyle> kStyles[] = {{"dotted", BorderStyle::Dotted}, {"dashed", BorderStyle::Dashed}, {"double", BorderStyle::Double},
                                                                  {"groove", BorderStyle::Groove}, {"ridge", BorderStyle::Ridge},   {"inset", BorderStyle::Inset},
                                                                  {"outset", BorderStyle::Outset}};
  side.style = BorderStyle::Solid;
  for (const auto& [name, value] : kStyles) {
    if (style.isWord(name)) side.style = value;
  }
  if (style.isWord("none") || !(side.width > 0)) return;
  const float by = std::max(offset, -std::min(a.border.w, a.border.h) / 2) + side.width;
  const Rect r{a.border.x - by, a.border.y - by, a.border.w + 2 * by, a.border.h + 2 * by};
  if (!pen_.isVisible(r)) return;
  Corners corners = cornersFor(s, a);
  corners = corners.areSquare() && isAuto ? Corners(3) : spread(corners, by);
  drawBorder({side, side, side, side}, r, fitted(corners, r.w, r.h), true, true);
}

}  // namespace twb::layout
