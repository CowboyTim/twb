#pragma once

#include <map>
#include <optional>
#include <tuple>
#include <vector>

#include "gfx/display_list.h"
#include "gfx/font.h"

namespace twb::gfx {

// Packs glyph bitmaps into the surface's atlas. Lives as long as the surface.
class GlyphCache {
 public:
  struct Entry {
    int left = 0, top = 0;
    uint16_t x = 0, y = 0, width = 0, height = 0;  // width 0: nothing to draw
  };

  // Returns nullopt if the atlas is full.
  std::optional<Entry> find(const Font& font, uint32_t glyph, float size, unsigned quarter);
  void clear();
  // The changes since the last call.
  std::vector<AtlasUpdate> takeUpdates() { return std::exchange(updates_, {}); }

 private:
  using Key = std::tuple<uint32_t, uint32_t, uint32_t, unsigned>;  // font, glyph, size, quarter
  std::map<Key, Entry> entries_;
  std::vector<AtlasUpdate> updates_;
  // Rows of glyphs ("shelves"), filled left to right.
  uint32_t shelfX_ = 0, shelfY_ = 0, shelfHeight_ = 0;
};

// Records drawing commands into a Frame.
class Canvas {
 public:
  explicit Canvas(GlyphCache& glyphs) : glyphs_(glyphs) {}

  void fillRect(const Rect& r, Color c) { frame_.items.push_back(FillRect{r, 0, c}); }
  void fillRoundedRect(const Rect& r, float radius, Color c) {
    frame_.items.push_back(FillRect{r, radius, c});
  }
  void strokeRect(const Rect& r, float radius, float thickness, Color c) {
    frame_.items.push_back(FillRect{r, radius, c, thickness});
  }
  void drawImage(const Rect& r, ImageId image) { frame_.items.push_back(DrawImage{r, image}); }
  void drawImage(const DrawImage& image) { frame_.items.push_back(image); }
  // `size` is what the text was shaped at. It is drawn `scale` times as large,
  // with the start of its baseline at (x, baseline) in device pixels.
  void drawText(const Font& font, float size, float x, float baseline, Color c, const ShapedText& t,
                float scale = 1);
  void embed(SurfaceId surface, const Rect& r) { frame_.items.push_back(EmbedSurface{surface, r}); }
  void pushClip(const Rect& r) { frame_.items.push_back(PushClip{r}); }
  void popClip() { frame_.items.push_back(PopClip{}); }

  void addImage(NewImage image) { frame_.newImages.push_back(std::move(image)); }
  void removeImage(ImageId id) { frame_.removedImages.push_back(id); }

  // Glyphs were left out because the atlas is full.
  bool atlasFull() const { return atlasFull_; }
  Frame finish();

 private:
  GlyphCache& glyphs_;
  Frame frame_;
  bool atlasFull_ = false;
};

// Runs paint(canvas), and once more with an empty atlas if that was full.
template <typename Paint>
Frame recordFrame(GlyphCache& glyphs, Paint paint) {
  Canvas canvas(glyphs);
  paint(canvas);
  if (!canvas.atlasFull()) return canvas.finish();
  glyphs.clear();
  Canvas again(glyphs);
  paint(again);
  return again.finish();
}

}  // namespace twb::gfx
