#include <cmath>
#include <set>

#include "gfx/canvas.h"
#include "gfx/png.h"
#include "test.h"

using namespace twb;
using namespace twb::gfx;

namespace {
std::unique_ptr<Font> font() { return Font::create(openSystemFont()); }
}  // namespace

TEST(font_shapes_text) {
  const auto f = font();
  EXPECT(f != nullptr);
  if (!f) return;
  const auto a = f->shape("AAAA", 20);
  EXPECT_EQ(a.glyphs.size(), 4u);
  EXPECT(a.width > 20 && a.width < 80);
  EXPECT(std::abs(f->shape("AAAA", 40).width - 2 * a.width) < 0.01f);
  EXPECT(f->shape("AV", 100).width < f->shape("A", 100).width + f->shape("V", 100).width);
  EXPECT_EQ(f->shape("", 20).glyphs.size(), 0u);
  EXPECT_EQ(f->shape("\xFF", 20).glyphs.size(), 1u);  // replacement character
}

TEST(font_rasterizes) {
  const auto f = font();
  if (!f) return;
  const uint32_t id = f->shape("H", 32).glyphs[0].id;
  const auto bitmap = f->rasterize(id, 32, 0);
  EXPECT(bitmap && bitmap->height > 15 && bitmap->height < 32 && bitmap->top < 0);
  EXPECT(bitmap && bitmap->coverage.size() == size_t{bitmap->width} * bitmap->height);
  const auto space = f->rasterize(f->shape(" ", 32).glyphs[0].id, 32, 0);
  EXPECT(space && space->width == 0);
  EXPECT(!f->rasterize(0xFFFFFF, 32, 0));
}

TEST(font_rejects_other_files) {
  EXPECT(!Font::create(UniqueFd()));
  const auto text = ipc::SharedBlob::create(std::vector<uint8_t>(1000, 'x'));
  EXPECT(!Font::create(text.fd));
}

TEST(glyphs_are_sent_once_and_do_not_overlap) {
  const auto f = font();
  if (!f) return;
  GlyphCache cache;
  const auto paint = [&](Canvas& c) { c.drawText(*f, 24, 0, 30, {}, f->shape("Hello, hello world", 24)); };
  const Frame first = recordFrame(cache, paint);
  EXPECT(!first.atlasUpdates.empty());
  EXPECT(recordFrame(cache, paint).atlasUpdates.empty());

  std::set<std::pair<int, int>> used;
  for (const AtlasUpdate& u : first.atlasUpdates) {
    for (int y = u.y; y < u.y + u.height; ++y) {
      for (int x = u.x; x < u.x + u.width; ++x) EXPECT(used.emplace(x, y).second);
    }
  }
}

TEST(full_atlas_starts_over) {
  const auto f = font();
  if (!f) return;
  GlyphCache cache;
  const std::string text = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz";
  bool restarted = false;
  for (int size = 100; size < 140; ++size) {
    const auto s = static_cast<float>(size);
    const auto shaped = f->shape(text, s);
    const Frame frame = recordFrame(cache, [&](Canvas& c) { c.drawText(*f, s, 0, 0, {}, shaped); });
    // Whatever happens, every glyph is there.
    EXPECT_EQ(std::get<DrawGlyphs>(frame.items.at(0)).glyphs.size(), text.size());
    restarted |= size > 100 && frame.atlasUpdates.at(0).x == 0 && frame.atlasUpdates.at(0).y == 0;
  }
  EXPECT(restarted);
}

TEST(frame_roundtrip) {
  Frame f;
  f.newImages.push_back({5, 1, 1, {1, 2, 3, 4}});
  f.items.push_back(FillRect{{1, 2, 3, 4}, 5, {6, 7, 8, 9}});
  f.items.push_back(DrawGlyphs{{}, {{1, 2, 3, 4, 5, 6}}});
  const auto g = unpackFrame(packFrame(f));
  EXPECT(g && g->items.size() == 2 && g->newImages.at(0).rgba == f.newImages[0].rgba);
  EXPECT(g && std::get<FillRect>(g->items[0]).color.a == 9);
  EXPECT(g && std::get<DrawGlyphs>(g->items[1]).glyphs[0].height == 6);
  const std::vector<uint8_t> junk(64, 0xEE);
  EXPECT(!unpackFrame(ipc::SharedBlob::create(junk)));
}
