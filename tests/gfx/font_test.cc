// Fonts from tests/gfx/fonts, whose glyphs are boxes of known sizes. At size
// 100, ten font units are a pixel.

#include "gfx/font.h"

#include <fcntl.h>

#include <cmath>
#include <array>
#include <cstdint>
#include <string>
#include <thread>
#include <vector>

#include "test.h"

using namespace twb;
using namespace twb::gfx;

namespace {

UniqueFd fixture(const char* name) {
  return UniqueFd(::open((std::string(TWB_FONT_DIR "/") + name).c_str(), O_RDONLY | O_CLOEXEC));
}

std::unique_ptr<Font> variable(FontOptions options = {}) {
  return Font::create(fixture("variable.ttf"), options);
}

bool near(float a, float b) { return std::abs(a - b) < 0.02f; }

struct Box {
  int left, top, width, height;
  bool operator==(const Box&) const = default;
};
std::ostream& operator<<(std::ostream& out, const Box& b) {
  return out << b.left << ',' << b.top << ' ' << b.width << 'x' << b.height;
}
Box boxOf(const Font& f, const char* text, float size = 100) {
  const auto b = f.rasterize(f.shape(text, size).glyphs.at(0).id, size, 0);
  return b ? Box{b->left, b->top, b->width, b->height} : Box{};
}

}  // namespace

TEST(metrics) {
  const auto f = variable();
  EXPECT(f != nullptr);
  if (!f) return;
  EXPECT(near(f->ascent(100), 80));
  EXPECT(near(f->descent(100), 20));
  EXPECT(near(f->xHeight(100), 50));
  EXPECT(near(f->underlinePosition(100), 10));
  EXPECT(near(f->underlineThickness(100), 5));
  EXPECT(near(f->xHeight(50), 25));
}

TEST(glyph_coverage) {
  const auto f = variable();
  EXPECT(f && f->hasGlyph('H') && f->hasGlyph(' '));
  EXPECT(f && !f->hasGlyph('A') && !f->hasGlyph(0x1F600) && !f->hasGlyph(0xFFFFFFFF));
}

TEST(collections) {
  const auto first = Font::create(fixture("collection.ttc"));
  const auto second = Font::create(fixture("collection.ttc"), 1);
  EXPECT(first && first->hasGlyph('H') && !first->hasGlyph('x') && first->weight() == 400);
  EXPECT(second && !second->hasGlyph('H') && second->hasGlyph('x') && second->weight() == 700);
  EXPECT(second && second->shape("x", 100).glyphs.at(0).id != 0);
  EXPECT(!Font::create(fixture("collection.ttc"), 2));
  EXPECT(!Font::create(fixture("collection.ttc"), -1));
  EXPECT(!Font::create(fixture("collection.ttc"), 1 << 16));
}

TEST(weight_axis) {
  const auto regular = variable();
  const auto heavy = variable({.weight = 900});
  const auto between = variable({.weight = 650});
  const auto beyond = variable({.weight = 1000});
  if (!regular || !heavy || !between || !beyond) {
    EXPECT(false);
    return;
  }
  EXPECT_EQ(regular->weight(), 400);
  EXPECT_EQ(between->weight(), 650);
  EXPECT_EQ(beyond->weight(), 900);
  // Both libraries must see the change: HarfBuzz for widths, FreeType for shapes.
  EXPECT(near(regular->shape("H", 100).width, 50));
  EXPECT(near(between->shape("H", 100).width, 60));
  EXPECT(near(heavy->shape("H", 100).width, 70));
  EXPECT_EQ(boxOf(*regular, "H"), (Box{10, -70, 10, 70}));
  EXPECT_EQ(boxOf(*between, "H"), (Box{10, -70, 20, 70}));
  EXPECT_EQ(boxOf(*heavy, "H"), (Box{10, -70, 30, 70}));
  EXPECT(!heavy->needsSyntheticBold(700));
}

TEST(synthetic_bold) {
  const auto plain = Font::create(fixture("collection.ttc"));
  const auto bold = Font::create(fixture("collection.ttc"), {.weight = 700, .syntheticBold = true});
  if (!plain || !bold) {
    EXPECT(false);
    return;
  }
  EXPECT(plain->needsSyntheticBold(700) && !plain->needsSyntheticBold(500));
  // 1/24 em: 4 pixels at this size. The bottom stays on the baseline.
  EXPECT_EQ(boxOf(*plain, "H", 96), (Box{9, -68, 11, 68}));
  EXPECT_EQ(boxOf(*bold, "H", 96), (Box{9, -72, 15, 72}));
  EXPECT(std::abs(bold->shape("HH", 96).width - plain->shape("HH", 96).width - 8) < 0.2f);
}

