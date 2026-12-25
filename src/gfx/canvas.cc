#include "gfx/canvas.h"

#include <bit>
#include <cmath>

namespace twb::gfx {

void GlyphCache::clear() {
  entries_.clear();
  updates_.clear();
  shelfX_ = shelfY_ = shelfHeight_ = 0;
}

std::optional<GlyphCache::Entry> GlyphCache::find(const Font& font, uint32_t glyph, float size,
                                                  unsigned quarter) {
  const Key key{font.id(), glyph, std::bit_cast<uint32_t>(size), quarter};
  if (const auto it = entries_.find(key); it != entries_.end()) return it->second;

  Entry e;
  auto bitmap = font.rasterize(glyph, size, static_cast<float>(quarter) / 4);
  if (bitmap && bitmap->width > 0 && bitmap->height > 0 && bitmap->width < kAtlasSize &&
      bitmap->height < kAtlasSize) {
    // One pixel between glyphs, so that filtering never mixes neighbours.
    if (shelfX_ + bitmap->width > kAtlasSize) {
      shelfY_ += shelfHeight_ + 1;
      shelfX_ = shelfHeight_ = 0;
    }
    if (shelfY_ + bitmap->height > kAtlasSize) return std::nullopt;
    e = {bitmap->left, bitmap->top, static_cast<uint16_t>(shelfX_), static_cast<uint16_t>(shelfY_),
         bitmap->width, bitmap->height};
    shelfX_ += bitmap->width + 1u;
    shelfHeight_ = std::max<uint32_t>(shelfHeight_, bitmap->height);
    updates_.push_back({e.x, e.y, e.width, e.height, std::move(bitmap->coverage)});
  }
  return entries_.emplace(key, e).first->second;
}

void Canvas::drawText(const Font& font, float size, float x, float baseline, Color c,
                      const ShapedText& t, float scale) {
  DrawGlyphs run;
  run.color = c;
  x += dx_;
  baseline += dy_;
  const bool isExact = scales_.empty();
  if (!isExact) run.scale = 1 / zoom_;
  for (const ShapedGlyph& g : t.glyphs) {
    float gx = x + g.x * scale, whole = gx;
    unsigned quarter = 0;
    if (isExact) {
      // Horizontal positions keep quarter pixels, for even spacing.
      gx = std::round(gx * 4) / 4;
      whole = std::floor(gx);
      quarter = static_cast<unsigned>((gx - whole) * 4);
    }
    const auto e = glyphs_.find(font, g.id, size * scale * zoom_, quarter);
    if (!e) {
      atlasFull_ = true;
      continue;
    }
    if (e->width == 0) continue;
    const float y = baseline + g.y * scale;
    run.glyphs.push_back({whole + static_cast<float>(e->left) * run.scale,
                          (isExact ? std::round(y) : y) + static_cast<float>(e->top) * run.scale, e->x, e->y,
                          e->width, e->height});
  }
  if (!run.glyphs.empty()) frame_.items.push_back(std::move(run));
}

void Canvas::fillGradient(FillGradient g) {
  g.rect = at(g.rect);
  if (!g.tile.empty()) g.tile = at(g.tile);
  g.gradient.x += dx_;
  g.gradient.y += dy_;
  if (g.gradient.kind == Gradient::Kind::Linear) {
    g.gradient.x2 += dx_;
    g.gradient.y2 += dy_;
  }
  frame_.items.push_back(std::move(g));
}

void Canvas::drawShadow(DrawShadow s) {
  s.shape = at(s.shape);
  if (!s.inside.empty()) s.inside = at(s.inside);
  frame_.items.push_back(s);
}

void Canvas::pushTransform(const Transform& t, float x, float y) {
  // Everything is moved by the offset first, also within the transform.
  begin(PushTransform{Transform::translation(dx_, dy_) * t * Transform::translation(-dx_, -dy_)}, PopTransform{});
  scales_.push_back(zoom_);
  // In steps, so that an animation does not need new glyphs in every frame.
  const float wanted = zoom_ * t.scaleAt(x, y);
  float step = 1;
  while (step < wanted && step < 8) step *= 1.4142135f;
  while (step > wanted * 1.4142135f && step > 0.1f) step /= 1.4142135f;
  zoom_ = std::abs(step - 1) < 0.01f ? 1 : step;
}

void Canvas::pop() {
  if (open_.empty()) return;
  if (std::holds_alternative<PopTransform>(open_.back())) {
    zoom_ = scales_.back();
    scales_.pop_back();
  }
  if (open_.size() <= kMaxOpen) frame_.items.push_back(open_.back());
  open_.pop_back();
}

Frame Canvas::finish() {
  frame_.atlasUpdates = glyphs_.takeUpdates();
  return std::move(frame_);
}

}  // namespace twb::gfx
