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
  for (const ShapedGlyph& g : t.glyphs) {
    // Horizontal positions keep quarter pixels, for even spacing.
    const float gx = std::round((x + g.x * scale) * 4) / 4;
    const float whole = std::floor(gx);
    const auto e = glyphs_.find(font, g.id, size * scale, static_cast<unsigned>((gx - whole) * 4));
    if (!e) {
      atlasFull_ = true;
      continue;
    }
    if (e->width == 0) continue;
    run.glyphs.push_back({whole + static_cast<float>(e->left),
                          std::round(baseline + g.y * scale) + static_cast<float>(e->top), e->x, e->y,
                          e->width, e->height});
  }
  if (!run.glyphs.empty()) frame_.items.push_back(std::move(run));
}

Frame Canvas::finish() {
  frame_.atlasUpdates = glyphs_.takeUpdates();
  return std::move(frame_);
}

}  // namespace twb::gfx
