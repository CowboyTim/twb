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

// ---- Gradients, shadows, transforms, layers ----

namespace {

constexpr Color kBlue{0, 0, 255, 255}, kBlack{0, 0, 0, 255}, kGreen{0, 255, 0, 255}, kWhite{255, 255, 255, 255};

FillGradient gradient(Gradient::Kind kind, float x, float y, float x2, float y2, std::vector<Gradient::Stop> stops) {
  return {{0, 0, 40, 40}, 0, {kind, false, x, y, x2, y2, std::move(stops)}};
}
Filter colorFilter(std::array<float, 20> matrix) { return {Filter::Kind::Color, matrix, 0, 0, 0, {}}; }

}  // namespace

TEST(linear_gradients) {
  FillGradient g = gradient(Gradient::Kind::Linear, 0, 0, 40, 0, {{0, kBlack}, {1, kRed}});
  auto p = render({g});
  EXPECT_PIXEL(p, 0, 5, 3, 0, 0);
  EXPECT_PIXEL(p, 20, 30, 131, 0, 0);
  EXPECT_PIXEL(p, 39, 5, 252, 0, 0);
  // Two stops in one place make a hard edge, and the ends go on.
  g.gradient.stops = {{0.25f, kRed}, {0.5f, kRed}, {0.5f, kBlue}, {0.75f, kBlue}};
  p = render({g});
  EXPECT_PIXEL(p, 0, 0, 255, 0, 0);
  EXPECT_PIXEL(p, 19, 0, 255, 0, 0);
  EXPECT_PIXEL(p, 20, 0, 0, 0, 255);
  EXPECT_PIXEL(p, 39, 0, 0, 0, 255);
  // Every ten pixels again.
  g.gradient = {Gradient::Kind::Linear, true, 0, 0, 0, 10, {{0, kRed}, {0.5f, kRed}, {0.5f, kBlue}, {1, kBlue}}};
  p = render({g});
  EXPECT_PIXEL(p, 7, 3, 255, 0, 0);
  EXPECT_PIXEL(p, 7, 7, 0, 0, 255);
  EXPECT_PIXEL(p, 7, 33, 255, 0, 0);
  EXPECT_PIXEL(p, 7, 37, 0, 0, 255);
}

TEST(transparent_stops_keep_their_colour) {
  const auto p = render({gradient(Gradient::Kind::Linear, 0, 0, 40, 0, {{0, kRed}, {1, {0, 0, 0, 0}}})});
  EXPECT_PIXEL(p, 20, 5, 255, 131, 131);  // no grey in between
}

TEST(radial_and_conic_gradients) {
  auto p = render({gradient(Gradient::Kind::Radial, 20, 20, 20, 10, {{0, kRed}, {0.5f, kRed}, {0.5f, kBlue}})});
  EXPECT_PIXEL(p, 20, 20, 255, 0, 0);
  EXPECT_PIXEL(p, 28, 20, 255, 0, 0);
  EXPECT_PIXEL(p, 31, 20, 0, 0, 255);
  EXPECT_PIXEL(p, 20, 26, 0, 0, 255);
  p = render({gradient(Gradient::Kind::Conic, 20, 20, 0, 0, {{0, kRed}, {0.25f, kRed}, {0.25f, kBlue}, {0.5f, kBlue}, {0.5f, kGreen}})});
  EXPECT_PIXEL(p, 30, 10, 255, 0, 0);
  EXPECT_PIXEL(p, 30, 30, 0, 0, 255);
  EXPECT_PIXEL(p, 10, 30, 0, 255, 0);
}

TEST(gradients_repeat_as_tiles) {
  FillGradient g = gradient(Gradient::Kind::Linear, 0, 0, 10, 0, {{0, kRed}, {0.5f, kRed}, {0.5f, kBlue}});
  g.tile = {0, 0, 10, 10};
  const auto p = render({g});
  EXPECT_PIXEL(p, 2, 2, 255, 0, 0);
  EXPECT_PIXEL(p, 7, 2, 0, 0, 255);
  EXPECT_PIXEL(p, 22, 32, 255, 0, 0);
  EXPECT_PIXEL(p, 37, 32, 0, 0, 255);
}

