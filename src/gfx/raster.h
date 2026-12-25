#pragma once

#include <array>
#include <functional>
#include <memory>
#include <span>
#include <vector>

#include "gfx/display_list.h"
#include "gfx/path.h"

// Draws paths into bitmaps, without the GPU.

namespace twb::gfx {

// Premultiplied.
struct Pixel {
  uint8_t r = 0, g = 0, b = 0, a = 0;
  bool operator==(const Pixel&) const = default;
};
Pixel premultiplied(Color c, float opacity = 1);
Color straight(Pixel p);

struct IntRect {
  int x = 0, y = 0, w = 0, h = 0;
  bool empty() const { return w <= 0 || h <= 0; }
  int right() const { return x + w; }
  int bottom() const { return y + h; }
  IntRect intersected(const IntRect& o) const;
  static IntRect around(const Rect& r);  // the pixels that it touches
  bool operator==(const IntRect&) const = default;
};

class Bitmap {
 public:
  Bitmap(int width, int height) : width_(width), height_(height), pixels_(static_cast<size_t>(width) * static_cast<size_t>(height)) {}
  int width() const { return width_; }
  int height() const { return height_; }
  IntRect area() const { return {0, 0, width_, height_}; }
  Pixel* row(int y) { return pixels_.data() + static_cast<size_t>(y) * static_cast<size_t>(width_); }
  const Pixel* row(int y) const { return pixels_.data() + static_cast<size_t>(y) * static_cast<size_t>(width_); }
  std::span<Pixel> pixels() { return pixels_; }
  std::span<const Pixel> pixels() const { return pixels_; }
  std::span<const uint8_t> bytes() const { return {reinterpret_cast<const uint8_t*>(pixels_.data()), pixels_.size() * 4}; }

 private:
  int width_, height_;
  std::vector<Pixel> pixels_;
};

// How much of each pixel is covered. Nothing is, outside of the area.
struct Mask {
  IntRect area;
  std::vector<uint8_t> coverage;  // empty: all of the area
  const uint8_t* row(int y) const {
    return coverage.empty() ? nullptr : coverage.data() + static_cast<size_t>(y - area.y) * static_cast<size_t>(area.w);
  }
};

using CoverageRow = std::function<void(int x, int y, std::span<const uint8_t> coverage)>;
// Calls this for the rows that have anything in them, from the top.
void scan(const std::vector<Contour>& contours, FillRule rule, const IntRect& within, const CoverageRow& row);
Mask maskOf(const std::vector<Contour>& contours, FillRule rule, const IntRect& within);
Mask intersected(const Mask& a, const Mask& b);

// ---- Paints ----

enum class Spread : uint8_t { Pad, Repeat, Reflect };

struct Paint {
  enum class Kind : uint8_t { Solid, Linear, Radial, Conic, Image };
  struct Stop {
    double at = 0;
    Color color;
  };
  Kind kind = Kind::Solid;
  Color color;
  float opacity = 1;
  Affine transform;  // from where the paint is defined to the bitmap

  // Linear: from (x0, y0) to (x1, y1). Radial: from one circle to the other.
  // Conic: around (x0, y0), clockwise from the direction `angle`, 0 being to the right.
  double x0 = 0, y0 = 0, r0 = 0, x1 = 0, y1 = 0, r1 = 0, angle = 0;
  std::vector<Stop> stops;  // in order; none: nothing is drawn
  Spread spread = Spread::Pad;

  std::shared_ptr<const Bitmap> image;  // its pixels are 1 by 1
  Rect part;                            // of the image; nothing from outside of this is seen
  bool repeatsX = false, repeatsY = false;
  bool isSmooth = true;

  static Paint solid(Color c) {
    Paint p;
    p.color = c;
    return p;
  }
};

// The first ones are those of Porter and Duff. The others are as CSS has them,
// in the order of BlendMode.
enum class Composite : uint8_t {
  SourceOver, SourceIn, SourceOut, SourceAtop, DestinationOver, DestinationIn, DestinationOut, DestinationAtop, Xor, Copy, Lighter, Clear,
  Multiply, Screen, Overlay, Darken, Lighten, ColorDodge, ColorBurn, HardLight, SoftLight, Difference, Exclusion,
  Hue, Saturation, Color, Luminosity
};

struct Shadow {
  gfx::Color color{0, 0, 0, 0};
  double dx = 0, dy = 0, sigma = 0;
  bool isVisible() const { return color.a != 0 && (dx != 0 || dy != 0 || sigma > 0); }
};

struct DrawOptions {
  Composite how = Composite::SourceOver;
  const Mask* clip = nullptr;
  Shadow shadow = {};
};

void fill(Bitmap& to, const std::vector<Contour>& contours, FillRule rule, const Paint& paint, const DrawOptions& options = {});
// Puts a bitmap onto another one, with its top left there.
void drawBitmap(Bitmap& to, const Bitmap& from, int x, int y, float opacity, const DrawOptions& options = {});
void clear(Bitmap& to, const std::vector<Contour>& contours, const Mask* clip);

// Spreads every pixel over those around it. What goes over the edge is lost.
void blur(Bitmap& bitmap, double sigmaX, double sigmaY);
void apply(Bitmap& bitmap, const std::vector<Filter>& filters);

}  // namespace twb::gfx
