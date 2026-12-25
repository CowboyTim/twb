#include <algorithm>
#include <cmath>

#include "layout/svg.h"
#include "layout/svg_filter.h"

namespace twb::layout {

using gfx::Affine;
using gfx::Bitmap;
using gfx::Composite;
using gfx::IntRect;
using gfx::Mask;
using gfx::Rect;
using svg::mapped;

namespace {

constexpr double kTolerance = 0.15;  // of curves, in pixels
constexpr int kMaxLayers = 40;       // within each other

Affine ofBox(const Rect& box) {
  return {static_cast<double>(box.w), 0, 0, static_cast<double>(box.h), static_cast<double>(box.x), static_cast<double>(box.y)};
}

std::vector<gfx::Contour> contourOf(const Rect& r, const Affine& t) {
  gfx::Path p;
  p.addRect(static_cast<double>(r.x), static_cast<double>(r.y), static_cast<double>(r.w), static_cast<double>(r.h));
  return p.transformed(t).flatten(1);
}

// The pixels that something may touch. Far away ones do not fit into an int.
IntRect pixelsOf(const Rect& r, const Affine& t, const IntRect& within) {
  Rect d = mapped(r, t);
  const Rect limit{static_cast<float>(within.x) - 2, static_cast<float>(within.y) - 2, static_cast<float>(within.w) + 4, static_cast<float>(within.h) + 4};
  d = Rect{d.x - 1, d.y - 1, d.w + 2, d.h + 2}.intersected(limit);
  return d.empty() ? IntRect{} : IntRect::around(d).intersected(within);
}

std::vector<gfx::Contour> outlineOf(const SvgNode& n, const Affine& to) {
  return n.path.transformed(to).flatten(kTolerance);
}

std::vector<gfx::Contour> lineOf(const SvgNode& n, const Affine& to) {
  const double scale = to.scale();
  if (n.hasFixedLine) return gfx::stroke(n.path.transformed(to), n.line, kTolerance);
  if (!(scale > 0)) return {};
  return gfx::transformed(gfx::stroke(n.path, n.line, kTolerance / scale), to);
}

class Painter {
 public:
  // `to` is from the coordinates around the node to the bitmap.
  void paint(Bitmap& on, const SvgNode& n, const Affine& around, const Mask* clip) {
    if (!n.ink || n.opacity <= 0 || depth_ > kMaxLayers) return;
    const Affine to = around * n.transform;
    if (!to.isFinite() || to.determinant() == 0) return;
    const IntRect area = pixelsOf(*n.ink, to, clip ? clip->area : on.area());
    if (area.empty()) return;

    std::optional<Mask> own;
    if (n.clipPath) {
      own = maskOf(*n.clipPath, n, to, area);
      if (clip) own = intersected(*own, *clip);
      clip = &*own;
      if (clip->area.empty()) return;
    }
    // One shape that is only filled, or only a line, can be faded by itself.
    const bool isSimple = n.children.empty() && n.kind == SvgNode::Kind::Shape && (n.fill.kind == SvgPaint::Kind::None || n.stroke.kind == SvgPaint::Kind::None);
    const bool isWhole = !n.filters.empty() || n.filter || n.mask || n.blend != gfx::BlendMode::Normal || n.isIsolated || (n.opacity < 1 && !isSimple);
    if (!isWhole) return contents(on, n, to, clip, n.opacity);

    ++depth_;
    Bitmap layer(area.w, area.h);
    const Affine inside = Affine::translation(-area.x, -area.y) * to;
    contents(layer, n, inside, nullptr, 1);
    if (n.filter) apply(layer, *n.filter, n.box.value_or(Rect{}), inside);
    if (!n.filters.empty()) {
      std::vector<gfx::Filter> filters = n.filters;
      const auto scale = static_cast<float>(to.scale());
      for (gfx::Filter& f : filters) {
        f.sigma *= scale;
        const float dx = f.dx, dy = f.dy;
        f.dx = static_cast<float>(to.a) * dx + static_cast<float>(to.c) * dy;
        f.dy = static_cast<float>(to.b) * dx + static_cast<float>(to.d) * dy;
      }
      gfx::apply(layer, filters);
    }
    if (n.mask) applyMask(layer, *n.mask, n, inside);
    const Composite how = n.blend == gfx::BlendMode::Normal       ? Composite::SourceOver
                          : n.blend == gfx::BlendMode::PlusLighter ? Composite::Lighter
                                                                   : static_cast<Composite>(static_cast<int>(Composite::Multiply) + static_cast<int>(n.blend) - 1);
    gfx::drawBitmap(on, layer, area.x, area.y, n.opacity, {.how = how, .clip = clip});
    --depth_;
  }

