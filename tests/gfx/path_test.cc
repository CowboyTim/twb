#include <cmath>
#include <numbers>

#include "gfx/path_data.h"
#include "gfx/raster.h"
#include "test.h"

using namespace twb;
using namespace twb::gfx;

namespace {

constexpr IntRect kAll{0, 0, 100, 100};

double areaOf(const Mask& m) {
  if (m.coverage.empty()) return static_cast<double>(m.area.w) * m.area.h;
  double sum = 0;
  for (const uint8_t c : m.coverage) sum += c / 255.0;
  return sum;
}
double areaOf(const std::vector<Contour>& c, FillRule rule = FillRule::NonZero) { return areaOf(maskOf(c, rule, kAll)); }
bool isNear(double a, double b, double by) { return std::abs(a - b) <= by; }

constexpr double kPi = std::numbers::pi;

}  // namespace

TEST(paths_cover_what_is_in_them) {
  Path rect;
  rect.addRect(10, 10, 20, 30);
  EXPECT(isNear(areaOf(rect.flatten(0.1)), 600, 0.01));
  Path part;
  part.addRect(10.25, 10.5, 20, 30);
  const Mask m = maskOf(part.flatten(0.1), FillRule::NonZero, kAll);
  EXPECT_EQ(static_cast<int>(m.row(10)[0]), 96);  // 0.75 * 0.5
  EXPECT_EQ(static_cast<int>(m.row(11)[0]), 191);
  EXPECT_EQ(static_cast<int>(m.row(11)[1]), 255);
  EXPECT(isNear(areaOf(m), 600, 0.5));

  Path circle;
  circle.arc(50, 50, 30, 30, 0, 0, 2 * kPi);
  EXPECT(isNear(areaOf(circle.flatten(0.01)), kPi * 900, 2));

  // Partly outside of what is looked at, on every side.
  Path large;
  large.arc(50, 50, 200, 200, 0, 0, 2 * kPi);
  EXPECT_EQ(areaOf(large.flatten(0.1)), 10000.0);
  Path left;
  left.moveTo({-50, 0});
  left.lineTo({50, 0});
  left.lineTo({-50, 100});
  EXPECT(isNear(areaOf(left.flatten(0.1)), 1250, 1));
}

TEST(fill_rules) {
  Path rings;
  rings.addRect(10, 10, 50, 50);
  rings.addRect(20, 20, 30, 30);
  EXPECT(isNear(areaOf(rings.flatten(0.1)), 2500, 0.1));
  EXPECT(isNear(areaOf(rings.flatten(0.1), FillRule::EvenOdd), 1600, 0.1));
  const auto flat = rings.flatten(0.1);
  EXPECT(contains(flat, FillRule::NonZero, {30, 30}));
  EXPECT(!contains(flat, FillRule::EvenOdd, {30, 30}));
  EXPECT(contains(flat, FillRule::EvenOdd, {10, 30}));  // on the edge
  EXPECT(!contains(flat, FillRule::NonZero, {9.9, 30}));
}

