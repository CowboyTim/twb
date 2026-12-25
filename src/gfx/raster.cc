#include "gfx/raster.h"

#include <algorithm>
#include <bit>
#include <cmath>
#include <numbers>

namespace twb::gfx {
namespace {

constexpr double kPi = std::numbers::pi;

uint32_t by255(uint32_t v) {  // v / 255, rounded; exact up to 255 * 255
  v += 128;
  return (v + (v >> 8)) >> 8;
}
uint8_t byte(float v) { return static_cast<uint8_t>(std::clamp(v, 0.f, 255.f) + 0.5f); }

Pixel scaled(Pixel p, uint32_t by) {
  if (by == 255) return p;
  return {static_cast<uint8_t>(by255(p.r * by)), static_cast<uint8_t>(by255(p.g * by)), static_cast<uint8_t>(by255(p.b * by)),
          static_cast<uint8_t>(by255(p.a * by))};
}

Pixel mixed(Pixel from, Pixel to, uint32_t part) {
  const auto one = [&](uint32_t a, uint32_t b) { return static_cast<uint8_t>(by255(a * (255 - part) + b * part)); };
  return {one(from.r, to.r), one(from.g, to.g), one(from.b, to.b), one(from.a, to.a)};
}

}  // namespace

Pixel premultiplied(Color c, float opacity) {
  if (c.a == 255 && opacity >= 1) return {c.r, c.g, c.b, 255};
  const float a = static_cast<float>(c.a) * opacity;
  const auto one = [&](uint8_t v) { return byte(static_cast<float>(v) * a / 255); };
  return {one(c.r), one(c.g), one(c.b), byte(a)};
}

Color straight(Pixel p) {
  if (p.a == 255) return {p.r, p.g, p.b, 255};
  if (p.a == 0) return {0, 0, 0, 0};
  const auto one = [&](uint32_t v) { return static_cast<uint8_t>(std::min(255u, (v * 255 + p.a / 2u) / p.a)); };
  return {one(p.r), one(p.g), one(p.b), p.a};
}

IntRect IntRect::intersected(const IntRect& o) const {
  const int l = std::max(x, o.x), t = std::max(y, o.y);
  return {l, t, std::max(0, std::min(right(), o.right()) - l), std::max(0, std::min(bottom(), o.bottom()) - t)};
}

IntRect IntRect::around(const Rect& r) {
  static constexpr float kFar = 1 << 24;
  const auto at = [](float v) { return static_cast<int>(std::clamp(v, -kFar, kFar)); };
  const int l = at(std::floor(r.x)), t = at(std::floor(r.y));
  return {l, t, at(std::ceil(r.right())) - l, at(std::ceil(r.bottom())) - t};
}

// ---- Coverage ----

// For every row, each edge adds how much of the pixels to its right it covers.
// A running sum of that is the winding number, averaged over each pixel.
void scan(const std::vector<Contour>& contours, FillRule rule, const IntRect& within, const CoverageRow& row) {
  if (within.empty()) return;
  struct Edge {
    double x, y0, y1, slope;  // x at y0
    double sign;
    int first;
  };
  std::vector<Edge> edges;
  const double top = within.y, bottom = within.bottom(), left = within.x, width = within.w;
  for (const Contour& c : contours) {
    const size_t n = c.points.size();
    for (size_t i = 0; i < n && n > 1; ++i) {
      Point a = c.points[i], b = c.points[(i + 1) % n];
      if (a.y == b.y) continue;
      const double sign = a.y < b.y ? 1 : -1;
      if (sign < 0) std::swap(a, b);
      if (b.y <= top || a.y >= bottom) continue;
      const double slope = (b.x - a.x) / (b.y - a.y), start = std::max(a.y, top);
      edges.push_back({a.x + (start - a.y) * slope - left, start, std::min(b.y, bottom), slope, sign, static_cast<int>(start)});
      if (start < 0) edges.back().first = static_cast<int>(std::floor(start));
    }
  }
  if (edges.empty()) return;
  std::sort(edges.begin(), edges.end(), [](const Edge& a, const Edge& b) { return a.first < b.first; });

  std::vector<float> sums(static_cast<size_t>(within.w) + 2);
  std::vector<uint8_t> out(static_cast<size_t>(within.w));
  std::vector<const Edge*> active;
  size_t next = 0;
  for (int y = edges[0].first; y < within.bottom(); ++y) {
    if (active.empty()) {
      if (next == edges.size()) break;
      y = std::max(y, edges[next].first);
    }
    while (next < edges.size() && edges[next].first <= y) active.push_back(&edges[next++]);
    int from = within.w, to = 0;
    const auto put = [&](double x0, double x1, double height) {  // x0 <= x1, both within
      int i = std::min(static_cast<int>(x0), within.w);
      from = std::min(from, i);
      const double all = x1 - x0;
      do {
        const double end = std::min(x1, i + 1.0);
        const double part = all > 0 ? height * (end - x0) / all : height;
        const double right = part * ((x0 + end) / 2 - i);
        sums[static_cast<size_t>(i)] += static_cast<float>(part - right);
        sums[static_cast<size_t>(i) + 1] += static_cast<float>(right);
        x0 = end;
      } while (x0 < x1 && ++i <= within.w);
      to = std::max(to, std::min(i, within.w) + 2);
    };
    for (const Edge* e : active) {
      const double y0 = std::max(e->y0, static_cast<double>(y)), y1 = std::min(e->y1, y + 1.0);
      if (!(y1 > y0)) continue;
      double x0 = e->x + (y0 - e->y0) * e->slope, x1 = e->x + (y1 - e->y0) * e->slope;
      if (x0 > x1) std::swap(x0, x1);
      double height = (y1 - y0) * e->sign;
      if (x1 <= 0) {
        put(0, 0, height);
      } else if (x0 >= width) {
        to = within.w + 2;
      } else {
        const double all = x1 - x0;
        if (x0 < 0) {
          put(0, 0, height * -x0 / all);
          height *= x1 / all;
          x0 = 0;
        }
        if (x1 > width) {
          height *= (width - x0) / (x1 - x0);
          x1 = width;
          to = within.w + 2;
        }
        put(x0, x1, height);
      }
    }
    std::erase_if(active, [&](const Edge* e) { return e->y1 <= y + 1.0; });
    if (from >= to) continue;
    float sum = 0;
    const int end = std::min(to, within.w);
    bool isAny = false;
    uint8_t last = 0;
    for (int x = from; x < end; ++x) {
      const float more = sums[static_cast<size_t>(x)];
      if (more == 0) {  // most are between edges
        out[static_cast<size_t>(x)] = last;
        continue;
      }
      sum += more;
      float v = std::abs(sum);
      if (rule == FillRule::EvenOdd) {
        v = std::fmod(v, 2.f);
        if (v > 1) v = 2 - v;
      }
      const auto c = static_cast<uint8_t>(std::min(v, 1.f) * 255 + 0.5f);
      out[static_cast<size_t>(x)] = last = c;
      isAny = isAny || c != 0;
    }
    std::fill(sums.begin() + from, sums.begin() + to, 0.f);
    if (isAny && from < end) row(within.x + from, y, std::span(out).subspan(static_cast<size_t>(from), static_cast<size_t>(end - from)));
  }
}

Mask maskOf(const std::vector<Contour>& contours, FillRule rule, const IntRect& within) {
  Mask out;
  const auto bounds = boundsOf(contours);
  if (bounds) out.area = IntRect::around(*bounds).intersected(within);
  if (out.area.empty()) return {};
  out.coverage.resize(static_cast<size_t>(out.area.w) * static_cast<size_t>(out.area.h));
  scan(contours, rule, out.area, [&](int x, int y, std::span<const uint8_t> coverage) {
    std::copy(coverage.begin(), coverage.end(),
              out.coverage.begin() + static_cast<ptrdiff_t>(y - out.area.y) * out.area.w + (x - out.area.x));
  });
  if (std::all_of(out.coverage.begin(), out.coverage.end(), [](uint8_t c) { return c == 255; })) out.coverage.clear();
  return out;
}

Mask intersected(const Mask& a, const Mask& b) {
  Mask out;
  out.area = a.area.intersected(b.area);
  if (out.area.empty()) return {};
  if (a.coverage.empty() && b.coverage.empty()) return out;
  out.coverage.reserve(static_cast<size_t>(out.area.w) * static_cast<size_t>(out.area.h));
  for (int y = out.area.y; y < out.area.bottom(); ++y) {
    const uint8_t *p = a.row(y), *q = b.row(y);
    for (int x = out.area.x; x < out.area.right(); ++x) {
      out.coverage.push_back(static_cast<uint8_t>(by255((p ? p[x - a.area.x] : 255u) * (q ? q[x - b.area.x] : 255u))));
    }
  }
  return out;
}

// ---- Paints ----

namespace {

// Half as large as often as asked, each pixel being the average of four.
std::shared_ptr<const Bitmap> halved(const Bitmap& from, bool isX, bool isY) {
  auto out = std::make_shared<Bitmap>(isX ? (from.width() + 1) / 2 : from.width(), isY ? (from.height() + 1) / 2 : from.height());
  for (int y = 0; y < out->height(); ++y) {
    const Pixel* a = from.row(isY ? 2 * y : y);
    const Pixel* b = from.row(isY ? std::min(2 * y + 1, from.height() - 1) : y);
    for (int x = 0; x < out->width(); ++x) {
      const int l = isX ? 2 * x : x, r = isX ? std::min(2 * x + 1, from.width() - 1) : x;
      const auto one = [&](auto channel) {
        return static_cast<uint8_t>((a[l].*channel + a[r].*channel + b[l].*channel + b[r].*channel + 2) / 4);
      };
      out->row(y)[x] = {one(&Pixel::r), one(&Pixel::g), one(&Pixel::b), one(&Pixel::a)};
    }
  }
  return out;
}

// The colours of a paint, row by row.
class Shader {
 public:
  explicit Shader(const Paint& paint) : p_(paint), solid_(premultiplied(paint.color, paint.opacity)) {
    if (p_.kind == Paint::Kind::Solid) {
      isEmpty_ = solid_.a == 0;
      return;
    }
    const auto back = p_.transform.inverse();
    isEmpty_ = !back || !(p_.opacity > 0);
    if (isEmpty_) return;
    back_ = *back;
    if (p_.kind == Paint::Kind::Image) {
      prepareImage();
      return;
    }
    isEmpty_ = p_.stops.empty() || (p_.kind == Paint::Kind::Linear && p_.x0 == p_.x1 && p_.y0 == p_.y1) ||
               (p_.kind == Paint::Kind::Radial && p_.x0 == p_.x1 && p_.y0 == p_.y1 && p_.r0 == p_.r1);
  }

