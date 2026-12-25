#include "gpu/composer.h"

#include <algorithm>
#include <cmath>

#include "base/log.h"

namespace twb::gpu {
namespace {

using namespace gfx;

constexpr size_t kMaxLayers = 16;         // within each other
constexpr size_t kMaxChain = 32;          // of clips that each pixel is tested against
constexpr float kMaxSide = 8192;          // of a target
constexpr uint64_t kMaxPixels = 100u << 20;  // of all targets of a frame
constexpr float kMaxSigma = 5;            // before the picture is scaled down

Rect grown(const Rect& r, float by) { return {r.x - by, r.y - by, r.w + 2 * by, r.h + 2 * by}; }

Rect roundedOut(const Rect& r) {
  const float x = std::floor(r.x), y = std::floor(r.y);
  return {x, y, std::ceil(r.right()) - x, std::ceil(r.bottom()) - y};
}

// How far the filters move things.
float reachOf(const std::vector<Filter>& filters, float scale) {
  float reach = 0;
  for (const Filter& f : filters) {
    if (f.kind != Filter::Kind::Color) reach += 3 * f.sigma + std::max(std::abs(f.dx), std::abs(f.dy));
  }
  return std::min(reach * scale, 4096.f);
}

}  // namespace

Composer::Composer(uint32_t width, uint32_t height) : window_{0, 0, static_cast<float>(width), static_cast<float>(height)} {
  out_.data.push_back({});  // 0 is nothing
  clips_.push_back({window_});
  space_.inverse = Transform();
  beginPass(Pass::kCanvas, window_, true);
}

DrawList Composer::finish() {
  TWB_CHECK(layers_.empty() && target_ == Pass::kCanvas);
  return std::move(out_);
}

void Composer::within(const Rect& place, const std::function<void()>& draw) {
  const Rect at = moved(place);
  Clip clip = clips_.back();
  clip.rect = clip.rect.intersected(at);
  if (clip.rect.empty()) return;
  clips_.push_back(clip);
  const Space before = space_;
  space_ = {Transform::translation(at.x, at.y), 0, 1, Transform::translation(-at.x, -at.y)};
  draw();
  space_ = before;
  clips_.pop_back();
}

// ---- Data ----

uint32_t Composer::put(std::initializer_list<Vec4> rows) {
  const auto at = static_cast<uint32_t>(out_.data.size());
  out_.data.insert(out_.data.end(), rows);
  return at;
}

uint32_t Composer::cornersOf(const Corners& c, const Widths& border, uint8_t sides) {
  if (c.areSquare() && border.isZero()) return 0;
  return put({{c.x[0], c.x[1], c.x[2], c.x[3]},
              {c.y[0], c.y[1], c.y[2], c.y[3]},
              {border.top, border.right, border.bottom, border.left},
              {static_cast<float>(sides), 0, 0, 0}});
}

std::optional<Rect> Composer::boundsOf(const Rect& r, float margin) const {
  if (!space_.data) return grown(r, margin);
  const auto b = space_.transform.boundsOf(r);
  if (!b) return std::nullopt;
  return grown(*b, 1 + margin);
}

Color Composer::faded(Color c) const {
  c.a = faded(c.a);
  return c;
}
uint8_t Composer::faded(uint8_t opacity) const {
  return opacity_ >= 1 ? opacity : static_cast<uint8_t>(std::lround(static_cast<float>(opacity) * opacity_));
}

// ---- Quads ----

void Composer::addQuad(Quad q, TextureId texture, TextureId backdrop, Mixing mixing) {
  // Solid quads ignore their texture, so they join whatever batch is open, and
  // an open batch without a texture takes the next one that comes.
  Pass& pass = out_.passes.back();
  bool joins = pass.count > 0;
  if (joins) {
    const Batch& last = out_.batches.back();
    joins = last.mixing == mixing && last.backdrop == backdrop && (texture == 0 || last.texture == 0 || last.texture == texture);
  }
  if (!joins) {
    out_.batches.push_back({0, static_cast<uint32_t>(out_.quads.size()), 0, backdrop, mixing});
    ++pass.count;
  }
  Batch& b = out_.batches.back();
  if (texture != 0) b.texture = texture;
  ++b.count;
  out_.quads.push_back(q);
}

void Composer::draw(Quad q, TextureId texture) {
  const Clip& clip = clips_.back();
  // A quad without a transform is limited to the clip by its corners.
  const auto bounds = boundsOf(q.rect, q.kind == Quad::Solid ? 1.f : 0.f);
  if (q.rect.empty() || clip.rect.empty() || (bounds && bounds->intersected(clip.rect).empty())) return;
  q.clip = clip.rect;
  q.clips = clip.chain;
  q.transform = space_.data;
  addQuad(q, texture);
}

void Composer::add(const FillRect& f) {
  Quad q;
  q.rect = moved(f.rect);
  q.color = faded(f.color);
  if (q.color.a == 0) return;
  q.shape = cornersOf(f.corners, f.border, f.sides);
  draw(q);
}

void Composer::add(const FillGradient& f) {
  const Gradient& g = f.gradient;
  Quad q;
  q.rect = moved(f.rect);
  q.color = {0, 0, 0, faded(f.opacity)};
  if (q.color.a == 0 || q.rect.empty()) return;
  q.kind = Quad::Linear + static_cast<uint32_t>(g.kind);
  q.shape = cornersOf(f.corners);
  const float dx = space_.data ? 0 : space_.transform.e, dy = space_.data ? 0 : space_.transform.f;
  const bool isLinear = g.kind == Gradient::Kind::Linear;
  q.paint = put({{g.x + dx, g.y + dy, isLinear ? g.x2 + dx : g.x2, isLinear ? g.y2 + dy : g.y2},
                 {static_cast<float>(g.stops.size()), g.isRepeating ? 1.f : 0.f, f.tile.empty() ? 0 : f.tile.w, f.tile.empty() ? 0 : f.tile.h},
                 {f.tile.x + dx, f.tile.y + dy, 0, 0}});
  for (const Gradient::Stop& s : g.stops) {
    const float a = static_cast<float>(s.color.a) / 255;
    const auto part = [&](uint8_t v) { return static_cast<float>(v) / 255 * a; };
    put({{part(s.color.r), part(s.color.g), part(s.color.b), a}, {s.at, 0, 0, 0}});
  }
  draw(q);
}

void Composer::add(const DrawImage& d, const Resources& resources) {
  Quad q;
  q.rect = moved(d.rect);
  q.color = {0, 0, 0, faded(d.opacity)};
  if (q.color.a == 0) return;
  const bool isTiled = !d.tile.empty();
  q.uv = isTiled ? Rect{(d.rect.x - d.tile.x) / d.tile.w, (d.rect.y - d.tile.y) / d.tile.h, d.rect.w / d.tile.w, d.rect.h / d.tile.h} : d.part;
  q.kind = d.isSharp ? Quad::Sharp : isTiled ? Quad::Tiled : Quad::Image;
  q.shape = cornersOf(d.corners);
  draw(q, resources.image(d.image));
}

void Composer::add(const DrawShadow& d) {
  Quad q;
  q.color = faded(d.color);
  if (q.color.a == 0) return;
  const bool isInside = !d.inside.empty();
  const Rect shape = moved(d.shape);
  q.rect = isInside ? moved(d.inside) : grown(shape, 3 * d.sigma + 1);
  q.kind = isInside ? Quad::ShadowInside : Quad::Shadow;
  q.paint = put({{shape.x, shape.y, shape.w, shape.h},
                 {d.corners.x[0], d.corners.x[1], d.corners.x[2], d.corners.x[3]},
                 {d.corners.y[0], d.corners.y[1], d.corners.y[2], d.corners.y[3]},
                 {d.sigma, 0, 0, 0}});
  draw(q);
}

void Composer::add(const DrawGlyphs& d, const Resources& resources) {
  constexpr float kUnit = 1.f / kAtlasSize;
  Quad q;
  q.color = faded(d.color);
  if (q.color.a == 0) return;
  q.kind = Quad::Coverage;
  // The empty pixel around each glyph lets its edges fade out.
  const float margin = space_.data || d.scale != 1 ? 0.5f : 0;
  for (const Glyph& g : d.glyphs) {
    const auto w = static_cast<float>(g.width), h = static_cast<float>(g.height);
    if (w == 0 || h == 0) continue;
    q.rect = moved({g.x - margin * d.scale, g.y - margin * d.scale, (w + 2 * margin) * d.scale, (h + 2 * margin) * d.scale});
    q.uv = {(static_cast<float>(g.atlasX) - margin) * kUnit, (static_cast<float>(g.atlasY) - margin) * kUnit, (w + 2 * margin) * kUnit, (h + 2 * margin) * kUnit};
    draw(q, resources.atlas);
  }
}

// ---- State ----

void Composer::push(const PushClip& c) {
  Clip next = clips_.back();
  const auto bounds = space_.data ? space_.transform.boundsOf(c.rect) : std::optional(moved(c.rect));
  const bool isUpright = !space_.data || space_.transform.isUpright();
  if (!c.isOutside && bounds) next.rect = next.rect.intersected(isUpright ? *bounds : grown(*bounds, 1));
  if (next.rect.empty()) next.rect = {};
  const bool isRectangle = isUpright && c.corners.areSquare() && !c.isOutside;
  if (!isRectangle && !next.rect.empty() && next.length < kMaxChain) {
    // One that is only scaled needs no matrix either.
    const bool hasMatrix = space_.data && !isUpright;
    if (hasMatrix && !space_.inverse) {
      next.rect = {};  // seen from the side
    } else {
      const Rect r = hasMatrix ? c.rect : *bounds;
      const Corners k = isUpright && space_.data ? c.corners.scaled(space_.transform.a, space_.transform.d) : c.corners;
      const auto at = put({{r.x, r.y, r.w, r.h},
                           {k.x[0], k.x[1], k.x[2], k.x[3]},
                           {k.y[0], k.y[1], k.y[2], k.y[3]},
                           {static_cast<float>(next.chain), c.isOutside ? 1.f : 0.f, hasMatrix ? 1.f : 0.f, 0}});
      if (hasMatrix) {
        const Transform& m = *space_.inverse;
        put({{m.a, m.c, m.e, 0}, {m.b, m.d, m.f, 0}, {m.g, m.h, m.i, 0}});
      }
      next.chain = at;
      ++next.length;
    }
  }
  clips_.push_back(next);
}

void Composer::push(const PushTransform& t) {
  spaces_.push_back(space_);
  space_.transform = space_.transform * t.transform;
  const Transform& m = space_.transform;
  space_.inverse = m.inverse();
  space_.scale = std::clamp(m.scale(), 1e-4f, 1e4f);
  space_.data = m.isTranslation() ? 0 : put({{m.a, m.c, m.e, 0}, {m.b, m.d, m.f, 0}, {m.g, m.h, m.i, 0},
                                             {std::min(1.5f / space_.scale, 1000.f), 0, 0, 0}});
}

// ---- Targets ----

std::optional<uint32_t> Composer::takeTarget(uint32_t width, uint32_t height) {
  // In steps, so that they can be used again.
  const auto step = [](uint32_t v) { return v <= 64 ? 64 : v <= 256 ? 256 : (v + 255) / 256 * 256; };
  width = step(width);
  height = step(height);
  for (uint32_t i = 0; i < out_.targets.size(); ++i) {
    const Target& t = out_.targets[i];
    if (isTaken_[i] || t.width != width || t.height != height) continue;
    isTaken_[i] = true;
    return i;
  }
  const uint64_t pixels = uint64_t{width} * height;
  if (pixels_ + pixels > kMaxPixels) return std::nullopt;
  pixels_ += pixels;
  out_.targets.push_back({width, height});
  isTaken_.push_back(true);
  return static_cast<uint32_t>(out_.targets.size() - 1);
}

std::optional<Composer::Picture> Composer::takePicture(const Rect& area, float width, float height) {
  if (!(width >= 1 && height >= 1 && width <= kMaxSide && height <= kMaxSide)) return std::nullopt;
  const auto target = takeTarget(static_cast<uint32_t>(width), static_cast<uint32_t>(height));
  if (!target) return std::nullopt;
  return Picture{*target, area, width, height};
}

void Composer::beginPass(uint32_t target, const Rect& area, bool clears) {
  target_ = target;
  area_ = area;
  // One in which nothing has been drawn can be continued.
  if (!out_.passes.empty() && out_.passes.back().count == 0 && !out_.passes.back().clears) out_.passes.pop_back();
  if (!clears && !out_.passes.empty() && out_.passes.back().target == target) return;
  out_.passes.push_back({target, clears, area.x, area.y, static_cast<uint32_t>(out_.batches.size()), 0});
}

std::optional<Composer::Picture> Composer::make(const Rect& area, float width, float height, const std::function<void()>& draw) {
  const auto p = takePicture(area, width, height);
  if (!p) return std::nullopt;
  const uint32_t target = target_;
  const Rect before = area_;
  beginPass(p->target, {0, 0, width, height}, true);
  draw();
  beginPass(target, before, false);
  return p;
}

Rect Composer::wholeOf(const Picture& p) const {
  const Target& t = out_.targets[p.target];
  return {0, 0, p.width / static_cast<float>(t.width), p.height / static_cast<float>(t.height)};
}

// Where one picture is in another, in pixels of that.
Rect Composer::placeOf(const Picture& p, const Picture& in) {
  const float x = in.width / in.area.w, y = in.height / in.area.h;
  return {(p.area.x - in.area.x) * x, (p.area.y - in.area.y) * y, p.area.w * x, p.area.h * y};
}

// Keeps smooth scaling from looking beyond the picture.
uint32_t Composer::limitsOf(const Picture& p) {
  const Target& t = out_.targets[p.target];
  const float w = 0.5f / static_cast<float>(t.width), h = 0.5f / static_cast<float>(t.height);
  const Rect r = wholeOf(p);
  return put({{w, h, r.w - w, r.h - h}});
}

void Composer::replace(Picture& p, const std::optional<Picture>& by) {
  if (!by) return;
  releaseTarget(p.target);
  p = *by;
}

// ---- Filters ----

Composer::Picture Composer::blurred(Picture p, float sigma) {
  if (!(sigma > 0.1f)) return p;
  float sigmaX = sigma * p.width / p.area.w, sigmaY = sigma * p.height / p.area.h;
  while (sigmaX > kMaxSigma || sigmaY > kMaxSigma) {
    const float width = sigmaX > kMaxSigma ? std::max(1.f, std::ceil(p.width / 2)) : p.width;
    const float height = sigmaY > kMaxSigma ? std::max(1.f, std::ceil(p.height / 2)) : p.height;
    if (width == p.width && height == p.height) break;
    // Exactly half as large, so that each pixel is the average of two or four. The
    // last ones reach a bit further then.
    const float x = width == p.width ? 1 : 2 * width / p.width, y = height == p.height ? 1 : 2 * height / p.height;
    const auto smaller = make({p.area.x, p.area.y, p.area.w * x, p.area.h * y}, width, height, [&] {
      Quad q;
      q.rect = q.clip = {0, 0, width, height};
      q.uv = wholeOf(p);
      q.uv.w *= x;
      q.uv.h *= y;
      q.kind = Quad::Image;
      q.paint = limitsOf(p);
      addQuad(q, p.target | kTargetBit, 0, Mixing::Replace);
    });
    if (!smaller) return p;
    replace(p, smaller);
    sigmaX = sigma * p.width / p.area.w;
    sigmaY = sigma * p.height / p.area.h;
  }
  for (const bool isAcross : {true, false}) {
    const float s = std::min(isAcross ? sigmaX : sigmaY, 2 * kMaxSigma);
    if (!(s > 0.1f)) continue;
    const auto next = make(p.area, p.width, p.height, [&] {
      const Target& t = out_.targets[p.target];
      Quad q;
      q.rect = q.clip = {0, 0, p.width, p.height};
      q.uv = wholeOf(p);
      q.kind = Quad::Blur;
      q.paint = put({{isAcross ? 1 / static_cast<float>(t.width) : 0, isAcross ? 0 : 1 / static_cast<float>(t.height), s, 0}});
      limitsOf(p);
      addQuad(q, p.target | kTargetBit, 0, Mixing::Replace);
    });
    replace(p, next);
  }
  return p;
}

Composer::Picture Composer::filtered(Picture p, const std::vector<Filter>& filters, float scale) {
  for (size_t i = 0; i < filters.size(); ++i) {
    const Filter& f = filters[i];
    if (f.kind == Filter::Kind::Blur) {
      p = blurred(p, f.sigma * scale);
      continue;
    }
    if (f.kind == Filter::Kind::Color) {
      size_t end = i + 1;
      while (end < filters.size() && filters[end].kind == Filter::Kind::Color) ++end;
      replace(p, make(p.area, p.width, p.height, [&] {
        Quad q;
        q.rect = q.clip = {0, 0, p.width, p.height};
        q.uv = wholeOf(p);
        q.kind = Quad::Filtered;
        q.paint = put({{static_cast<float>(end - i), 0, 0, 0}});
        for (size_t k = i; k < end; ++k) {
          const auto& m = filters[k].matrix;
          put({{m[0], m[1], m[2], m[3]}, {m[5], m[6], m[7], m[8]}, {m[10], m[11], m[12], m[13]}, {m[15], m[16], m[17], m[18]},
               {m[4], m[9], m[14], m[19]}});
        }
        addQuad(q, p.target | kTargetBit, 0, Mixing::Replace);
      }));
      i = end - 1;
      continue;
    }
    // A shadow: the shape in one colour, blurred, under the picture.
    auto shape = make(p.area, p.width, p.height, [&] {
      Quad q;
      q.rect = q.clip = {0, 0, p.width, p.height};
      q.uv = wholeOf(p);
      q.kind = Quad::Tint;
      q.color = f.color;
      addQuad(q, p.target | kTargetBit, 0, Mixing::Replace);
    });
    if (!shape) continue;
    const Picture shadow = blurred(*shape, f.sigma * scale);
    const float dx = f.dx * scale * p.width / p.area.w, dy = f.dy * scale * p.height / p.area.h;
    replace(p, make(p.area, p.width, p.height, [&] {
      Quad q;
      q.clip = {0, 0, p.width, p.height};
      q.rect = placeOf(shadow, p).translated(dx, dy);
      q.uv = wholeOf(shadow);
      q.kind = Quad::Image;
      q.paint = limitsOf(shadow);
      if (!q.rect.intersected(q.clip).empty()) addQuad(q, shadow.target | kTargetBit);
      q.rect = q.clip;
      q.uv = wholeOf(p);
      q.paint = 0;
      addQuad(q, p.target | kTargetBit);
    }));
    releaseTarget(shadow.target);
  }
  return p;
}

// ---- Layers ----

void Composer::push(const PushLayer& l) {
  Layer layer;
  layer.item = &l;
  layer.isSkipping = isSkipping_;
  layer.opacity = opacity_;
  layer.scale = space_.scale;
  layer.clips = clips_.size();
  layer.parentTarget = target_;
  layer.parentArea = area_;
  // What is visible, and what a filter brings into view.
  const Clip& clip = clips_.back();
  const float reach = reachOf(l.filters, space_.scale);
  Rect area = clip.rect;
  if (!area.empty()) {
    area = grown(area, reach);
    if (const auto b = space_.data ? space_.transform.boundsOf(l.bounds) : std::optional(moved(l.bounds))) area = area.intersected(grown(*b, reach + 1));
    area = roundedOut(area);
  }
  if (area.empty()) {
    isSkipping_ = true;
    layer.isDirect = true;
    layers_.push_back(layer);
    return;
  }
  const auto picture = isSkipping_ || depth_ >= kMaxLayers ? std::nullopt : takePicture(area, area.w, area.h);
  layer.isDirect = !picture;
  if (picture) {
    ++depth_;
    layer.picture = *picture;
    clips_.push_back({area});
    opacity_ = 1;
    beginPass(picture->target, area, true);
  } else {
    opacity_ *= static_cast<float>(l.opacity) / 255;  // about the same
  }
  layers_.push_back(layer);
}

void Composer::beginMask(const BeginMask& m) {
  Layer& layer = layers_.back();
  if (layer.isDirect) {
    isSkipping_ = true;  // shows all of it
    return;
  }
  layer.isLuminance = m.isLuminance;
  layer.mask = takePicture(layer.picture.area, layer.picture.width, layer.picture.height);
  if (layer.mask) {
    beginPass(layer.mask->target, layer.mask->area, true);
  } else {
    isSkipping_ = true;
  }
}

void Composer::drawPicture(const Picture& p, const Clip& clip, uint8_t opacity, BlendMode blend, const Picture* backdrop) {
  if (p.area.intersected(clip.rect).empty()) return;
  Quad q;
  q.rect = p.area;
  q.clip = clip.rect;
  q.clips = clip.chain;
  q.uv = wholeOf(p);
  q.color = {0, 0, 0, faded(opacity)};
  if (backdrop) {
    q.kind = Quad::Blend;
    q.paint = put({{static_cast<float>(blend), backdrop->area.x, backdrop->area.y, 0}});
    return addQuad(q, p.target | kTargetBit, backdrop->target | kTargetBit);
  }
  q.kind = Quad::Image;
  if (p.width != p.area.w || p.height != p.area.h) q.paint = limitsOf(p);
  addQuad(q, p.target | kTargetBit);
}

void Composer::popLayer() {
  Layer layer = layers_.back();
  layers_.pop_back();
  isSkipping_ = layer.isSkipping;
  opacity_ = layer.opacity;
  if (layer.isDirect) return;
  --depth_;
  clips_.resize(layer.clips);
  // Blurred pictures may reach further than what has been drawn.
  Clip clip = clips_.back();
  clip.rect = clip.rect.intersected(layer.picture.area);
  const PushLayer& l = *layer.item;

  // From here on the passes of filters come first, and return to the parent.
  beginPass(layer.parentTarget, layer.parentArea, false);
  Picture p = filtered(layer.picture, l.filters, layer.scale);
  if (layer.mask) {
    const uint32_t target = target_;
    const Rect before = area_;
    beginPass(p.target, {0, 0, p.width, p.height}, false);
    Quad q;
    q.rect = placeOf(*layer.mask, p);
    q.clip = {0, 0, p.width, p.height};
    q.uv = wholeOf(*layer.mask);
    q.color = {0, 0, 0, 255};
    q.kind = layer.isLuminance ? Quad::Luminance : Quad::Image;
    addQuad(q, layer.mask->target | kTargetBit, 0, Mixing::Mask);
    beginPass(target, before, false);
    releaseTarget(layer.mask->target);
  }

  const auto copyBehind = [&](const Rect& area) {
    // The parent is a picture as well, or the canvas.
    const bool isCanvas = target_ == Pass::kCanvas;
    const Rect parent = area_;
    const uint32_t from = target_;
    return make(area, area.w, area.h, [&] {
      const float w = isCanvas ? window_.w : static_cast<float>(out_.targets[from].width);
      const float h = isCanvas ? window_.h : static_cast<float>(out_.targets[from].height);
      Quad q;
      q.rect = q.clip = {0, 0, area.w, area.h};
      q.uv = {(area.x - parent.x) / w, (area.y - parent.y) / h, area.w / w, area.h / h};
      q.color = {0, 0, 0, 255};
      q.kind = Quad::Image;
      addQuad(q, from | kTargetBit, 0, Mixing::Replace);
    });
  };
  if (!l.backdrop.empty()) {
    const Rect area = roundedOut(p.area.intersected(clip.rect)).intersected(area_);
    if (!area.empty()) {
      if (const auto behind = copyBehind(area)) {
        const Picture done = filtered(*behind, l.backdrop, layer.scale);
        drawPicture(done, clip, l.opacity, BlendMode::Normal, nullptr);
        releaseTarget(done.target);
      }
    }
  }
  if (l.blend == BlendMode::Normal) {
    drawPicture(p, clip, l.opacity, l.blend, nullptr);
  } else {
    const auto behind = copyBehind(p.area);
    drawPicture(p, clip, l.opacity, l.blend, behind ? &*behind : nullptr);
    if (behind) releaseTarget(behind->target);
  }
  releaseTarget(p.target);
}

// ---- Items ----

void Composer::add(const std::vector<DisplayItem>& items, const Resources& resources) {
  for (const DisplayItem& item : items) {
    std::visit(
        [&](const auto& i) {
          using T = std::decay_t<decltype(i)>;
          if constexpr (std::is_same_v<T, PushClip> || std::is_same_v<T, PushTransform> || std::is_same_v<T, PushLayer>) {
            push(i);
          } else if constexpr (std::is_same_v<T, PopClip>) {
            clips_.pop_back();
          } else if constexpr (std::is_same_v<T, PopTransform>) {
            space_ = spaces_.back();
            spaces_.pop_back();
          } else if constexpr (std::is_same_v<T, BeginMask>) {
            beginMask(i);
          } else if constexpr (std::is_same_v<T, PopLayer>) {
            popLayer();
          } else if (isSkipping_) {
            return;
          } else if constexpr (std::is_same_v<T, EmbedSurface>) {
            resources.embed(*this, i);
          } else if constexpr (std::is_same_v<T, DrawImage> || std::is_same_v<T, DrawGlyphs>) {
            add(i, resources);
          } else {
            add(i);
          }
        },
        item);
  }
}

}  // namespace twb::gpu
