#include <cstring>

#include "gfx/path_data.h"
#include "gfx/raster.h"

// The data of SVG paths, and drawing what they are. The first bytes say how.
extern "C" int LLVMFuzzerTestOneInput(const uint8_t* data, size_t size) {
  using namespace twb::gfx;
  constexpr size_t kHow = 12;
  if (size < kHow) return 0;
  const std::string_view text(reinterpret_cast<const char*>(data + kHow), size - kHow);
  const Path path = parsePathData(text.substr(0, 1000));
  const auto number = [&](size_t i) { return static_cast<double>(static_cast<int8_t>(data[i])); };

  const Affine t{number(0) / 16, number(1) / 16, number(2) / 16, number(3) / 16, number(4), number(5)};
  StrokeStyle style;
  style.width = data[6] / 8.0;
  style.cap = static_cast<StrokeStyle::Cap>(data[7] % 3);
  style.join = static_cast<StrokeStyle::Join>(data[7] / 3 % 3);
  if (data[7] & 0x80) style.dashes = {number(8) / 4 + 32, 3};
  style.dashOffset = number(9);

  Bitmap to(48, 40);
  const auto rule = data[7] & 0x40 ? FillRule::EvenOdd : FillRule::NonZero;
  const Mask clip = maskOf(path.flatten(0.5), rule, {3, 2, 40, 36});
  DrawOptions options;
  options.how = static_cast<Composite>(data[10] % (static_cast<int>(Composite::Luminosity) + 1));
  if (data[11] & 1) options.clip = &clip;
  if (data[11] & 2) options.shadow = {{0, 0, 0, 200}, number(8) / 8, number(9), data[6] / 16.0};
  Paint paint = Paint::solid({200, 100, 50, data[4]});
  if (data[11] & 12) {
    paint.kind = static_cast<Paint::Kind>(1 + (data[11] >> 4) % 4);
    paint.transform = t;
    paint.x0 = number(8), paint.y0 = number(9), paint.r0 = data[2], paint.x1 = number(5), paint.y1 = number(6), paint.r1 = data[3];
    paint.stops = {{0, {255, 0, 0, 255}}, {0.5, {0, 0, 255, data[5]}}, {1, {0, 255, 0, 255}}};
    paint.spread = static_cast<Spread>(data[10] % 3);
    auto image = std::make_shared<Bitmap>(1 + data[2] % 9, 1 + data[3] % 9);
    fill(*image, path.flatten(1), rule, Paint::solid({1, 2, 3, 255}));
    paint.image = std::move(image);
    paint.repeatsX = (data[11] & 4) != 0;
    paint.isSmooth = (data[11] & 8) != 0;
  }
  fill(to, path.transformed(t).flatten(0.1), rule, paint, options);
  fill(to, transformed(stroke(path, style, 0.1), t), FillRule::NonZero, paint, options);
  contains(path.flatten(0.1), rule, {number(8), number(9)});
  PathMeasure(path).at(data[6]);
  return 0;
}