  bool isEmpty() const { return isEmpty_; }

  void row(int x, int y, std::span<Pixel> out) const {
    if (p_.kind == Paint::Kind::Solid || isEmpty_) return std::fill(out.begin(), out.end(), isEmpty_ ? Pixel() : solid_);
    if (p_.kind == Paint::Kind::Image && !p_.repeatsX && !p_.repeatsY) return imageRow(x, y, out);
    for (size_t i = 0; i < out.size(); ++i) {
      const Point at = back_.map({x + static_cast<double>(i) + 0.5, y + 0.5});
      out[i] = p_.kind == Paint::Kind::Image ? sample(at) : gradient(at);
    }
  }

  // The colour of all of it, if it has only one.
  const Pixel* solid() const { return p_.kind == Paint::Kind::Solid ? &solid_ : nullptr; }

 private:
  // Pixels well within the image need no checks.
  void imageRow(int x, int y, std::span<Pixel> out) const {
    const double startX = back_.a * (x + 0.5) + back_.c * (y + 0.5) + back_.e, startY = back_.b * (x + 0.5) + back_.d * (y + 0.5) + back_.f;
    const auto checked = [&](size_t i) { return sample({startX + back_.a * static_cast<double>(i), startY + back_.b * static_cast<double>(i)}); };
    const double left = std::max(0.0, std::ceil(static_cast<double>(part_.x))), top = std::max(0.0, std::ceil(static_cast<double>(part_.y)));
    const double right = std::min<double>(image_->width(), std::floor(static_cast<double>(part_.right())));
    const double bottom = std::min<double>(image_->height(), std::floor(static_cast<double>(part_.bottom())));
    // The first and the last one for which `from + i * step` is from `low` to `high`.
    size_t first = 0, last = out.size();
    const auto limit = [&](double from, double step, double low, double high) {
      double a = 0, b = static_cast<double>(out.size());
      if (step == 0) {
        if (!(from >= low && from <= high)) b = 0;
      } else {
        a = std::ceil((step > 0 ? low - from : high - from) / step);
        b = std::floor((step > 0 ? high - from : low - from) / step) + 1;
      }
      const double size = static_cast<double>(out.size());
      first = std::max(first, static_cast<size_t>(std::clamp(a, 0.0, size)));
      last = std::min(last, static_cast<size_t>(std::clamp(b, 0.0, size)));
    };
    constexpr double kSafe = 0.01;
    limit(startX, back_.a, left + 0.5 + kSafe, right - 0.5 - kSafe);
    limit(startY, back_.b, top + 0.5 + kSafe, bottom - 0.5 - kSafe);
    if (isSharp_ && back_.a == 1 && back_.b == 0) {
      first = 0;
      last = out.size();
      limit(startX, 1, left + kSafe, right - kSafe);
      limit(startY, 0, top + kSafe, bottom - kSafe);
    }
    last = std::max(first, last);
    for (size_t i = 0; i < first; ++i) out[i] = checked(i);
    for (size_t i = last; i < out.size(); ++i) out[i] = checked(i);
    if (first == last) return;
    const double fromX = startX + back_.a * static_cast<double>(first), fromY = startY + back_.b * static_cast<double>(first);
    constexpr double kNear = 1e-6;
    if (isSharp_ && back_.a == 1 && back_.b == 0) {
      const Pixel* from = image_->row(static_cast<int>(fromY + kNear)) + static_cast<int>(fromX + kNear);
      std::copy(from, from + (last - first), out.begin() + static_cast<ptrdiff_t>(first));
      if (opacity_ != 255) {
        for (size_t i = first; i < last; ++i) out[i] = scaled(out[i], opacity_);
      }
      return;
    }
    const Pixel* pixels = image_->row(0);
    const auto width = static_cast<size_t>(image_->width());
    for (size_t i = first; i < last; ++i) {
      const double n = static_cast<double>(i - first), atX = fromX + back_.a * n, atY = fromY + back_.b * n;
      if (isSharp_) {
        out[i] = scaled(pixels[static_cast<size_t>(atY + kNear) * width + static_cast<size_t>(atX + kNear)], opacity_);
        continue;
      }
      const auto u = static_cast<uint32_t>((atX - 0.5) * 256), v = static_cast<uint32_t>((atY - 0.5) * 256);
      const Pixel* a = pixels + (v >> 8) * width + (u >> 8);
      const uint32_t r = u & 255, l = 256 - r, b = v & 255, t = 256 - b;
      const uint32_t w[4] = {l * t, r * t, l * b, r * b};
      const Pixel p[4] = {a[0], a[1], a[width], a[width + 1]};
      const auto one = [&](auto channel) {
        return static_cast<uint8_t>((p[0].*channel * w[0] + p[1].*channel * w[1] + p[2].*channel * w[2] + p[3].*channel * w[3] + 32768) >> 16);
      };
      out[i] = scaled({one(&Pixel::r), one(&Pixel::g), one(&Pixel::b), one(&Pixel::a)}, opacity_);
    }
  }