TEST(shadows_fade_out) {
  auto p = render({DrawShadow{{10, 10, 20, 20}, 0, kBlack, 0}});
  EXPECT_PIXEL(p, 10, 10, 0, 0, 0);
  EXPECT_PIXEL(p, 9, 10, 255, 255, 255);
  // At the edge a blurred shadow is half as dark, whether its corners are round or not.
  for (const float radius : {0.f, 0.5f}) {
    p = render({DrawShadow{{-60, -60, 80, 200}, radius, kBlack, 4}});
    p.expect(5, 20, {0, 0, 0}, __LINE__, 3);
    p.expect(19, 20, {115, 115, 115}, __LINE__, 6);
    p.expect(20, 20, {140, 140, 140}, __LINE__, 6);
    p.expect(35, 20, {255, 255, 255}, __LINE__, 3);
  }
  p = render({DrawShadow{{10, 10, 20, 20}, 0, kBlack, 0, {5, 5, 30, 30}}});
  EXPECT_PIXEL(p, 20, 20, 255, 255, 255);
  EXPECT_PIXEL(p, 7, 20, 0, 0, 0);
  EXPECT_PIXEL(p, 2, 20, 255, 255, 255);
}

TEST(borders_have_sides_of_their_own) {
  const Widths w{10, 10, 10, 10};
  const auto p = render({FillRect{{0, 0, 40, 40}, 0, kRed, w, kTop}, FillRect{{0, 0, 40, 40}, 0, kBlue, w, kLeft}});
  EXPECT_PIXEL(p, 20, 5, 255, 0, 0);
  EXPECT_PIXEL(p, 5, 20, 0, 0, 255);
  EXPECT_PIXEL(p, 8, 3, 255, 0, 0);  // they meet at the diagonal
  EXPECT_PIXEL(p, 3, 8, 0, 0, 255);
  EXPECT_PIXEL(p, 35, 20, 255, 255, 255);
  EXPECT_PIXEL(p, 20, 20, 255, 255, 255);
  EXPECT_PIXEL(p, 20, 35, 255, 255, 255);
}

TEST(corners_can_differ) {
  Corners c;
  c.x[0] = 20;
  c.y[0] = 10;
  const auto p = render({FillRect{{0, 0, 40, 40}, c, kRed}});
  EXPECT_PIXEL(p, 1, 1, 255, 255, 255);
  EXPECT_PIXEL(p, 2, 9, 255, 0, 0);
  EXPECT_PIXEL(p, 18, 1, 255, 0, 0);
  EXPECT_PIXEL(p, 39, 0, 255, 0, 0);
  EXPECT_PIXEL(p, 0, 39, 255, 0, 0);
}

TEST(clips_can_be_round_or_outside) {
  auto p = render({PushClip{{0, 0, 40, 40}, 20}, FillRect{{0, 0, 40, 40}, 0, kRed}, PopClip{}});
  EXPECT_PIXEL(p, 2, 2, 255, 255, 255);
  EXPECT_PIXEL(p, 20, 20, 255, 0, 0);
  p = render({PushClip{{10, 10, 20, 20}, 0, true}, FillRect{{0, 0, 40, 40}, 0, kRed}, PopClip{}});
  EXPECT_PIXEL(p, 20, 20, 255, 255, 255);
  EXPECT_PIXEL(p, 9, 20, 255, 0, 0);
}

TEST(transforms_turn_and_scale) {
  // A quarter turn around the middle.
  const Transform turn{0, 1, -1, 0, 40, 0};
  auto p = render({PushTransform{turn}, FillRect{{0, 0, 40, 10}, 0, kRed}, PopTransform{}, FillRect{{0, 0, 5, 5}, 0, kBlue}});
  EXPECT_PIXEL(p, 35, 20, 255, 0, 0);
  EXPECT_PIXEL(p, 31, 38, 255, 0, 0);
  EXPECT_PIXEL(p, 28, 20, 255, 255, 255);
  EXPECT_PIXEL(p, 2, 2, 0, 0, 255);
  // The inner one comes first.
  p = render({PushTransform{Transform::scaling(2, 2)}, PushTransform{Transform::translation(5, 5)}, FillRect{{0, 0, 5, 5}, 0, kRed}, PopTransform{}, PopTransform{}});
  EXPECT_PIXEL(p, 11, 11, 255, 0, 0);
  EXPECT_PIXEL(p, 18, 18, 255, 0, 0);
  EXPECT_PIXEL(p, 8, 8, 255, 255, 255);
  EXPECT_PIXEL(p, 21, 21, 255, 255, 255);
  // Clips turn as well.
  p = render({PushTransform{turn}, PushClip{{0, 0, 40, 10}}, FillRect{{0, 0, 40, 40}, 0, kRed}, PopClip{}, PopTransform{}});
  EXPECT_PIXEL(p, 35, 20, 255, 0, 0);
  EXPECT_PIXEL(p, 25, 20, 255, 255, 255);
}