TEST(strokes) {
  Path line;
  line.moveTo({20, 50});
  line.lineTo({80, 50});
  StrokeStyle style{.width = 10};
  EXPECT(isNear(areaOf(stroke(line, style, 0.05)), 600, 0.1));
  style.cap = StrokeStyle::Cap::Square;
  EXPECT(isNear(areaOf(stroke(line, style, 0.05)), 700, 0.1));
  style.cap = StrokeStyle::Cap::Round;
  EXPECT(isNear(areaOf(stroke(line, style, 0.01)), 600 + kPi * 25, 0.5));

  Path corner;
  corner.moveTo({20, 20});
  corner.lineTo({60, 20});
  corner.lineTo({60, 60});
  style = {.width = 10};
  EXPECT(isNear(areaOf(stroke(corner, style, 0.05)), 800, 0.1));  // the miter fills the corner
  style.join = StrokeStyle::Join::Bevel;
  EXPECT(isNear(areaOf(stroke(corner, style, 0.05)), 787.5, 0.1));
  style.join = StrokeStyle::Join::Round;
  EXPECT(isNear(areaOf(stroke(corner, style, 0.01)), 775 + kPi * 25 / 4, 0.3));
  style.join = StrokeStyle::Join::Miter;
  style.miterLimit = 1.4;
  EXPECT(isNear(areaOf(stroke(corner, style, 0.05)), 787.5, 0.1));

  Path rect;
  rect.addRect(20, 20, 40, 40);
  EXPECT(isNear(areaOf(stroke(rect, {.width = 10}, 0.05)), 1600, 0.1));
  Path circle;
  circle.arc(50, 50, 30, 30, 0, 0, 2 * kPi);
  circle.close();
  EXPECT(isNear(areaOf(stroke(circle, {.width = 20}, 0.02)), kPi * (1600 - 400), 3));

  Path dot;
  dot.moveTo({50, 50});
  dot.lineTo({50, 50});
  EXPECT_EQ(areaOf(stroke(dot, {.width = 10, .cap = StrokeStyle::Cap::Square}, 0.05)), 0.0);
  EXPECT_EQ(areaOf(stroke(dot, {.width = 10, .cap = StrokeStyle::Cap::Square, .showsDots = true}, 0.05)), 100.0);
}

TEST(dashes) {
  Path line;
  line.moveTo({0, 50});
  line.lineTo({100, 50});
  EXPECT(isNear(areaOf(stroke(line, {.width = 10, .dashes = {10}}, 0.05)), 500, 0.1));
  EXPECT(isNear(areaOf(stroke(line, {.width = 10, .dashes = {10, 30}}, 0.05)), 300, 0.1));
  EXPECT(isNear(areaOf(stroke(line, {.width = 10, .dashes = {10, 30}, .dashOffset = 5}, 0.05)), 250, 0.1));
  EXPECT(isNear(areaOf(stroke(line, {.width = 10, .dashes = {10, 30}, .dashOffset = -45}, 0.05)), 300, 0.1));
  // The last dash of something closed goes on as the first one, around the corner.
  Path rect;
  rect.addRect(20, 20, 40, 40);
  EXPECT(isNear(areaOf(stroke(rect, {.width = 10, .dashes = {20, 20}, .dashOffset = 10}, 0.05)), 800, 0.1));
}

TEST(path_data) {
  const auto end = [](std::string_view text) { return parsePathData(text).current().value_or(Point{-1, -1}); };
  EXPECT(end("M10,20 L30 40") == (Point{30, 40}));
  EXPECT(end("m10-20.5.5") == (Point{10, -20.5}));  // a number is missing at the end
  EXPECT(end("M1 2 3 4 5 6") == (Point{5, 6}));
  EXPECT(end("m1 2 3 4h5v6H1") == (Point{1, 12}));
  EXPECT(end("M1 1L5 5z") == (Point{1, 1}));
  EXPECT(end("M1 1L5 5zl1 1") == (Point{2, 2}));
  EXPECT(end("M0 0a5 5 0 1110 0") == (Point{10, 0}));
  EXPECT(end("M1e1-1E-1") == (Point{10, -0.1}));
  bool isValid = true;
  EXPECT_EQ(parsePathData("M1 1 L2 2 L3", &isValid).size(), 2u);
  EXPECT(!isValid);
  EXPECT(parsePathData("L1 1", &isValid).empty());
  EXPECT(!isValid);
  EXPECT(parsePathData("  ", &isValid).empty());
  EXPECT(isValid);
  EXPECT(isNear(areaOf(parsePathData("M20 50a30 30 0 0 1 60 0z").flatten(0.01)), kPi * 450, 1));
  const auto box = parsePathData("M0 0C0 40 100 40 100 0").bounds();
  EXPECT(box && isNear(static_cast<double>(box->h), 30, 0.01));

  const PathMeasure measure(parsePathData("M0 0H30V40"));
  EXPECT(isNear(measure.length(), 70, 1e-9));
  EXPECT(isNear(measure.at(50).point.y, 20, 1e-9));
  EXPECT(isNear(measure.at(50).angle, kPi / 2, 1e-9));
}