  void prepareImage() {
    if (!p_.image || p_.image->area().empty()) {
      isEmpty_ = true;
      return;
    }
    image_ = p_.image;
    part_ = p_.part.empty() ? Rect{0, 0, static_cast<float>(image_->width()), static_cast<float>(image_->height())} : p_.part;
    opacity_ = byte(p_.opacity * 255);
    // Pixels that are placed on pixels need no smoothing.
    const auto isWhole = [](double v) { return std::abs(v - std::round(v)) < 1e-6; };
    isSharp_ = !p_.isSmooth || (back_.a == 1 && back_.d == 1 && back_.b == 0 && back_.c == 0 && isWhole(back_.e) && isWhole(back_.f));
    if (isSharp_) return;
    // Something much smaller than the image shows the average of many of its pixels.
    double stepX = std::hypot(back_.a, back_.c), stepY = std::hypot(back_.b, back_.d);
    while ((stepX >= 2 && image_->width() > 1) || (stepY >= 2 && image_->height() > 1)) {
      const bool isX = stepX >= 2 && image_->width() > 1, isY = stepY >= 2 && image_->height() > 1;
      image_ = halved(*image_, isX, isY);
      back_ = Affine::scaling(isX ? 0.5 : 1, isY ? 0.5 : 1) * back_;
      if (isX) {
        stepX /= 2;
        part_.x /= 2;
        part_.w /= 2;
      }
      if (isY) {
        stepY /= 2;
        part_.y /= 2;
        part_.h /= 2;
      }
    }
  }

