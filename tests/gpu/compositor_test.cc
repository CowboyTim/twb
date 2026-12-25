#include "gpu/compositor.h"

#include <limits>

#include "gpu/fake_textures.h"
#include "test.h"

using namespace twb::gfx;
using namespace twb::gpu;

namespace {

struct Fixture {
  FakeTextures textures;
  Compositor c{textures};
  Fixture() {
    c.addSurface(Compositor::kRoot);
    c.addSurface(1);
  }
  bool items(std::vector<DisplayItem> list, SurfaceId id = 1) {
    Frame f;
    f.items = std::move(list);
    return c.submit(id, std::move(f));
  }
};

NewImage image(ImageId id, uint32_t w, uint32_t h) {
  return {id, w, h, std::vector<uint8_t>(size_t{w} * h * 4)};
}
bool same(const Rect& a, const Rect& b) {
  return a.x == b.x && a.y == b.y && a.w == b.w && a.h == b.h;
}

}  // namespace

TEST(rejects_bad_geometry) {
  Fixture f;
  EXPECT(f.items({FillRect{{0, 0, 10, 10}, 2, {}}}));
  EXPECT(f.items({}));
  EXPECT(!f.items({FillRect{{0, 0, -1, 10}, 0, {}}}));
  EXPECT(!f.items({FillRect{{0, 0, 1, 1}, -1, {}}}));
  EXPECT(!f.items({FillRect{{0, 0, 1, 1}, 0, {}, -1}}));
  EXPECT(!f.items({FillRect{{1e30f, 0, 1, 1}, 0, {}}}));
  EXPECT(!f.items({FillRect{{std::numeric_limits<float>::quiet_NaN(), 0, 1, 1}, 0, {}}}));
}

TEST(rejects_unbalanced_or_deep_clips) {
  Fixture f;
  EXPECT(f.items({PushClip{}, PopClip{}}));
  EXPECT(!f.items({PushClip{}}));
  EXPECT(!f.items({PopClip{}}));
  EXPECT(!f.items({PopClip{}, PushClip{}}));
  std::vector<DisplayItem> deep(600, PushClip{});
  deep.insert(deep.end(), 600, PopClip{});
  EXPECT(!f.items(deep));
}

TEST(only_the_browser_embeds) {
  Fixture f;
  EXPECT(!f.items({EmbedSurface{1, {}}}));
  EXPECT(!f.items({EmbedSurface{0, {}}}));
  EXPECT(!f.items({EmbedSurface{0, {}}}, Compositor::kRoot));
  EXPECT(f.items({EmbedSurface{1, {}}}, Compositor::kRoot));
  EXPECT(!f.items({}, 99));
}

TEST(checks_glyphs_and_atlas_updates) {
  Fixture f;
  const DrawGlyphs g{{}, {{0, 0, 0, 0, 4, 4}}};
  EXPECT(!f.items({g}));  // no atlas yet
  const auto update = [&](AtlasUpdate u, std::vector<DisplayItem> list = {}) {
    Frame frame;
    frame.atlasUpdates.push_back(std::move(u));
    frame.items = std::move(list);
    return f.c.submit(1, std::move(frame));
  };
  EXPECT(!update({0, 0, 4, 4, std::vector<uint8_t>(15)}));
  EXPECT(!update({2045, 0, 4, 4, std::vector<uint8_t>(16)}));
  EXPECT(!update({0, 65535, 4, 4, std::vector<uint8_t>(16)}));
  EXPECT(!update({0, 0, 0, 4, {}}));
  EXPECT(f.textures.live.empty());  // rejected frames leave no trace
  EXPECT(update({2044, 0, 4, 4, std::vector<uint8_t>(16)}, {g}));
  EXPECT(!f.items({DrawGlyphs{{}, {{0, 0, 2045, 0, 4, 4}}}}));
}

TEST(tracks_images) {
  Fixture f;
  const auto submit = [&](std::vector<ImageId> removed, std::vector<NewImage> added,
                          std::vector<DisplayItem> list = {}) {
    Frame frame;
    frame.removedImages = std::move(removed);
    frame.newImages = std::move(added);
    frame.items = std::move(list);
    return f.c.submit(1, std::move(frame));
  };
  EXPECT(!submit({}, {}, {DrawImage{{}, 7}}));
  EXPECT(submit({}, {image(7, 2, 2)}, {DrawImage{{}, 7}}));
  EXPECT(!submit({}, {image(7, 2, 2)}));                         // id in use
  EXPECT(!submit({}, {image(8, 2, 2), image(8, 2, 2)}));
  EXPECT(!submit({}, {}, {DrawImage{{}, 7, 255, -1}}));
  EXPECT(!submit({}, {}, {DrawImage{{}, 7, 255, 0, {0, 0, -1, 1}}}));
  EXPECT(submit({7}, {image(7, 4, 4)}, {DrawImage{{}, 7}}));     // replaced
  EXPECT(!submit({7}, {}, {DrawImage{{}, 7}}));                  // used after removal
  EXPECT(!submit({9}, {}));
  EXPECT(!submit({7, 7}, {}));
  EXPECT(!submit({}, {image(9, 0, 5)}));
  EXPECT(!submit({}, {{9, 65536, 65536, {}}}));                  // size overflows 32 bits
  EXPECT(!submit({}, {{9, 2, 2, std::vector<uint8_t>(15)}}));
  EXPECT_EQ(f.textures.live.size(), 1u);
  f.c.removeSurface(1);
  EXPECT(f.textures.live.empty());
}