TEST(perspective_makes_far_things_small) {
  // The right side is twice as far away as the left.
  const Transform t{1, 0, 0, 1, 0, 0, 1.f / 40, 0, 1};
  const auto p = render({PushTransform{t}, FillRect{{0, 0, 40, 40}, 0, kRed}, PopTransform{}});
  EXPECT_PIXEL(p, 1, 37, 255, 0, 0);
  EXPECT_PIXEL(p, 18, 18, 255, 0, 0);
  EXPECT_PIXEL(p, 18, 26, 255, 255, 255);
  EXPECT_PIXEL(p, 23, 5, 255, 255, 255);
}

TEST(layers_fade_as_one) {
  const auto p = render({PushLayer{{0, 0, 40, 40}, 128, {}, {}, {}}, FillRect{{0, 0, 30, 30}, 0, kRed}, FillRect{{10, 10, 30, 30}, 0, kBlue}, PopLayer{}});
  EXPECT_PIXEL(p, 5, 5, 255, 127, 127);
  EXPECT_PIXEL(p, 20, 20, 127, 127, 255);  // no red shines through
  EXPECT_PIXEL(p, 35, 5, 255, 255, 255);
}

TEST(layers_within_layers) {
  const auto p = render({PushLayer{{0, 0, 40, 40}, 128, {}, {}, {}}, FillRect{{0, 0, 20, 40}, 0, kBlack},
                         PushLayer{{5, 5, 30, 30}, 128, {}, {}, {}}, FillRect{{0, 0, 40, 40}, 0, kBlack}, PopLayer{}, FillRect{{30, 30, 10, 10}, 0, kRed},
                         PopLayer{}, FillRect{{0, 0, 2, 2}, 0, kBlue}});
  EXPECT_PIXEL(p, 10, 10, 127, 127, 127);
  EXPECT_PIXEL(p, 25, 10, 191, 191, 191);
  EXPECT_PIXEL(p, 32, 32, 255, 127, 127);
  EXPECT_PIXEL(p, 0, 0, 0, 0, 255);
}

TEST(filters_change_colours) {
  const Filter invert = colorFilter({-1, 0, 0, 0, 1, 0, -1, 0, 0, 1, 0, 0, -1, 0, 1, 0, 0, 0, 1, 0});
  const Filter noRed = colorFilter({0, 0, 0, 0, 0, 0, 1, 0, 0, 0, 0, 0, 1, 0, 0, 0, 0, 0, 1, 0});
  auto p = render({PushLayer{{0, 0, 40, 40}, 255, {}, {invert}, {}}, FillRect{{0, 0, 20, 40}, 0, kRed}, PopLayer{}});
  EXPECT_PIXEL(p, 5, 5, 0, 255, 255);
  EXPECT_PIXEL(p, 25, 5, 255, 255, 255);
  p = render({PushLayer{{0, 0, 40, 40}, 255, {}, {noRed, invert}, {}}, FillRect{{0, 0, 20, 40}, 0, kRed}, PopLayer{}});
  EXPECT_PIXEL(p, 5, 5, 255, 255, 255);
  // Behind the layer.
  p = render({FillRect{{0, 0, 40, 40}, 0, kRed}, PushLayer{{10, 10, 20, 20}, 255, {}, {}, {invert}}, PopLayer{}});
  EXPECT_PIXEL(p, 5, 5, 255, 0, 0);
  EXPECT_PIXEL(p, 20, 20, 0, 255, 255);
}