  Pixel pixelAt(int x, int y) const {
    const auto within = [](int v, int size, bool repeats, float from, float length) {
      if (repeats) {
        v %= size;
        return v < 0 ? v + size : v;
      }
      const int first = static_cast<int>(std::floor(from)), last = static_cast<int>(std::ceil(from + length)) - 1;
      return std::clamp(std::clamp(v, first, std::max(first, last)), 0, size - 1);
    };
    return image_->row(within(y, image_->height(), p_.repeatsY, part_.y, part_.h))[within(x, image_->width(), p_.repeatsX, part_.x, part_.w)];
  }

  Pixel sample(Point at) const {
    constexpr double kFar = 1e9;
    if (!(std::abs(at.x) < kFar && std::abs(at.y) < kFar)) return {};
    constexpr double kNear = 1e-6;
    if (!p_.repeatsX && (at.x < static_cast<double>(part_.x) - kNear || at.x > static_cast<double>(part_.right()) + kNear)) {
      if (p_.repeatsY || p_.part.empty()) return {};
    }
    if (!p_.repeatsY && (at.y < static_cast<double>(part_.y) - kNear || at.y > static_cast<double>(part_.bottom()) + kNear)) {
      if (p_.repeatsX || p_.part.empty()) return {};
    }
    if (isSharp_) return scaled(pixelAt(static_cast<int>(std::floor(at.x + kNear)), static_cast<int>(std::floor(at.y + kNear))), opacity_);
    const double x = at.x - 0.5, y = at.y - 0.5, left = std::floor(x), top = std::floor(y);
    const auto u = static_cast<float>(x - left), v = static_cast<float>(y - top);
    const int i = static_cast<int>(left), j = static_cast<int>(top);
    const Pixel a = pixelAt(i, j), b = pixelAt(i + 1, j), c = pixelAt(i, j + 1), d = pixelAt(i + 1, j + 1);
    const auto one = [&](auto channel) {
      const float upper = static_cast<float>(a.*channel) * (1 - u) + static_cast<float>(b.*channel) * u;
      const float lower = static_cast<float>(c.*channel) * (1 - u) + static_cast<float>(d.*channel) * u;
      return byte((upper * (1 - v) + lower * v) * p_.opacity);
    };
    return {one(&Pixel::r), one(&Pixel::g), one(&Pixel::b), one(&Pixel::a)};
  }

  // Where a point is along the gradient. Nothing where there is none.
  std::optional<double> along(Point at) const {
    if (p_.kind == Paint::Kind::Linear) {
      const double dx = p_.x1 - p_.x0, dy = p_.y1 - p_.y0;
      return ((at.x - p_.x0) * dx + (at.y - p_.y0) * dy) / (dx * dx + dy * dy);
    }
    if (p_.kind == Paint::Kind::Conic) {
      if (at.x == p_.x0 && at.y == p_.y0) return 0;
      const double turn = (std::atan2(at.y - p_.y0, at.x - p_.x0) - p_.angle) / (2 * kPi);
      return turn - std::floor(turn);
    }
    // The largest t for which the point is on the circle around
    // (1 - t) p0 + t p1 with radius (1 - t) r0 + t r1, if that is not negative.
    const double dx = p_.x1 - p_.x0, dy = p_.y1 - p_.y0, dr = p_.r1 - p_.r0;
    const double px = at.x - p_.x0, py = at.y - p_.y0;
    const double a = dx * dx + dy * dy - dr * dr, b = px * dx + py * dy + p_.r0 * dr, c = px * px + py * py - p_.r0 * p_.r0;
    const auto isThere = [&](double t) { return p_.r0 + t * dr >= 0; };
    if (std::abs(a) < 1e-12 * std::max(1.0, dr * dr)) {
      if (b == 0) return std::nullopt;
      const double t = c / (2 * b);
      return isThere(t) ? std::optional(t) : std::nullopt;
    }
    const double inside = b * b - a * c;
    if (inside < 0) return std::nullopt;
    const double root = std::sqrt(inside), one = (b + root) / a, two = (b - root) / a;
    if (isThere(std::max(one, two))) return std::max(one, two);
    if (isThere(std::min(one, two))) return std::min(one, two);
    return std::nullopt;
  }