TEST(composes_embedded_surfaces) {
  Fixture f;
  EXPECT(f.items({FillRect{{0, 0, 500, 500}, 0, {1, 0, 0, 255}}, PushClip{{10, 10, 20, 20}},
                  FillRect{{0, 0, 500, 500}, 0, {2, 0, 0, 255}}, PopClip{}}));
  EXPECT(f.items({EmbedSurface{1, {100, 50, 25, 30}}, EmbedSurface{2, {0, 0, 9, 9}}},
                 Compositor::kRoot));
  const DrawList list = f.c.compose(200, 200);
  EXPECT_EQ(list.quads.size(), 2u);
  if (list.quads.size() != 2) return;
  EXPECT(same(list.quads[0].rect, {100, 50, 500, 500}));
  EXPECT(same(list.quads[0].clip, {100, 50, 25, 30}));  // cannot draw outside its place
  EXPECT(same(list.quads[1].clip, {110, 60, 15, 20}));
  f.c.removeSurface(1);
  EXPECT(f.c.compose(200, 200).quads.empty());
}

TEST(batches_by_texture) {
  Fixture f;
  Frame frame;
  frame.newImages = {image(1, 1, 1), image(2, 1, 1)};
  const Rect r{0, 0, 5, 5};
  frame.items = {FillRect{r, 0, {}}, DrawImage{r, 1}, FillRect{r, 0, {}}, DrawImage{r, 1},
                 DrawImage{r, 2}, FillRect{{900, 0, 5, 5}, 0, {}}};
  EXPECT(f.c.submit(Compositor::kRoot, std::move(frame)));
  const DrawList list = f.c.compose(100, 100);
  EXPECT_EQ(list.batches.size(), 2u);
  EXPECT_EQ(list.quads.size(), 5u);  // the last one is out of view
  EXPECT_EQ(list.batches[0].count, 4u);
  EXPECT_EQ(list.batches[1].first, 4u);
  EXPECT_EQ(list.batches[1].count, 1u);
}

TEST(rejects_what_does_not_nest) {
  Fixture f;
  EXPECT(f.items({PushTransform{}, PushClip{}, PopClip{}, PopTransform{}}));
  EXPECT(!f.items({PushTransform{}, PushClip{}, PopTransform{}, PopClip{}}));
  EXPECT(f.items({PushLayer{}, BeginMask{}, PopLayer{}}));
  EXPECT(!f.items({BeginMask{}}));
  EXPECT(!f.items({PushLayer{}, BeginMask{}, BeginMask{}, PopLayer{}}));
  EXPECT(!f.items({PushLayer{}, PopClip{}}));
}

TEST(rejects_bad_paint) {
  Fixture f;
  const auto gradient = [](std::vector<Gradient::Stop> stops) { return FillGradient{{0, 0, 9, 9}, 0, {Gradient::Kind::Linear, false, 0, 0, 9, 9, std::move(stops)}}; };
  EXPECT(f.items({gradient({{0, {}}, {1, {}}})}));
  EXPECT(!f.items({gradient({})}));
  EXPECT(!f.items({gradient({{1, {}}, {0, {}}})}));  // the wrong way round
  EXPECT(!f.items({gradient(std::vector<Gradient::Stop>(200))}));
  EXPECT(!f.items({DrawShadow{{0, 0, 9, 9}, 0, {}, -1}}));
  Transform t;
  t.g = std::numeric_limits<float>::infinity();
  EXPECT(!f.items({PushTransform{t}, PopTransform{}}));
  EXPECT(!f.items({PushLayer{{}, 255, {}, std::vector<Filter>(50), {}}, PopLayer{}}));
}

TEST(layers_get_passes) {
  Fixture f;
  const FillRect fill{{0, 0, 500, 500}, 0, {1, 0, 0, 255}};
  EXPECT(f.items({fill, PushLayer{{10, 10, 20, 20}, 128, {}, {}, {}}, fill, PopLayer{}, fill}));
  EXPECT(f.items({EmbedSurface{1, {100, 50, 25, 30}}}, Compositor::kRoot));
  DrawList list = f.c.compose(200, 200);
  EXPECT_EQ(list.passes.size(), 3u);
  EXPECT_EQ(list.targets.size(), 1u);
  // Ones that cannot be seen cost nothing.
  EXPECT(f.items({fill, PushLayer{{50, 10, 20, 20}, 128, {}, {}, {}}, fill, PopLayer{}, fill}));
  list = f.c.compose(200, 200);
  EXPECT_EQ(list.passes.size(), 1u);
  EXPECT(list.targets.empty());
  // Too many within each other: the inner ones are drawn without.
  std::vector<DisplayItem> deep(100, PushLayer{{0, 0, 20, 20}, 250, {}, {}, {}});
  deep.push_back(fill);
  deep.insert(deep.end(), 100, PopLayer{});
  EXPECT(f.items(deep));
  EXPECT(f.c.compose(200, 200).targets.size() < 20);
}
