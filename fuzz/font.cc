#include "gfx/font.h"

// Fonts from the web, as the renderer uses them.
extern "C" int LLVMFuzzerTestOneInput(const uint8_t* data, size_t size) {
  using twb::gfx::Font;
  const twb::gfx::FontData file = Font::unpack({data, data + size});
  if (!file) return 0;
  const auto font = Font::create(file, {.weight = 650, .sizeAdjust = 1.5f});
  if (!font) return 0;
  const auto text = font->shape("Hx fi\u05D0", 30);
  for (const auto& g : text.glyphs) font->rasterize(g.id, 30, 0.25f);
  font->ascent(30);
  font->xHeight(30);
  return 0;
}