TEST(arcs_between_lines) {
  Path p;
  p.moveTo({0, 0});
  p.arcTo({50, 0}, {50, 50}, 20);
  EXPECT(p.current() && isNear(p.current()->x, 50, 1e-9) && isNear(p.current()->y, 20, 1e-9));
  p.lineTo({0, 20});
  EXPECT(isNear(areaOf(p.flatten(0.01)), 1000 - (400 - kPi * 100), 0.5));
}

TEST(paints) {
  Bitmap b(100, 1);
  Path all;
  all.addRect(0, 0, 100, 1);
  const auto shape = all.flatten(0.1);
  Paint linear;
  linear.kind = Paint::Kind::Linear;
  linear.x1 = 100;
  linear.stops = {{0, {0, 0, 0, 255}}, {1, {200, 100, 0, 255}}};
  fill(b, shape, FillRule::NonZero, linear);
  EXPECT_EQ(static_cast<int>(b.row(0)[0].r), 1);
  EXPECT_EQ(static_cast<int>(b.row(0)[50].r), 101);
  EXPECT_EQ(static_cast<int>(b.row(0)[50].g), 51);

  auto image = std::make_shared<Bitmap>(2, 1);
  image->row(0)[0] = {255, 0, 0, 255};
  image->row(0)[1] = {0, 255, 0, 255};
  Paint pattern;
  pattern.kind = Paint::Kind::Image;
  pattern.image = image;
  pattern.repeatsX = pattern.repeatsY = true;
  fill(b, shape, FillRule::NonZero, pattern);
  EXPECT((b.row(0)[98] == Pixel{255, 0, 0, 255}));
  EXPECT((b.row(0)[99] == Pixel{0, 255, 0, 255}));
}

TEST(compositing) {
  Path half;
  half.addRect(0, 0, 1, 1);
  const auto shape = half.flatten(0.1);
  const auto after = [&](Composite how, int x) {
    Bitmap b(2, 1);
    b.row(0)[0] = b.row(0)[1] = {0, 0, 255, 255};
    fill(b, shape, FillRule::NonZero, Paint::solid({255, 0, 0, 128}), {.how = how});
    return b.row(0)[x];
  };
  EXPECT((after(Composite::SourceOver, 0) == Pixel{128, 0, 127, 255}));
  EXPECT((after(Composite::SourceOver, 1) == Pixel{0, 0, 255, 255}));
  EXPECT((after(Composite::Copy, 0) == Pixel{128, 0, 0, 128}));
  EXPECT((after(Composite::Copy, 1) == Pixel{}));
  EXPECT((after(Composite::DestinationOut, 0) == Pixel{0, 0, 127, 127}));
  EXPECT((after(Composite::DestinationIn, 1) == Pixel{}));
  EXPECT((after(Composite::Multiply, 0) == Pixel{0, 0, 127, 255}));

  // Clips limit all of that.
  const Mask clip{.area = {0, 0, 1, 1}, .coverage = {}};
  Bitmap b(2, 1);
  b.row(0)[1] = {0, 0, 255, 255};
  fill(b, shape, FillRule::NonZero, Paint::solid({255, 0, 0, 255}), {.how = Composite::Copy, .clip = &clip});
  EXPECT((b.row(0)[0] == Pixel{255, 0, 0, 255}));
  EXPECT((b.row(0)[1] == Pixel{0, 0, 255, 255}));
}

TEST(shadows_and_blur) {
  Bitmap b(100, 100);
  Path p;
  p.addRect(10, 10, 20, 20);
  fill(b, p.flatten(0.1), FillRule::NonZero, Paint::solid({255, 0, 0, 255}), {.shadow = {.color = {0, 0, 0, 255}, .dx = 40, .dy = 40}});
  EXPECT((b.row(15)[15] == Pixel{255, 0, 0, 255}));
  EXPECT((b.row(55)[55] == Pixel{0, 0, 0, 255}));
  EXPECT((b.row(75)[55] == Pixel{}));

  for (const double sigma : {1.0, 5.0, 8.0}) {
    Bitmap one(101, 101);
    for (int y = 40; y <= 60; ++y) {
      for (int x = 40; x <= 60; ++x) one.row(y)[x] = {255, 255, 255, 255};
    }
    blur(one, sigma, sigma);
    double sum = 0;
    for (const Pixel& q : one.pixels()) sum += q.a / 255.0;
    EXPECT(isNear(sum, 441, 12));
    EXPECT_EQ(static_cast<int>(one.row(30)[50].a), static_cast<int>(one.row(70)[50].a));
  }
}

