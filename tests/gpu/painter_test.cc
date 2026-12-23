// Draws with whatever Vulkan device there is and checks single pixels.

#include "gpu/painter.h"

#include <array>
#include <cstdlib>

#include "gpu/compositor.h"
#include "test.h"

using namespace twb::gfx;
using namespace twb::gpu;

namespace {

Painter& painter() {
  static const std::unique_ptr<Painter> p = Painter::open(nullptr);
  return *p;
}

struct Picture {
  uint32_t w = 0, h = 0;
  std::vector<uint8_t> rgba;

  void expect(uint32_t x, uint32_t y, std::array<int, 3> want, int line, int tolerance = 1) const {
    for (size_t i = 0; i < 3; ++i) {
      const int got = rgba.at((size_t{y} * w + x) * 4 + i);
      if (std::abs(got - want[i]) > tolerance) {
        twb::test::fail(__FILE__, line) << "pixel " << x << ',' << y << " channel " << i << ": "
                                        << got << ", expected " << want[i] << '\n';
      }
    }
  }
};
#define EXPECT_PIXEL(p, x, y, ...) (p).expect(x, y, {__VA_ARGS__}, __LINE__)

Picture render(Frame frame, uint32_t w = 40, uint32_t h = 40) {
  Compositor c(painter());
  c.addSurface(Compositor::kRoot);
  EXPECT(c.submit(Compositor::kRoot, std::move(frame)));
  painter().draw(w, h, c.compose(w, h));
  Picture p;
  p.rgba = painter().readback(p.w, p.h);
  EXPECT(p.w == w && p.h == h);
  return p;
}
Picture render(std::vector<DisplayItem> items) {
  Frame f;
  f.items = std::move(items);
  return render(std::move(f));
}

constexpr Color kRed{255, 0, 0, 255};

}  // namespace

TEST(background_is_white) {
  const auto p = render(std::vector<DisplayItem>{});
  EXPECT_PIXEL(p, 0, 0, 255, 255, 255);
  EXPECT_PIXEL(p, 39, 39, 255, 255, 255);
}

TEST(rect_covers_exact_pixels) {
  const auto p = render({FillRect{{10, 5, 3, 4}, 0, kRed}});
  EXPECT_PIXEL(p, 10, 5, 255, 0, 0);
  EXPECT_PIXEL(p, 12, 8, 255, 0, 0);
  EXPECT_PIXEL(p, 9, 5, 255, 255, 255);
  EXPECT_PIXEL(p, 13, 5, 255, 255, 255);
  EXPECT_PIXEL(p, 10, 4, 255, 255, 255);
  EXPECT_PIXEL(p, 10, 9, 255, 255, 255);
}

TEST(fractional_edges_are_blended) {
  const auto p = render({FillRect{{10.5f, 5, 10, 10}, 0, kRed}});
  EXPECT_PIXEL(p, 10, 10, 255, 128, 128);
  EXPECT_PIXEL(p, 20, 10, 255, 128, 128);
  EXPECT_PIXEL(p, 11, 10, 255, 0, 0);
}

TEST(alpha_blends_in_order) {
  const auto p = render({FillRect{{0, 0, 40, 40}, 0, {0, 0, 0, 255}},
                         FillRect{{0, 0, 40, 40}, 0, {255, 255, 0, 128}}});
  EXPECT_PIXEL(p, 20, 20, 128, 128, 0);
}

TEST(corners_are_round) {
  const auto p = render({FillRect{{0, 0, 40, 40}, 20, kRed}});
  EXPECT_PIXEL(p, 0, 0, 255, 255, 255);
  EXPECT_PIXEL(p, 4, 4, 255, 255, 255);
  EXPECT_PIXEL(p, 8, 8, 255, 0, 0);
  EXPECT_PIXEL(p, 20, 1, 255, 0, 0);
}

TEST(clips_nest) {
  const auto p = render({PushClip{{5, 5, 20, 20}}, PushClip{{15, 0, 40, 40}},
                         FillRect{{0, 0, 40, 40}, 0, kRed}, PopClip{}, PopClip{},
                         FillRect{{30, 30, 5, 5}, 0, {0, 0, 255, 255}}});
  EXPECT_PIXEL(p, 15, 5, 255, 0, 0);
  EXPECT_PIXEL(p, 24, 24, 255, 0, 0);
  EXPECT_PIXEL(p, 14, 10, 255, 255, 255);
  EXPECT_PIXEL(p, 25, 10, 255, 255, 255);
  EXPECT_PIXEL(p, 32, 32, 0, 0, 255);
}