TEST(blur_and_drop_shadow) {
  for (const float sigma : {2.f, 12.f}) {
    const Filter blur{Filter::Kind::Blur, {}, sigma, 0, 0, {}};
    const auto p = render({PushLayer{{-200, -200, 220, 440}, 255, {}, {blur}, {}}, FillRect{{-200, -200, 220, 440}, 0, kBlack}, PopLayer{}});
    const int half = static_cast<int>(127.5f + 0.2f * 255 / sigma);
    p.expect(20, 20, {half, half, half}, __LINE__, 6);
    EXPECT(p.rgba[(20 * 40 + 10) * 4] < 100 && p.rgba[(20 * 40 + 30) * 4] > 160);
  }
  const Filter shadow{Filter::Kind::DropShadow, {}, 0, 10, 10, kBlue};
  const auto p = render({PushLayer{{0, 0, 20, 20}, 255, {}, {shadow}, {}}, FillRect{{0, 0, 20, 20}, 0, kRed}, PopLayer{}});
  EXPECT_PIXEL(p, 15, 15, 255, 0, 0);
  EXPECT_PIXEL(p, 25, 25, 0, 0, 255);
  EXPECT_PIXEL(p, 25, 5, 255, 255, 255);
}

TEST(masks_hide_parts) {
  auto p = render({PushLayer{{0, 0, 40, 40}, 255, {}, {}, {}}, FillRect{{0, 0, 40, 40}, 0, kRed}, BeginMask{},
                   FillRect{{0, 0, 20, 40}, 0, kBlack}, FillRect{{20, 0, 10, 40}, 0, {0, 0, 0, 128}}, PopLayer{}});
  EXPECT_PIXEL(p, 5, 5, 255, 0, 0);
  EXPECT_PIXEL(p, 25, 5, 255, 127, 127);
  EXPECT_PIXEL(p, 35, 5, 255, 255, 255);
  p = render({PushLayer{{0, 0, 40, 40}, 255, {}, {}, {}}, FillRect{{0, 0, 40, 40}, 0, kRed}, BeginMask{true},
              FillRect{{0, 0, 20, 40}, 0, kBlack}, FillRect{{20, 0, 10, 40}, 0, kWhite}, PopLayer{}});
  EXPECT_PIXEL(p, 5, 5, 255, 255, 255);
  EXPECT_PIXEL(p, 25, 5, 255, 0, 0);
}

TEST(blend_modes) {
  const auto blended = [](BlendMode mode, Color below, Color above) {
    return render({FillRect{{0, 0, 40, 40}, 0, below}, PushLayer{{10, 10, 20, 20}, 255, mode, {}, {}}, FillRect{{0, 0, 40, 40}, 0, above}, PopLayer{}});
  };
  const Color a{200, 100, 50, 255}, b{100, 200, 0, 255};
  auto p = blended(BlendMode::Multiply, a, b);
  EXPECT_PIXEL(p, 20, 20, 78, 78, 0);
  EXPECT_PIXEL(p, 5, 5, 200, 100, 50);
  p = blended(BlendMode::Screen, a, b);
  EXPECT_PIXEL(p, 20, 20, 222, 222, 50);
  p = blended(BlendMode::Darken, a, b);
  EXPECT_PIXEL(p, 20, 20, 100, 100, 0);
  p = blended(BlendMode::Difference, a, b);
  EXPECT_PIXEL(p, 20, 20, 100, 100, 50);
  p = blended(BlendMode::PlusLighter, a, b);
  EXPECT_PIXEL(p, 20, 20, 255, 255, 50);
  p = blended(BlendMode::Luminosity, {128, 128, 128, 255}, kWhite);
  EXPECT_PIXEL(p, 20, 20, 255, 255, 255);
}

TEST(layers_under_transforms) {
  const auto p = render({PushTransform{Transform::scaling(2, 2)}, PushLayer{{5, 5, 5, 5}, 128, {}, {}, {}}, FillRect{{0, 0, 40, 40}, 0, kBlack}, PopLayer{},
                         PopTransform{}});
  EXPECT_PIXEL(p, 15, 15, 127, 127, 127);
  EXPECT_PIXEL(p, 30, 30, 255, 255, 255);
}