TEST(synthetic_italic) {
  const auto plain = Font::create(fixture("collection.ttc"));
  const auto italic = Font::create(fixture("collection.ttc"), {.syntheticItalic = true});
  if (!plain || !italic) {
    EXPECT(false);
    return;
  }
  EXPECT(plain->needsSyntheticItalic(true) && !plain->needsSyntheticItalic(false));
  // The top moves right by a quarter of the height, the bottom stays.
  EXPECT_EQ(boxOf(*italic, "H"), (Box{10, -70, 28, 70}));
  EXPECT(near(italic->shape("H", 100).width, plain->shape("H", 100).width));
}

TEST(clusters_and_advances) {
  const auto f = Font::create(fixture("collection.ttc"), 1);
  if (!f) return;
  const auto ltr = f->shape("x\u05D0x", 100);  // the middle one takes two bytes
  EXPECT_EQ(ltr.glyphs.size(), 3u);
  EXPECT(ltr.glyphs.at(1).cluster == 1 && ltr.glyphs.at(2).cluster == 3);
  EXPECT(near(ltr.glyphs.at(2).x, 100) && near(ltr.glyphs.at(2).advance, 50));

  const auto rtl = f->shape("\u05D0\u05D1", 100, true);
  EXPECT_EQ(rtl.glyphs.size(), 2u);
  EXPECT(rtl.glyphs.at(0).cluster == 2 && rtl.glyphs.at(1).cluster == 0);
  EXPECT(rtl.glyphs.at(0).x < rtl.glyphs.at(1).x && near(rtl.width, 100));
  // The caller decides on the direction, not the script.
  EXPECT(f->shape("\u05D0\u05D1", 100).glyphs.at(0).cluster == 0);
}

TEST(packed_fonts) {
  const auto read = [](const char* name) {
    std::vector<uint8_t> out(10000);
    const auto n = ::read(fixture(name).get(), out.data(), out.size());
    out.resize(static_cast<size_t>(std::max<ssize_t>(n, 0)));
    return out;
  };
  for (const char* name : {"variable.ttf", "variable.woff", "variable.woff2"}) {
    const FontData data = Font::unpack(read(name));
    const auto f = data ? Font::create(data, {.weight = 900}) : nullptr;
    EXPECT(f != nullptr);
    if (!f) continue;
    EXPECT(near(f->shape("H", 100).width, 70));
    EXPECT_EQ(boxOf(*f, "H"), (Box{10, -70, 30, 70}));
    auto cut = read(name);
    cut.resize(cut.size() / 2);
    const FontData rest = Font::unpack(std::move(cut));
    EXPECT(!rest || !Font::create(rest, FontOptions()));
  }
  EXPECT(!Font::unpack({}));
}

TEST(adjusted_metrics) {
  const auto f = variable({.sizeAdjust = 2, .ascent = 0.5f, .descent = 0.25f});
  if (!f) return;
  EXPECT(near(f->shape("H", 100).width, 100));
  EXPECT_EQ(boxOf(*f, "H"), (Box{20, -140, 20, 140}));
}

// A font made on a thread that has ended, which had its own FreeType library. The font still has
// to work, and to be freed, after that: its faces need the library.
TEST(font_outlives_its_thread) {
  const Box here = boxOf(*variable(), "H");
  EXPECT(here.width > 0);
  std::unique_ptr<Font> font;
  std::thread([&font] { font = variable(); }).join();
  EXPECT(font != nullptr);
  if (!font) return;
  // A new thread gets the memory of the ended one, so the memory of a library freed with it is
  // overwritten here.
  std::thread([] {
    std::vector<std::unique_ptr<std::array<uint8_t, 64>>> junk;
    for (int i = 0; i < 4096; ++i) junk.push_back(std::make_unique<std::array<uint8_t, 64>>(std::array<uint8_t, 64>{}));
    for (auto& block : junk) block->fill(0xA5);
  }).join();
  EXPECT_EQ(boxOf(*font, "H"), here);
  font.reset();
}