TEST(images_are_the_right_way_up) {
  Frame f;
  f.newImages.push_back({1, 2, 2, {255, 0, 0, 255, 0, 255, 0, 255, 0, 0, 255, 255, 0, 0, 0, 0}});
  f.items.push_back(DrawImage{{0, 0, 40, 40}, 1});
  const auto p = render(std::move(f));
  EXPECT_PIXEL(p, 2, 2, 255, 0, 0);
  EXPECT_PIXEL(p, 37, 2, 0, 255, 0);
  EXPECT_PIXEL(p, 2, 37, 0, 0, 255);
  EXPECT_PIXEL(p, 37, 37, 255, 255, 255);  // transparent
}

TEST(borders_leave_the_middle_free) {
  const auto p = render({FillRect{{5, 5, 30, 30}, 0, kRed, 4}, FillRect{{12, 12, 16, 16}, 8, kRed, 2}});
  EXPECT_PIXEL(p, 5, 5, 255, 0, 0);
  EXPECT_PIXEL(p, 8, 20, 255, 0, 0);
  EXPECT_PIXEL(p, 9, 20, 255, 255, 255);
  EXPECT_PIXEL(p, 34, 34, 255, 0, 0);
  EXPECT_PIXEL(p, 12, 12, 255, 255, 255);  // outside the round corner
  p.expect(20, 12, {255, 0, 0}, __LINE__, 8);  // a circle, so not quite covered
  EXPECT_PIXEL(p, 20, 20, 255, 255, 255);
}

TEST(images_repeat_fade_and_have_round_corners) {
  Frame f;
  f.newImages.push_back({1, 2, 1, {255, 0, 0, 255, 0, 0, 255, 255}});
  f.newImages.push_back({2, 1, 1, {0, 0, 0, 255}});
  f.items.push_back(DrawImage{{0, 0, 40, 10}, 1, 255, 0, {-4, 0, 16, 10}});
  f.items.push_back(DrawImage{{0, 10, 10, 10}, 2, 51});
  f.items.push_back(DrawImage{{20, 20, 20, 20}, 2, 255, 10});
  const auto p = render(std::move(f));
  // Filtering blends the colours a little here.
  p.expect(0, 5, {255, 0, 0}, __LINE__, 20);
  p.expect(8, 5, {0, 0, 255}, __LINE__, 20);
  p.expect(16, 5, {255, 0, 0}, __LINE__, 20);
  EXPECT_PIXEL(p, 5, 15, 204, 204, 204);
  EXPECT_PIXEL(p, 20, 20, 255, 255, 255);
  EXPECT_PIXEL(p, 30, 30, 0, 0, 0);
}

// Without smaller copies, only a few of the pixels would count.
TEST(large_images_are_averaged) {
  Frame f;
  NewImage image{1, 640, 640, {}};
  for (uint32_t i = 0; i < 640 * 640; ++i) {
    const uint8_t v = (i % 640) % 8 == 0 ? 255 : 0;
    image.rgba.insert(image.rgba.end(), {v, v, v, 255});
  }
  f.newImages.push_back(std::move(image));
  f.items.push_back(DrawImage{{0, 0, 40, 40}, 1});
  const auto p = render(std::move(f));
  for (uint32_t x = 1; x < 39; ++x) {
    p.expect(x, 20, {32, 32, 32}, __LINE__, 3);
  }
}

TEST(glyphs_are_copied_pixel_for_pixel) {
  Frame f;
  f.atlasUpdates.push_back({100, 200, 2, 2, {255, 0, 128, 255}});
  f.items.push_back(DrawGlyphs{{0, 0, 0, 255}, {{10, 10, 100, 200, 2, 2}}});
  const auto p = render(std::move(f));
  EXPECT_PIXEL(p, 10, 10, 0, 0, 0);
  EXPECT_PIXEL(p, 11, 10, 255, 255, 255);
  EXPECT_PIXEL(p, 10, 11, 127, 127, 127);
  EXPECT_PIXEL(p, 11, 11, 0, 0, 0);
  EXPECT_PIXEL(p, 12, 11, 255, 255, 255);
}

TEST(survives_many_sizes_and_frames) {
  for (uint32_t i = 1; i < 40; ++i) {
    Frame f;
    f.items.push_back(FillRect{{0, 0, 1000, 1000}, 0, kRed});
    const auto p = render(std::move(f), i * 17, 700 / i);
    EXPECT_PIXEL(p, 0, 0, 255, 0, 0);
  }
}