  Pixel gradient(Point at) const {
    const std::optional<double> place = along(at);
    if (!place || std::isnan(*place)) return {};
    double t = *place;
    if (p_.spread == Spread::Repeat) {
      t -= std::floor(t);
    } else if (p_.spread == Spread::Reflect) {
      t = std::abs(t - 2 * std::floor(t / 2 + 0.5));
    }
    const std::vector<Paint::Stop>& stops = p_.stops;
    // Mostly between the same ones as before.
    auto next = stops.begin() + static_cast<ptrdiff_t>(lastStop_);
    if (next == stops.begin() || next == stops.end() || !(t >= (next - 1)->at && t < next->at)) {
      next = std::upper_bound(stops.begin(), stops.end(), t, [](double v, const Paint::Stop& s) { return v < s.at; });
      lastStop_ = static_cast<size_t>(next - stops.begin());
    }
    if (next == stops.begin()) return premultiplied(stops.front().color, p_.opacity);
    const Paint::Stop& before = *(next - 1);
    if (next == stops.end()) return premultiplied(before.color, p_.opacity);
    const auto part = static_cast<float>((t - before.at) / (next->at - before.at));
    const auto one = [&](uint8_t a, uint8_t b) { return static_cast<float>(a) + (static_cast<float>(b) - static_cast<float>(a)) * part; };
    if (before.color.a == 255 && next->color.a == 255 && p_.opacity >= 1) {
      return {byte(one(before.color.r, next->color.r)), byte(one(before.color.g, next->color.g)), byte(one(before.color.b, next->color.b)), 255};
    }
    const float a = one(before.color.a, next->color.a) * p_.opacity;
    return {byte(one(before.color.r, next->color.r) * a / 255), byte(one(before.color.g, next->color.g) * a / 255),
            byte(one(before.color.b, next->color.b) * a / 255), byte(a)};
  }