 private:
  void contents(Bitmap& on, const SvgNode& n, const Affine& to, const Mask* clip, float opacity) {
    std::optional<Mask> own;
    if (n.clip) {
      own = gfx::maskOf(contourOf(*n.clip, to), gfx::FillRule::NonZero, clip ? clip->area : on.area());
      if (clip) own = intersected(*own, *clip);
      if (own->area.empty()) return;
      clip = &*own;
    }
    if (n.kind == SvgNode::Kind::Shape && n.isVisible) {
      if (n.isStrokeFirst) line(on, n, to, clip, opacity);
      if (n.fill.kind != SvgPaint::Kind::None && n.fillOpacity > 0) {
        fill(on, outlineOf(n, to), n.fillRule, n.fill, n, to, clip, n.fillOpacity * opacity);
      }
      if (!n.isStrokeFirst) line(on, n, to, clip, opacity);
    } else if (n.kind == SvgNode::Kind::Image && n.isVisible) {
      if (n.picture) {
        ++depth_;
        paint(on, n.picture->root, to, clip);
        --depth_;
      } else if (n.bitmap) {
        gfx::Paint p;
        p.kind = gfx::Paint::Kind::Image;
        p.image = n.bitmap;
        p.part = n.place;
        p.transform = to;
        p.isSmooth = n.isSmooth;
        gfx::fill(on, contourOf(n.place, to), gfx::FillRule::NonZero, p, {.clip = clip});
      }
    }
    for (const SvgNode& child : n.children) paint(on, child, to, clip);
  }

  void line(Bitmap& on, const SvgNode& n, const Affine& to, const Mask* clip, float opacity) {
    if (n.stroke.kind == SvgPaint::Kind::None || n.strokeOpacity <= 0 || !(n.line.width > 0)) return;
    fill(on, lineOf(n, to), gfx::FillRule::NonZero, n.stroke, n, to, clip, n.strokeOpacity * opacity);
  }

  void fill(Bitmap& on, const std::vector<gfx::Contour>& contours, gfx::FillRule rule, const SvgPaint& with, const SvgNode& n, const Affine& to,
            const Mask* clip, float opacity) {
    if (contours.empty()) return;
    gfx::Paint p;
    if (with.kind == SvgPaint::Kind::Color) {
      if (with.color.a == 0) return;
      p = gfx::Paint::solid(with.color);
    } else {
      const auto made = paintOf(*with.server, n.paintBox ? *n.paintBox : n.box.value_or(Rect{}), to);
      if (!made) return;
      p = *made;
    }
    p.opacity = opacity;
    gfx::fill(on, contours, rule, p, {.clip = clip});
  }

  std::optional<gfx::Paint> paintOf(const SvgServer& s, const Rect& box, const Affine& to) {
    if (s.isOfBox && box.empty()) return std::nullopt;
    if (!s.isPattern) {
      gfx::Paint p = s.paint;
      p.transform = (s.isOfBox ? to * ofBox(box) : to) * s.transform;
      return p;
    }
    Rect tile = s.tile;
    if (s.isOfBox) tile = {box.x + tile.x * box.w, box.y + tile.y * box.h, tile.w * box.w, tile.h * box.h};
    if (tile.empty() || depth_ > kMaxLayers) return std::nullopt;
    const Affine from = to * s.transform;
    // As large as it is on the screen, more or less.
    const auto pixels = [](double length) { return static_cast<int>(std::clamp(std::ceil(length), 1.0, 2048.0)); };
    const int w = pixels(std::hypot(from.a, from.b) * static_cast<double>(tile.w)), h = pixels(std::hypot(from.c, from.d) * static_cast<double>(tile.h));
    auto drawn = std::make_shared<Bitmap>(w, h);
    const Affine zoom = Affine::scaling(w / static_cast<double>(tile.w), h / static_cast<double>(tile.h));
    Affine inside;
    if (s.viewBox) {
      inside = svg::fitted(*s.viewBox, tile.w, tile.h, s.isStretched ? "none" : "");
    } else {
      inside = Affine::translation(-static_cast<double>(tile.x), -static_cast<double>(tile.y));
      if (s.hasContentOfBox) inside = inside * ofBox(box);
    }
    ++depth_;
    paint(*drawn, *s.contents, zoom * inside, nullptr);
    --depth_;
    gfx::Paint p;
    p.kind = gfx::Paint::Kind::Image;
    p.part = {0, 0, static_cast<float>(w), static_cast<float>(h)};
    p.image = std::move(drawn);
    p.repeatsX = p.repeatsY = true;
    p.transform = from * Affine::translation(static_cast<double>(tile.x), static_cast<double>(tile.y)) * *zoom.inverse();
    return p;
  }