TEST(wide_lines_end_across_their_curves) {
  // A quarter of a circle, drawn as wide as to its middle and more.
  Path p;
  p.arc(10, 90, 50, 50, 0, -kPi / 2, kPi / 2);
  StrokeStyle style;
  style.width = 90;
  const Mask m = maskOf(stroke(p, style, 0.05), FillRule::NonZero, kAll);
  Path whole;
  whole.moveTo({10, 90});
  whole.arc(10, 90, 95, 95, 0, -kPi / 2, kPi / 2);
  whole.close();
  EXPECT(isNear(areaOf(m), areaOf(whole.flatten(0.01)) - kPi / 4 * 25, 15));
}

TEST(images_are_drawn_and_scaled) {
  auto image = std::make_shared<Bitmap>(8, 8);
  for (int y = 0; y < 8; ++y) {
    for (int x = 0; x < 8; ++x) image->row(y)[x] = {static_cast<uint8_t>(x * 30), static_cast<uint8_t>(y * 30), 0, 255};
  }
  const auto drawn = [&](const Affine& t, bool isSmooth) {
    Bitmap b(40, 40);
    Path p;
    p.addRect(0, 0, 8, 8);
    Paint paint;
    paint.kind = Paint::Kind::Image;
    paint.image = image;
    paint.part = {0, 0, 8, 8};
    paint.transform = t;
    paint.isSmooth = isSmooth;
    fill(b, p.transformed(t).flatten(0.1), FillRule::NonZero, paint);
    return b;
  };
  const Bitmap same = drawn(Affine::translation(3, 5), true);
  for (int y = 0; y < 8; ++y) {
    for (int x = 0; x < 8; ++x) EXPECT(same.row(y + 5)[x + 3] == image->row(y)[x]);
  }
  EXPECT(same.row(5)[2] == Pixel() && same.row(5)[11] == Pixel());
  const Bitmap sharp = drawn(Affine::scaling(4, 4), false);
  EXPECT(sharp.row(0)[3] == image->row(0)[0] && sharp.row(31)[31] == image->row(7)[7] && sharp.row(9)[14] == image->row(2)[3]);
  // Colours go evenly from one pixel to the next, in every direction.
  const Bitmap smooth = drawn(Affine::scaling(4, 4), true);
  for (int i = 3; i < 28; ++i) {
    const double at = ((i + 0.5) / 4 - 0.5) * 30;
    EXPECT(isNear(smooth.row(10)[i].r, at, 1) && isNear(smooth.row(i)[10].g, at, 1));
  }
  const Bitmap turned = drawn(Affine::translation(20, 0) * Affine::rotation(kPi / 2) * Affine::scaling(2, 2), true);
  EXPECT(isNear(turned.row(8)[12].r, 8.5 / 2 * 30 - 15, 1) && isNear(turned.row(8)[12].g, 7.5 / 2 * 30 - 15, 1));
}

TEST(filters_change_colors) {
  Bitmap b(9, 9);
  b.row(4)[2] = {128, 0, 0, 128};
  Filter invert;
  invert.matrix = {-1, 0, 0, 0, 1, 0, -1, 0, 0, 1, 0, 0, -1, 0, 1, 0, 0, 0, 1, 0};
  Filter shadow;
  shadow.kind = Filter::Kind::DropShadow;
  shadow.color = {0, 0, 0, 255};
  shadow.dx = 3;
  apply(b, {invert, shadow});
  EXPECT((b.row(4)[2] == Pixel{0, 128, 128, 128}));
  EXPECT((b.row(4)[5] == Pixel{0, 0, 0, 128}));
}