  const Paint& p_;
  Pixel solid_;
  mutable size_t lastStop_ = 0;
  bool isEmpty_ = false, isSharp_ = false;
  Affine back_;
  std::shared_ptr<const Bitmap> image_;
  Rect part_;
  uint8_t opacity_ = 255;
};

// ---- Putting pixels onto others ----

// https://www.w3.org/TR/compositing-1/#blending, for straight colours from 0 to 1.
struct Rgb {
  float v[3];
};
float luminosity(const Rgb& c) { return 0.3f * c.v[0] + 0.59f * c.v[1] + 0.11f * c.v[2]; }
float saturation(const Rgb& c) { return std::max({c.v[0], c.v[1], c.v[2]}) - std::min({c.v[0], c.v[1], c.v[2]}); }
Rgb withLuminosity(Rgb c, float l) {
  const float d = l - luminosity(c);
  for (float& v : c.v) v += d;
  const float lum = luminosity(c), low = std::min({c.v[0], c.v[1], c.v[2]}), high = std::max({c.v[0], c.v[1], c.v[2]});
  for (float& v : c.v) {
    if (low < 0) v = lum + (v - lum) * lum / (lum - low);
    if (high > 1) v = lum + (v - lum) * (1 - lum) / (high - lum);
  }
  return c;
}
Rgb withSaturation(Rgb c, float s) {
  const float low = std::min({c.v[0], c.v[1], c.v[2]}), size = saturation(c);
  for (float& v : c.v) v = size > 0 ? (v - low) * s / size : 0;
  return c;
}

float blend(Composite how, float b, float s) {  // what is behind, and the source
  switch (how) {
    case Composite::Multiply: return b * s;
    case Composite::Screen: return b + s - b * s;
    case Composite::Overlay: return blend(Composite::HardLight, s, b);
    case Composite::Darken: return std::min(b, s);
    case Composite::Lighten: return std::max(b, s);
    case Composite::ColorDodge: return b == 0 ? 0 : s >= 1 ? 1 : std::min(1.f, b / (1 - s));
    case Composite::ColorBurn: return b >= 1 ? 1 : s <= 0 ? 0 : 1 - std::min(1.f, (1 - b) / s);
    case Composite::HardLight: return s <= 0.5f ? b * 2 * s : b + (2 * s - 1) - b * (2 * s - 1);
    case Composite::SoftLight: {
      if (s <= 0.5f) return b - (1 - 2 * s) * b * (1 - b);
      const float d = b <= 0.25f ? ((16 * b - 12) * b + 4) * b : std::sqrt(b);
      return b + (2 * s - 1) * (d - b);
    }
    case Composite::Difference: return std::abs(b - s);
    case Composite::Exclusion: return b + s - 2 * b * s;
    default: return s;
  }
}

Pixel blended(Composite how, Pixel s, Pixel d) {
  if (s.a == 0) return d;
  if (d.a == 0) return s;
  const auto colorOf = [](Pixel p) {
    const auto a = static_cast<float>(p.a);
    return Rgb{{static_cast<float>(p.r) / a, static_cast<float>(p.g) / a, static_cast<float>(p.b) / a}};
  };
  const Rgb cs = colorOf(s), cb = colorOf(d);
  Rgb mix;
  switch (how) {
    case Composite::Hue: mix = withLuminosity(withSaturation(cs, saturation(cb)), luminosity(cb)); break;
    case Composite::Saturation: mix = withLuminosity(withSaturation(cb, saturation(cs)), luminosity(cb)); break;
    case Composite::Color: mix = withLuminosity(cs, luminosity(cb)); break;
    case Composite::Luminosity: mix = withLuminosity(cb, luminosity(cs)); break;
    default:
      for (int i = 0; i < 3; ++i) mix.v[i] = blend(how, cb.v[i], cs.v[i]);
  }
  const float as = static_cast<float>(s.a) / 255, ab = static_cast<float>(d.a) / 255;
  const auto one = [&](int i) { return byte(255 * (as * (1 - ab) * cs.v[i] + as * ab * mix.v[i] + (1 - as) * ab * cb.v[i])); };
  return {one(0), one(1), one(2), byte(255 * (as + ab - as * ab))};
}

// Two channels at a time.
Pixel over(Pixel s, Pixel d) {
  if (s.a == 255) return s;
  if (s.a == 0) return d;
  const uint32_t by = 255u - s.a;
  const auto to = std::bit_cast<uint32_t>(d), from = std::bit_cast<uint32_t>(s);
  uint32_t low = (to & 0xff00ff) * by + 0x800080, high = ((to >> 8) & 0xff00ff) * by + 0x800080;
  low = ((low + ((low >> 8) & 0xff00ff)) >> 8) & 0xff00ff;
  high = (high + ((high >> 8) & 0xff00ff)) & 0xff00ff00;
  // Premultiplied, so that the sums fit.
  return std::bit_cast<Pixel>(from + low + high);
}

Pixel composed(Composite how, Pixel s, Pixel d) {
  const uint32_t as = s.a, ad = d.a;
  uint32_t fs = 0, fd = 0;
  switch (how) {
    case Composite::SourceOver:
      return over(s, d);
    case Composite::SourceIn: fs = ad; break;
    case Composite::SourceOut: fs = 255 - ad; break;
    case Composite::SourceAtop: fs = ad; fd = 255 - as; break;
    case Composite::DestinationOver: fs = 255 - ad; fd = 255; break;
    case Composite::DestinationIn: fd = as; break;
    case Composite::DestinationOut: fd = 255 - as; break;
    case Composite::DestinationAtop: fs = 255 - ad; fd = as; break;
    case Composite::Xor: fs = 255 - ad; fd = 255 - as; break;
    case Composite::Copy: return s;
    case Composite::Clear: return {};
    case Composite::Lighter: fs = fd = 255; break;
    default: return blended(how, s, d);
  }
  const auto one = [&](uint32_t a, uint32_t b) { return static_cast<uint8_t>(std::min(255u, (a * fs + b * fd + 127) / 255)); };
  return {one(s.r, d.r), one(s.g, d.g), one(s.b, d.b), one(as, ad)};
}

// Whether it changes what the source does not cover.
bool reachesOutside(Composite how) {
  switch (how) {
    case Composite::SourceIn:
    case Composite::SourceOut:
    case Composite::DestinationIn:
    case Composite::DestinationAtop:
    case Composite::Clear:
    case Composite::Copy: return true;
    default: return false;
  }
}

// `source` is changed. The clip says how much of the result is used.
void putRow(Bitmap& to, int x, int y, std::span<const Pixel> source, Composite how, const Mask* clip) {
  Pixel* out = to.row(y) + x;
  const uint8_t* limits = clip ? clip->row(y) : nullptr;
  if (!limits) {
    if (how == Composite::SourceOver) {
      for (size_t i = 0; i < source.size(); ++i) out[i] = over(source[i], out[i]);
      return;
    }
    for (size_t i = 0; i < source.size(); ++i) out[i] = composed(how, source[i], out[i]);
    return;
  }
  limits += x - clip->area.x;
  for (size_t i = 0; i < source.size(); ++i) {
    if (limits[i] == 0) continue;
    const Pixel p = composed(how, source[i], out[i]);
    out[i] = limits[i] == 255 ? p : mixed(out[i], p, limits[i]);
  }
}

// Draws the shadow of something that is `from`, with its top left there.
void drawShadow(Bitmap& to, Bitmap from, int x, int y, const DrawOptions& options, const IntRect& area) {
  const Shadow& s = options.shadow;
  // Only its opacity counts.
  blur(from, s.sigma, s.sigma);
  const double wholeX = std::floor(s.dx), wholeY = std::floor(s.dy);
  const bool isPlaced = wholeX == s.dx && wholeY == s.dy;
  const Pixel color = premultiplied(s.color);
  const auto at = [&](int i, int j) -> uint32_t { return i < 0 || j < 0 || i >= from.width() || j >= from.height() ? 0 : from.row(j)[i].a; };
  std::vector<Pixel> line(static_cast<size_t>(area.w));
  constexpr double kFar = 1 << 24;
  const int moveX = static_cast<int>(std::clamp(wholeX, -kFar, kFar)), moveY = static_cast<int>(std::clamp(wholeY, -kFar, kFar));
  const double u = s.dx - wholeX, v = s.dy - wholeY;
  for (int row = area.y; row < area.bottom(); ++row) {
    const int j = row - moveY - y;
    for (int i = 0; i < area.w; ++i) {
      const int k = area.x + i - moveX - x;
      uint32_t a = at(k, j);
      if (!isPlaced) {
        a = static_cast<uint32_t>((a * (1 - u) + at(k - 1, j) * u) * (1 - v) + (at(k, j - 1) * (1 - u) + at(k - 1, j - 1) * u) * v + 0.5);
      }
      line[static_cast<size_t>(i)] = scaled(color, a);
    }
    putRow(to, area.x, row, line, options.how, options.clip);
  }
}

IntRect grown(const IntRect& r, int by) { return {r.x - by, r.y - by, r.w + 2 * by, r.h + 2 * by}; }

}  // namespace

void fill(Bitmap& to, const std::vector<Contour>& contours, FillRule rule, const Paint& paint, const DrawOptions& options) {
  IntRect area = to.area();
  if (options.clip) area = area.intersected(options.clip->area);
  if (area.empty()) return;
  const Shader shader(paint);
  const auto bounds = boundsOf(contours);
  const IntRect shape = bounds && !shader.isEmpty() ? IntRect::around(*bounds) : IntRect();
  const bool isEverywhere = reachesOutside(options.how);

  if (options.shadow.isVisible() && (isEverywhere || !shape.empty())) {
    // The part of the shape whose shadow can be seen.
    const Shadow& s = options.shadow;
    const int reach = static_cast<int>(std::ceil(std::min(s.sigma, 1000.0) * 3)) + 2;
    constexpr double kFar = 1 << 24;
    IntRect source = grown(area, reach);
    source.x -= static_cast<int>(std::clamp(std::floor(s.dx), -kFar, kFar));
    source.y -= static_cast<int>(std::clamp(std::floor(s.dy), -kFar, kFar));
    source = source.intersected(grown(shape.empty() ? IntRect{0, 0, 1, 1} : shape, reach));
    Bitmap alone(std::max(1, source.w), std::max(1, source.h));
    if (!source.empty() && !shape.empty()) {
      std::vector<Pixel> line;
      scan(contours, rule, source, [&](int x, int y, std::span<const uint8_t> coverage) {
        line.resize(coverage.size());
        shader.row(x, y, line);
        Pixel* out = alone.row(y - source.y) + (x - source.x);
        for (size_t i = 0; i < line.size(); ++i) out[i] = scaled(line[i], coverage[i]);
      });
    }
    IntRect seen = area;
    if (!isEverywhere) {
      seen = {source.x + static_cast<int>(std::clamp(std::floor(s.dx), -kFar, kFar)), source.y + static_cast<int>(std::clamp(std::floor(s.dy), -kFar, kFar)),
              source.w + 1, source.h + 1};
      seen = seen.intersected(area);
    }
    if (!seen.empty()) drawShadow(to, std::move(alone), source.x, source.y, options, seen);
  }

  std::vector<Pixel> line;
  if (!isEverywhere) {
    const IntRect touched = shape.intersected(area);
    if (touched.empty()) return;
    const Pixel* const solid = shader.solid();
    if (solid && !options.clip && (options.how == Composite::SourceOver || options.how == Composite::DestinationOut)) {
      // Most of all that is drawn.
      const bool isOver = options.how == Composite::SourceOver, isWhole = solid->a == 255;
      const Pixel whole = isOver ? *solid : Pixel();
      scan(contours, rule, touched, [&](int x, int y, std::span<const uint8_t> coverage) {
        Pixel* out = to.row(y) + x;
        for (size_t i = 0; i < coverage.size(); ++i) {
          const uint8_t c = coverage[i];
          if (c == 255 && isWhole) {
            out[i] = whole;
          } else if (c != 0) {
            out[i] = isOver ? over(scaled(*solid, c), out[i]) : composed(Composite::DestinationOut, scaled(*solid, c), out[i]);
          }
        }
      });
      return;
    }
    scan(contours, rule, touched, [&](int x, int y, std::span<const uint8_t> coverage) {
      line.resize(coverage.size());
      shader.row(x, y, line);
      for (size_t i = 0; i < line.size(); ++i) line[i] = scaled(line[i], coverage[i]);
      putRow(to, x, y, line, options.how, options.clip);
    });
    return;
  }
  // Every row, also those with nothing in them.
  line.resize(static_cast<size_t>(area.w));
  int next = area.y;
  const auto emptyUntil = [&](int y) {
    std::fill(line.begin(), line.end(), Pixel());
    for (; next < y; ++next) putRow(to, area.x, next, line, options.how, options.clip);
  };
  if (!shape.empty()) {
    scan(contours, rule, area, [&](int x, int y, std::span<const uint8_t> coverage) {
      emptyUntil(y);
      const std::span<Pixel> part = std::span(line).subspan(static_cast<size_t>(x - area.x), coverage.size());
      shader.row(x, y, part);
      for (size_t i = 0; i < part.size(); ++i) part[i] = scaled(part[i], coverage[i]);
      putRow(to, area.x, y, line, options.how, options.clip);
      next = y + 1;
    });
  }
  emptyUntil(area.bottom());
}

void drawBitmap(Bitmap& to, const Bitmap& from, int x, int y, float opacity, const DrawOptions& options) {
  IntRect area = to.area();
  if (options.clip) area = area.intersected(options.clip->area);
  const bool isEverywhere = reachesOutside(options.how);
  const IntRect shape = from.area().empty() ? IntRect() : IntRect{x, y, from.width(), from.height()};
  if (options.shadow.isVisible() && !area.empty() && !shape.empty()) {
    const int reach = static_cast<int>(std::ceil(std::min(options.shadow.sigma, 1000.0) * 3)) + 2;
    Bitmap larger(from.width() + 2 * reach, from.height() + 2 * reach);
    drawBitmap(larger, from, reach, reach, opacity);
    drawShadow(to, std::move(larger), x - reach, y - reach, options, area);
  }
  if (!isEverywhere) area = area.intersected(shape);
  if (area.empty()) return;
  const uint32_t part = byte(opacity * 255);
  std::vector<Pixel> line(static_cast<size_t>(area.w));
  const IntRect both = area.intersected(shape);
  for (int row = area.y; row < area.bottom(); ++row) {
    std::fill(line.begin(), line.end(), Pixel());
    if (!both.empty() && row >= both.y && row < both.bottom()) {
      const Pixel* source = from.row(row - y) + (both.x - x);
      for (int i = 0; i < both.w; ++i) line[static_cast<size_t>(both.x - area.x + i)] = scaled(source[i], part);
    }
    putRow(to, area.x, row, line, options.how, options.clip);
  }
}

void clear(Bitmap& to, const std::vector<Contour>& contours, const Mask* clip) {
  DrawOptions options;
  options.how = Composite::DestinationOut;
  options.clip = clip;
  fill(to, contours, FillRule::NonZero, Paint::solid({0, 0, 0, 255}), options);
}

// ---- Blur ----

namespace {

// Three averages in a row are close to a Gaussian.
// https://www.w3.org/TR/filter-effects-1/#feGaussianBlurElement
void average(std::vector<std::array<float, 4>>& line, std::vector<std::array<float, 4>>& other, int before, int after) {
  const int n = static_cast<int>(line.size());
  const float by = 1.f / static_cast<float>(before + after + 1);
  std::array<double, 4> sum = {};
  const auto at = [&](int i) { return i >= 0 && i < n ? &line[static_cast<size_t>(i)] : nullptr; };
  const auto add = [&](int i, double sign) {
    if (const auto* p = at(i)) {
      for (size_t k = 0; k < 4; ++k) sum[k] += sign * static_cast<double>((*p)[k]);
    }
  };
  for (int i = 0; i < std::min(after, n); ++i) add(i, 1);
  for (int i = 0; i < n; ++i) {
    add(i + after, 1);
    for (size_t k = 0; k < 4; ++k) other[static_cast<size_t>(i)][k] = static_cast<float>(sum[k]) * by;
    add(i - before, -1);
  }
  line.swap(other);
}

void blurLine(std::vector<std::array<float, 4>>& line, std::vector<std::array<float, 4>>& other, double sigma) {
  if (sigma < 2) {
    // Few enough neighbours to add them all up.
    const int reach = static_cast<int>(std::ceil(sigma * 3));
    std::vector<float> weights;
    float total = 0;
    for (int i = -reach; i <= reach; ++i) {
      weights.push_back(static_cast<float>(std::exp(-i * i / (2 * sigma * sigma))));
      total += weights.back();
    }
    const int n = static_cast<int>(line.size());
    for (int i = 0; i < n; ++i) {
      std::array<float, 4> sum = {};
      for (int k = std::max(-reach, -i); k <= reach && i + k < n; ++k) {
        for (size_t c = 0; c < 4; ++c) sum[c] += line[static_cast<size_t>(i + k)][c] * weights[static_cast<size_t>(k + reach)];
      }
      for (size_t c = 0; c < 4; ++c) other[static_cast<size_t>(i)][c] = sum[c] / total;
    }
    line.swap(other);
    return;
  }
  const int d = static_cast<int>(std::floor(sigma * 3 * std::sqrt(2 * kPi) / 4 + 0.5)), half = d / 2;
  if (d % 2 != 0) {
    for (int i = 0; i < 3; ++i) average(line, other, half, half);
  } else {
    average(line, other, half, half - 1);
    average(line, other, half - 1, half);
    average(line, other, half, half);
  }
}

}  // namespace

void blur(Bitmap& bitmap, double sigmaX, double sigmaY) {
  const auto along = [&](int lines, int length, double sigma, auto at) {
    if (!(sigma > 0.01)) return;
    sigma = std::min(sigma, 1000.0);
    std::vector<std::array<float, 4>> line(static_cast<size_t>(length)), other(line.size());
    for (int i = 0; i < lines; ++i) {
      bool isAny = false;
      for (int k = 0; k < length; ++k) {
        const Pixel& p = at(i, k);
        isAny = isAny || p.a != 0;
        line[static_cast<size_t>(k)] = {static_cast<float>(p.r), static_cast<float>(p.g), static_cast<float>(p.b), static_cast<float>(p.a)};
      }
      if (!isAny) continue;
      blurLine(line, other, sigma);
      for (int k = 0; k < length; ++k) {
        const auto& v = line[static_cast<size_t>(k)];
        const uint8_t a = byte(v[3]);
        at(i, k) = {std::min(byte(v[0]), a), std::min(byte(v[1]), a), std::min(byte(v[2]), a), a};
      }
    }
  };
  along(bitmap.height(), bitmap.width(), sigmaX, [&](int y, int x) -> Pixel& { return bitmap.row(y)[x]; });
  along(bitmap.width(), bitmap.height(), sigmaY, [&](int x, int y) -> Pixel& { return bitmap.row(y)[x]; });
}

void apply(Bitmap& bitmap, const std::vector<Filter>& filters) {
  for (const Filter& f : filters) {
    if (f.kind == Filter::Kind::Blur) {
      blur(bitmap, static_cast<double>(f.sigma), static_cast<double>(f.sigma));
    } else if (f.kind == Filter::Kind::DropShadow) {
      Bitmap before(bitmap.width(), bitmap.height());
      std::swap(before, bitmap);
      const DrawOptions options{.shadow = {f.color, static_cast<double>(f.dx), static_cast<double>(f.dy), static_cast<double>(f.sigma)}};
      if (options.shadow.isVisible()) drawShadow(bitmap, before, 0, 0, options, bitmap.area());
      drawBitmap(bitmap, before, 0, 0, 1);
    } else {
      for (Pixel& p : bitmap.pixels()) {
        const gfx::Color c = straight(p);
        const float v[5] = {static_cast<float>(c.r), static_cast<float>(c.g), static_cast<float>(c.b), static_cast<float>(c.a), 255};
        float out[4] = {};
        for (size_t row = 0; row < 4; ++row) {
          for (size_t i = 0; i < 5; ++i) out[row] += f.matrix[row * 5 + i] * v[i];
        }
        p = premultiplied({byte(out[0]), byte(out[1]), byte(out[2]), byte(out[3])});
      }
    }
  }
}

}  // namespace twb::gfx