  // ---- Clips and masks ----

  // Draws the shapes as they are, without their colours.
  void cover(Bitmap& on, const SvgNode& n, const Affine& around, const Mask* clip) {
    const Affine to = around * n.transform;
    std::optional<Mask> own;
    if (!to.isFinite() || depth_ > kMaxLayers) return;
    if (n.clipPath) {
      ++depth_;
      own = maskOf(*n.clipPath, n, to, clip ? clip->area : on.area());
      --depth_;
      if (clip) own = intersected(*own, *clip);
      clip = &*own;
    }
    if (n.kind == SvgNode::Kind::Shape && n.isVisible) {
      gfx::fill(on, outlineOf(n, to), n.clipRule, gfx::Paint::solid({}), {.clip = clip});
      return;  // without markers
    }
    for (const SvgNode& child : n.children) cover(on, child, to, clip);
  }

  // Only of this area.
  Mask maskOf(const SvgClip& c, const SvgNode& of, const Affine& to, const IntRect& area) {
    Mask out;
    out.area = area;
    if (area.empty()) return out;
    if (c.isOfBox && !of.box) return {};
    const Affine inside = Affine::translation(-area.x, -area.y) * (c.isOfBox ? to * ofBox(*of.box) : to);
    // A single shape needs no picture.
    const SvgNode* only = c.contents.get();
    Affine there = inside * only->transform;
    while (only->children.size() == 1 && !only->clip && !only->children[0].clipPath) {
      only = &only->children[0];
      there = there * only->transform;
    }
    if (only->kind == SvgNode::Kind::Shape && only->children.empty() && only->isVisible) {
      out = gfx::maskOf(outlineOf(*only, there), only->clipRule, {0, 0, area.w, area.h});
      out.area.x += area.x;
      out.area.y += area.y;
    } else {
      Bitmap drawn(area.w, area.h);
      ++depth_;
      cover(drawn, *c.contents, inside, nullptr);
      --depth_;
      out.coverage.reserve(drawn.pixels().size());
      for (const gfx::Pixel& p : drawn.pixels()) out.coverage.push_back(p.a);
    }
    if (c.clip && depth_ <= kMaxLayers) {
      ++depth_;
      out = intersected(out, maskOf(*c.clip, of, to, area));
      --depth_;
    }
    return out;
  }

  void applyMask(Bitmap& on, const SvgMask& m, const SvgNode& of, const Affine& to) {
    Bitmap drawn(on.width(), on.height());
    const Rect box = of.box.value_or(Rect{});
    if ((!m.isOfBox && !m.hasContentOfBox) || !box.empty()) {
      const Mask area = gfx::maskOf(contourOf(m.area, m.isOfBox ? to * ofBox(box) : to), gfx::FillRule::NonZero, drawn.area());
      ++depth_;
      if (!area.area.empty()) paint(drawn, *m.contents, m.hasContentOfBox ? to * ofBox(box) : to, &area);
      if (m.mask && depth_ <= kMaxLayers) applyMask(drawn, *m.mask, of, to);
      --depth_;
    }
    const auto pixels = on.pixels();
    const auto by = drawn.pixels();
    const auto times = [](uint8_t v, unsigned k) { return static_cast<uint8_t>((v * k + 127) / 255); };
    for (size_t i = 0; i < pixels.size(); ++i) {
      const gfx::Pixel& p = by[i];
      const unsigned k = m.isLuminance ? (p.r * 218u + p.g * 732u + p.b * 74u + 512u) / 1024 : p.a;
      gfx::Pixel& q = pixels[i];
      q = {times(q.r, k), times(q.g, k), times(q.b, k), times(q.a, k)};
    }
  }

  int depth_ = 0;
};

// ---- Finding things ----

bool isIn(const SvgClip& c, const SvgNode& of, gfx::Point p, int depth);

// Whether it covers the point, which is in the coordinates around it.
bool covers(const SvgNode& n, gfx::Point p, int depth) {
  const auto back = n.transform.inverse();
  if (!back || depth > kMaxLayers) return false;
  p = back->map(p);
  if (n.clipPath && !isIn(*n.clipPath, n, p, depth + 1)) return false;
  if (n.kind == SvgNode::Kind::Shape) return n.isVisible && gfx::contains(n.path.flatten(kTolerance), n.clipRule, p);
  return std::any_of(n.children.begin(), n.children.end(), [&](const SvgNode& c) { return covers(c, p, depth); });
}

bool isIn(const SvgClip& c, const SvgNode& of, gfx::Point p, int depth) {
  if (c.isOfBox) {
    const auto back = of.box ? ofBox(*of.box).inverse() : std::nullopt;
    if (!back) return false;
    p = back->map(p);
  }
  return covers(*c.contents, p, depth) && (!c.clip || isIn(*c.clip, of, p, depth + 1));
}

bool contains(const Rect& r, gfx::Point p) {
  const auto x = static_cast<float>(p.x), y = static_cast<float>(p.y);
  return x >= r.x && x <= r.right() && y >= r.y && y <= r.bottom();
}

const SvgNode* hit(const SvgNode& n, gfx::Point p, const Affine& around) {
  const Affine to = around * n.transform;
  const auto back = n.transform.inverse();
  if (!back || !n.ink) return nullptr;
  p = back->map(p);
  if (n.clip && !contains(*n.clip, p)) return nullptr;
  if (n.kind != SvgNode::Kind::Image && !contains({n.ink->x - 1, n.ink->y - 1, n.ink->w + 2, n.ink->h + 2}, p) && !(n.textBox && contains(*n.textBox, p))) return nullptr;
  if (n.clipPath && !isIn(*n.clipPath, n, p, 0)) return nullptr;
  for (size_t i = n.children.size(); i-- > 0;) {
    if (const SvgNode* const found = hit(n.children[i], p, to)) return found;
  }
  if (n.hit == SvgNode::Hit::None || !n.element) return nullptr;
  if (n.kind == SvgNode::Kind::Image) return contains(n.place, p) ? &n : nullptr;
  if (n.kind != SvgNode::Kind::Shape) return nullptr;
  using Hit = SvgNode::Hit;
  if (n.textBox) {
    const bool isPainted = n.fill.kind != SvgPaint::Kind::None || n.stroke.kind != SvgPaint::Kind::None;
    return (n.hit != Hit::Painted || isPainted) && contains(*n.textBox, p) ? &n : nullptr;
  }
  if ((n.hit == Hit::Fill || n.hit == Hit::All || (n.hit == Hit::Painted && n.fill.kind != SvgPaint::Kind::None)) &&
      gfx::contains(n.path.flatten(kTolerance), n.fillRule, p)) {
    return &n;
  }
  if ((n.hit == Hit::Stroke || n.hit == Hit::All || (n.hit == Hit::Painted && n.stroke.kind != SvgPaint::Kind::None)) && n.line.width > 0 &&
      gfx::contains(lineOf(n, to), gfx::FillRule::NonZero, to.map(p))) {
    return &n;
  }
  return nullptr;
}

void collect(const SvgNode& n, const Affine& around, std::vector<SvgPlace>& out) {
  const Affine to = around * n.transform;
  if (n.element && (n.box || n.kind != SvgNode::Kind::Group)) {
    const Rect box = n.box.value_or(Rect{});
    Rect all = box;
    if (n.kind == SvgNode::Kind::Shape && n.stroke.kind != SvgPaint::Kind::None && !n.hasFixedLine && !n.textBox) {
      const auto by = static_cast<float>(n.line.width / 2);
      all = {box.x - by, box.y - by, box.w + 2 * by, box.h + 2 * by};
    }
    out.push_back({n.element, around, to, box, mapped(all, to)});
  }
  for (const SvgNode& child : n.children) collect(child, to, out);
}

}  // namespace

Bitmap paintSvg(const SvgPicture& picture, const Rect& area, int width, int height) {
  Bitmap out(width, height);
  if (area.empty()) return out;
  const Affine to = Affine::scaling(width / static_cast<double>(area.w), height / static_cast<double>(area.h)) *
                    Affine::translation(-static_cast<double>(area.x), -static_cast<double>(area.y));
  Painter().paint(out, picture.root, to, nullptr);
  return out;
}

SvgHit hitSvg(const SvgPicture& picture, float x, float y) {
  const SvgNode* const n = hit(picture.root, {static_cast<double>(x), static_cast<double>(y)}, {});
  return n ? SvgHit{n->element, n->cursor} : SvgHit{};
}

std::vector<SvgPlace> placesInSvg(const SvgPicture& picture) {
  std::vector<SvgPlace> out;
  collect(picture.root, {}, out);
  return out;
}

SvgPlace placeOfWhole(const SvgPicture& picture) {
  const SvgNode& inner = picture.root.children.back();
  const Rect box = inner.box.value_or(Rect{});
  return {nullptr, {}, inner.transform, box, mapped(box, inner.transform)};
}

}  // namespace twb::layout
