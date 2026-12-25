#include "layout/paint_values.h"

#include <algorithm>
#include <cmath>
#include <numbers>

#include "css/properties.h"

namespace twb::layout {

using namespace css;
using gfx::Color;
using gfx::Rect;
using Kind = Term::Kind;

namespace {

constexpr size_t kMaxStops = 120;  // the GPU process takes a few more
constexpr float kMaxSigma = 2000;

bool isColor(const Term& t) { return t.is(Kind::Color) || t.is(Kind::CurrentColor); }
Color colorOf(const Term& t, Color current) { return t.is(Kind::CurrentColor) ? current : t.color; }

// Of a number or a percentage, for filters.
float amountOf(const Term& f, float otherwise) {
  if (f.parts.empty()) return otherwise;
  const Term& t = f.parts[0];
  return finite(t.is(Kind::Length) ? static_cast<double>(t.percent) / 100 : t.number);
}

struct Stop {
  std::optional<float> at;
  Color color;
  bool isHint = false;
};

// Finds a place for each stop, and turns hints into stops.
std::vector<gfx::Gradient::Stop> placed(std::vector<Stop> stops) {
  if (!stops.front().at) stops.front().at = 0;
  if (!stops.back().at) stops.back().at = 1;
  // Not before an earlier one.
  float last = *stops.front().at;
  for (Stop& s : stops) {
    if (s.at) last = *s.at = std::max(last, *s.at);
  }
  for (size_t i = 1; i < stops.size(); ++i) {
    if (stops[i].at) continue;
    size_t next = i;
    while (!stops[next].at) ++next;
    const float from = *stops[i - 1].at, step = (*stops[next].at - from) / static_cast<float>(next - i + 1);
    for (size_t k = i; k < next; ++k) stops[k].at = from + step * static_cast<float>(k - i + 1);
  }
  std::vector<gfx::Gradient::Stop> out;
  for (size_t i = 0; i < stops.size() && out.size() < kMaxStops; ++i) {
    if (!stops[i].isHint) {
      out.push_back({*stops[i].at, stops[i].color});
      continue;
    }
    const Stop &a = stops[i - 1], &b = stops[i + 1];
    const float from = *a.at, size = *b.at - from;
    if (size <= 0) continue;
    const float middle = (*stops[i].at - from) / size;
    if (middle <= 0 || middle >= 1) {
      out.push_back({middle <= 0 ? from : *b.at, middle <= 0 ? b.color : a.color});
      continue;
    }
    const float power = std::log(0.5f) / std::log(middle);
    constexpr int kSteps = 10;
    for (int k = 1; k < kSteps; ++k) {
      const float t = static_cast<float>(k) / kSteps, c = std::pow(t, power);
      const auto mix = [&](uint8_t x, uint8_t y) { return static_cast<uint8_t>(std::lround(static_cast<float>(x) + (static_cast<float>(y) - static_cast<float>(x)) * c)); };
      out.push_back({from + size * t, {mix(a.color.r, b.color.r), mix(a.color.g, b.color.g), mix(a.color.b, b.color.b), mix(a.color.a, b.color.a)}});
    }
  }
  return out;
}

std::array<float, 20> scaledColors(float by, float plus = 0) {
  return {by, 0, 0, 0, plus, 0, by, 0, 0, plus, 0, 0, by, 0, plus, 0, 0, 0, 1, 0};
}

}  // namespace

// What the primitives of the Filter Effects standard do.
std::array<float, 20> saturation(float s) {
  return {0.213f + 0.787f * s, 0.715f - 0.715f * s, 0.072f - 0.072f * s, 0, 0,  //
          0.213f - 0.213f * s, 0.715f + 0.285f * s, 0.072f - 0.072f * s, 0, 0,  //
          0.213f - 0.213f * s, 0.715f - 0.715f * s, 0.072f + 0.928f * s, 0, 0,  //
          0,                   0,                   0,                   1, 0};
}

namespace {

std::array<float, 20> sepia(float amount) {
  const float k = 1 - std::min(amount, 1.f);
  return {0.393f + 0.607f * k, 0.769f - 0.769f * k, 0.189f - 0.189f * k, 0, 0,  //
          0.349f - 0.349f * k, 0.686f + 0.314f * k, 0.168f - 0.168f * k, 0, 0,  //
          0.272f - 0.272f * k, 0.534f - 0.534f * k, 0.131f + 0.869f * k, 0, 0,  //
          0,                   0,                   0,                   1, 0};
}

}  // namespace

std::array<float, 20> hueRotation(double degrees) {
  const double a = std::remainder(degrees, 360) * std::numbers::pi / 180;
  const auto c = static_cast<float>(std::cos(a)), s = static_cast<float>(std::sin(a));
  return {0.213f + c * 0.787f - s * 0.213f, 0.715f - c * 0.715f - s * 0.715f, 0.072f - c * 0.072f + s * 0.928f, 0, 0,  //
          0.213f - c * 0.213f + s * 0.143f, 0.715f + c * 0.285f + s * 0.140f, 0.072f - c * 0.072f - s * 0.283f, 0, 0,  //
          0.213f - c * 0.213f - s * 0.787f, 0.715f - c * 0.715f + s * 0.715f, 0.072f + c * 0.928f + s * 0.072f, 0, 0,  //
          0,                                0,                                0,                                1, 0};
}

// ---- Corners ----

gfx::Corners fitted(gfx::Corners c, float width, float height) {
  float by = 1;
  const auto fit = [&](float a, float b, float size) {
    if (a + b > size && a + b > 0) by = std::min(by, std::max(0.f, size) / (a + b));
  };
  fit(c.x[0], c.x[1], width);
  fit(c.x[3], c.x[2], width);
  fit(c.y[0], c.y[3], height);
  fit(c.y[1], c.y[2], height);
  return by < 1 ? c.scaled(by, by) : c;
}

gfx::Corners cornersOf(const ComputedStyle& style, float width, float height) {
  gfx::Corners c;
  if (!style.terms) return c;
  constexpr Prop kCorners[] = {Prop::RadiusTopLeft, Prop::RadiusTopRight, Prop::RadiusBottomRight, Prop::RadiusBottomLeft};
  for (size_t i = 0; i < 4; ++i) {
    if (isInitial(style, kCorners[i])) continue;
    const Terms& t = termsOf(style, kCorners[i]);
    c.x[i] = std::max(0.f, t[0].toLength().resolve(width));
    c.y[i] = std::max(0.f, t.back().toLength().resolve(height));
    if (c.x[i] <= 0 || c.y[i] <= 0) c.x[i] = c.y[i] = 0;
  }
  return fitted(c, width, height);
}

gfx::Corners spread(const gfx::Corners& c, float by) {
  gfx::Corners out;
  for (size_t i = 0; i < 4; ++i) {
    if (c.x[i] <= 0 || c.y[i] <= 0) continue;
    // Nearly square corners stay nearly square.
    const auto grown = [&](float r) {
      if (by <= 0) return std::max(0.f, r + by);
      const float k = r < by ? 1 - std::pow(1 - r / by, 3.f) : 1;
      return r + by * k;
    };
    out.x[i] = grown(c.x[i]);
    out.y[i] = grown(c.y[i]);
  }
  return out;
}

// ---- Shadows and filters ----

std::vector<Shadow> shadowsOf(const ComputedStyle& style, Prop prop) {
  std::vector<Shadow> out;
  if (isInitial(style, prop)) return out;
  for (const auto layer : layersOf(termsOf(style, prop))) {
    Shadow s;
    float* const lengths[] = {&s.x, &s.y, &s.blur, &s.spread};
    size_t n = 0;
    for (const Term& t : layer) {
      if (isColor(t)) s.color = colorOf(t, style.color);
      if (t.is(Kind::Length) && n < 4) *lengths[n++] = t.toLength().px;
      if (t.isWord("inset")) s.isInside = true;
    }
    if (n >= 2) out.push_back(s);
  }
  return out;
}

std::vector<gfx::Filter> filtersOf(const ComputedStyle& style, Prop prop, float scale) {
  std::vector<gfx::Filter> out;
  if (isInitial(style, prop)) return out;
  for (const Term& t : termsOf(style, prop)) {
    if (!t.is(Kind::Function) || out.size() >= 16) continue;
    gfx::Filter f;
    if (t.text == "blur" || t.text == "drop-shadow") {
      f.kind = t.text == "blur" ? gfx::Filter::Kind::Blur : gfx::Filter::Kind::DropShadow;
      f.color = style.color;
      float lengths[3] = {};
      size_t n = f.kind == gfx::Filter::Kind::Blur ? 2 : 0;
      for (const Term& p : t.parts) {
        if (isColor(p)) f.color = colorOf(p, style.color);
        if (p.is(Kind::Length) && n < 3) lengths[n++] = p.toLength().px * scale;
      }
      f.dx = lengths[0];
      f.dy = lengths[1];
      f.sigma = std::clamp(lengths[2], 0.f, kMaxSigma);
      out.push_back(f);
      continue;
    }
    const float amount = amountOf(t, t.text == "hue-rotate" ? 0 : 1);
    if (t.text == "brightness") {
      f.matrix = scaledColors(amount);
    } else if (t.text == "contrast") {
      f.matrix = scaledColors(amount, 0.5f - 0.5f * amount);
    } else if (t.text == "invert") {
      const float k = std::min(amount, 1.f);
      f.matrix = scaledColors(1 - 2 * k, k);
    } else if (t.text == "grayscale") {
      const float k = 1 - std::min(amount, 1.f);
      f.matrix = {0.2126f + 0.7874f * k, 0.7152f - 0.7152f * k, 0.0722f - 0.0722f * k, 0, 0,  //
                  0.2126f - 0.2126f * k, 0.7152f + 0.2848f * k, 0.0722f - 0.0722f * k, 0, 0,  //
                  0.2126f - 0.2126f * k, 0.7152f - 0.7152f * k, 0.0722f + 0.9278f * k, 0, 0,  //
                  0,                     0,                     0,                     1, 0};
    } else if (t.text == "saturate") {
      f.matrix = saturation(amount);
    } else if (t.text == "sepia") {
      f.matrix = sepia(amount);
    } else if (t.text == "hue-rotate") {
      f.matrix = hueRotation(t.parts.empty() ? 0 : t.parts[0].number);
    } else if (t.text == "opacity") {
      f.matrix = scaledColors(1);
      f.matrix[18] = std::min(amount, 1.f);
    } else {
      continue;
    }
    out.push_back(f);
  }
  return out;
}

gfx::BlendMode blendModeOf(const Term& word) {
  constexpr std::string_view kNames[] = {"normal",     "multiply",   "screen",     "overlay",   "darken",     "lighten",
                                         "color-dodge", "color-burn", "hard-light", "soft-light", "difference", "exclusion",
                                         "hue",        "saturation", "color",      "luminosity", "plus-lighter"};
  for (size_t i = 0; i < std::size(kNames); ++i) {
    if (word.isWord(kNames[i])) return static_cast<gfx::BlendMode>(i);
  }
  return gfx::BlendMode::Normal;
}

// ---- Images ----

Point placeOf(const Term& p, float width, float height) {
  if (p.parts.size() < 2) return {width / 2, height / 2};
  return {p.parts[0].toLength().resolve(width), p.parts[1].toLength().resolve(height)};
}

std::optional<gfx::Gradient> gradientOf(const Term& image, float width, float height, Color current) {
  if (!image.is(Kind::Function) || !image.text.ends_with("gradient")) return std::nullopt;
  gfx::Gradient g;
  g.isRepeating = image.text.find("repeating") != std::string::npos;
  const bool isOld = image.text.starts_with("-webkit-");
  const bool isConic = image.text.find("conic") != std::string::npos, isRadial = image.text.find("radial") != std::string::npos;
  g.kind = isConic ? gfx::Gradient::Kind::Conic : isRadial ? gfx::Gradient::Kind::Radial : gfx::Gradient::Kind::Linear;
  const auto layers = layersOf(image.parts);
  size_t first = 0;
  const auto isStop = [](std::span<const Term> layer) { return !layer.empty() && std::any_of(layer.begin(), layer.end(), isColor); };
  while (first < layers.size() && !isStop(layers[first])) ++first;

  // How long the line is that percentages of stops refer to.
  float length = 1;
  if (isConic) {
    Point center{width / 2, height / 2};
    float from = 0;
    if (first > 0) {
      for (const Term& t : layers[0]) {
        if (t.is(Kind::Angle)) from = static_cast<float>(std::remainder(t.number, 360) / 360);
        if (t.is(Kind::Position)) center = placeOf(t, width, height);
      }
    }
    g.x = center.x;
    g.y = center.y;
    g.x2 = from;
  } else if (isRadial) {
    Point center{width / 2, height / 2};
    bool isCircle = false, isEllipse = false;
    std::string_view extent = "farthest-corner";
    float radii[2] = {};
    size_t given = 0;
    for (size_t i = 0; i < first; ++i) {
      for (const Term& t : layers[i]) {
        if (t.is(Kind::Position)) center = placeOf(t, width, height);
        if (t.isWord("circle")) isCircle = true;
        if (t.isWord("ellipse")) isEllipse = true;
        if (t.is(Kind::Word) && (t.text.find('-') != std::string::npos)) extent = t.text;
        if (t.isWord("contain")) extent = "closest-side";
        if (t.is(Kind::Length) && given < 2) {
          radii[given] = t.toLength().resolve(given == 0 ? width : height);
          ++given;
        }
      }
    }
    if (given == 1 && !isEllipse) isCircle = true;
    if (given == 1) radii[1] = radii[0];
    if (given == 0) {
      const float l = std::abs(center.x), r = std::abs(width - center.x), t = std::abs(center.y), b = std::abs(height - center.y);
      const bool isClosest = extent.starts_with("closest"), isCorner = extent.ends_with("corner");
      const float x = isClosest ? std::min(l, r) : std::max(l, r), y = isClosest ? std::min(t, b) : std::max(t, b);
      if (isCircle) {
        radii[0] = radii[1] = isCorner ? std::hypot(x, y) : isClosest ? std::min(x, y) : std::max(x, y);
      } else {
        const float k = isCorner ? std::numbers::sqrt2_v<float> : 1;
        radii[0] = x * k;
        radii[1] = y * k;
      }
    }
    g.x = center.x;
    g.y = center.y;
    g.x2 = std::clamp(radii[0], 0.001f, 1e6f);
    g.y2 = std::clamp(radii[1], 0.001f, 1e6f);
    length = g.x2;
  } else {
    double angle = isOld ? 270 : 180;  // to the bottom
    bool isCorner = false;
    float cx = 0, cy = 0;
    if (first > 0) {
      for (const Term& t : layers[0]) {
        if (t.is(Kind::Angle)) angle = t.number;
        const float sign = isOld ? -1 : 1;
        if (t.isWord("left")) cx = -sign;
        if (t.isWord("right")) cx = sign;
        if (t.isWord("top")) cy = -sign;
        if (t.isWord("bottom")) cy = sign;
      }
      isCorner = cx != 0 && cy != 0;
    }
    if (isOld) angle = 90 - angle;
    if (cx != 0 || cy != 0) angle = cy < 0 ? 0 : cy > 0 ? 180 : cx > 0 ? 90 : 270;
    double a = angle * std::numbers::pi / 180;
    // The line in the middle goes through the two other corners.
    if (isCorner) a = std::atan2(static_cast<double>(cx * height), static_cast<double>(-cy * width));
    const auto s = static_cast<float>(std::sin(a)), c = static_cast<float>(std::cos(a));
    length = std::max(0.001f, std::abs(width * s) + std::abs(height * c));
    g.x = width / 2 - s * length / 2;
    g.y = height / 2 + c * length / 2;
    g.x2 = width / 2 + s * length / 2;
    g.y2 = height / 2 - c * length / 2;
  }

  std::vector<Stop> stops;
  for (size_t i = first; i < layers.size() && stops.size() < kMaxStops; ++i) {
    Stop s;
    std::optional<float> at[2];
    size_t n = 0;
    bool hasColor = false;
    for (const Term& t : layers[i]) {
      if (isColor(t)) {
        s.color = colorOf(t, current);
        hasColor = true;
      } else if (n < 2) {
        const float v = t.is(Kind::Angle) ? static_cast<float>(t.number / 360) : t.toLength().resolve(isConic ? 1 : length) / length;
        at[n++] = std::clamp(v, -1e4f, 1e4f);
      }
    }
    s.isHint = !hasColor;
    s.at = at[0];
    stops.push_back(s);
    if (n == 2) {
      s.at = at[1];
      stops.push_back(s);
    }
  }
  if (stops.empty() || stops.front().isHint || stops.back().isHint) return std::nullopt;
  if (stops.size() == 1) stops.push_back(stops[0]);
  g.stops = placed(std::move(stops));
  return g;
}

ImageChoice imageOf(const Term& t, float scale) {
  if (t.is(Kind::Url)) return {t.text.empty() ? nullptr : &t, 1};
  if (!t.is(Kind::Function)) return {};
  if (!t.text.ends_with("image-set")) return {&t, 1};
  ImageChoice best;
  for (const auto option : layersOf(t.parts)) {
    float density = 1;
    bool isKnown = true;
    for (const Term& p : option) {
      if (p.is(Kind::Resolution)) density = std::max(0.01f, static_cast<float>(p.number));
      if (p.isFunction("type")) {
        const std::string& type = p.parts[0].text;
        isKnown = type == "image/png" || type == "image/jpeg" || type == "image/gif" || type == "image/webp" || type == "image/avif" || type == "image/svg+xml";
      }
    }
    if (!isKnown || option.empty()) continue;
    // The smallest that is sharp, or else the largest.
    const bool isBetter = !best.image || (best.density < scale ? density > best.density : density >= scale && density < best.density);
    if (isBetter) best = {&option[0], density};
  }
  return best;
}

// ---- Transforms ----

bool isTransformed(const ComputedStyle& s) {
  return s.terms && !(isInitial(s, Prop::Transform) && isInitial(s, Prop::Translate) && isInitial(s, Prop::Rotate) && isInitial(s, Prop::Scale));
}

namespace {

bool willChange(const ComputedStyle& s, std::initializer_list<std::string_view> names) {
  if (isInitial(s, Prop::WillChange)) return false;
  const Terms& t = termsOf(s, Prop::WillChange);
  return std::any_of(t.begin(), t.end(), [&](const Term& x) { return std::any_of(names.begin(), names.end(), [&](std::string_view n) { return x.isWord(n); }); });
}

}  // namespace

bool isGroup(const ComputedStyle& s) {
  if (s.opacity < 1) return true;
  if (!s.terms) return false;
  constexpr Prop kGroups[] = {Prop::Filter, Prop::BackdropFilter, Prop::MixBlendMode, Prop::Isolation, Prop::Perspective,
                              Prop::ClipPath, Prop::MaskImage, Prop::TransformStyle};
  return isTransformed(s) || std::any_of(std::begin(kGroups), std::end(kGroups), [&](Prop p) { return !isInitial(s, p); }) ||
         willChange(s, {"transform", "opacity", "filter", "translate", "rotate", "scale", "perspective", "clip-path", "mask", "mask-image", "mix-blend-mode", "isolation", "backdrop-filter"});
}

bool holdsFixed(const ComputedStyle& s) {
  return s.terms && (isTransformed(s) || !isInitial(s, Prop::Perspective) || !isInitial(s, Prop::Filter) || !isInitial(s, Prop::BackdropFilter) ||
                     !isInitial(s, Prop::TransformStyle) || willChange(s, {"transform", "translate", "rotate", "scale", "perspective", "filter", "backdrop-filter"}));
}

Matrix transformOf(const ComputedStyle& s, const Rect& r) {
  Matrix m;
  if (!isTransformed(s)) return m;
  const auto lengths = [&](Prop p) {
    std::array<double, 3> out{};
    const Terms& t = termsOf(s, p);
    for (size_t i = 0; i < std::min<size_t>(t.size(), 3); ++i) out[i] = static_cast<double>(t[i].toLength().resolve(i == 0 ? r.w : r.h));
    return out;
  };
  if (!isInitial(s, Prop::Translate)) {
    const auto [x, y, z] = lengths(Prop::Translate);
    m = Matrix::translation(x, y, z);
  }
  if (!isInitial(s, Prop::Rotate)) {
    const Terms& t = termsOf(s, Prop::Rotate);
    double axis[3] = {0, 0, 1};
    if (t.size() == 4) {
      for (size_t i = 0; i < 3; ++i) axis[i] = t[i].number;
    } else if (t.size() == 2) {
      axis[0] = t[0].isWord("x");
      axis[1] = t[0].isWord("y");
      axis[2] = t[0].isWord("z");
    }
    m = m * Matrix::rotation(axis[0], axis[1], axis[2], t.back().number);
  }
  if (!isInitial(s, Prop::Scale)) {
    const Terms& t = termsOf(s, Prop::Scale);
    m = m * Matrix::scaling(t[0].number, t.size() > 1 ? t[1].number : t[0].number, t.size() > 2 ? t[2].number : 1);
  }
  m = m * matrixOf(termsOf(s, Prop::Transform), r.w, r.h);
  const Terms& origin = termsOf(s, Prop::TransformOrigin);
  const Point p = placeOf(origin[0], r.w, r.h);
  const double x = static_cast<double>(r.x + p.x), y = static_cast<double>(r.y + p.y), z = origin.size() > 1 ? origin[1].number : 0;
  return Matrix::translation(x, y, z) * m * Matrix::translation(-x, -y, -z);
}

Matrix perspectiveOf(const ComputedStyle& s, const Rect& r) {
  if (!s.terms || isInitial(s, Prop::Perspective)) return {};
  const Point p = placeOf(termsOf(s, Prop::PerspectiveOrigin)[0], r.w, r.h);
  const double x = static_cast<double>(r.x + p.x), y = static_cast<double>(r.y + p.y);
  return Matrix::translation(x, y) * Matrix::perspective(std::max(1.0, termsOf(s, Prop::Perspective)[0].number)) * Matrix::translation(-x, -y);
}

bool keepsDepth(const ComputedStyle& s) {
  // Things that have to be drawn as one are flat.
  return s.terms && isWord(s, Prop::TransformStyle, "preserve-3d") && s.opacity >= 1 && isInitial(s, Prop::Filter) &&
         isInitial(s, Prop::BackdropFilter) && isInitial(s, Prop::MixBlendMode) && isInitial(s, Prop::Isolation) && isInitial(s, Prop::ClipPath) &&
         isInitial(s, Prop::MaskImage) && s.overflowX == Overflow::Visible && s.overflowY == Overflow::Visible;
}

// ---- Shapes ----

Rect clipBoxOf(const ComputedStyle& s, const Rect& border, const Edges<float>& b, const Edges<float>& p, const Edges<float>& m) {
  Rect box = border;
  const auto shrink = [&](const Edges<float>& e, float sign) {
    box = {box.x + e.left * sign, box.y + e.top * sign, std::max(0.f, box.w - (e.left + e.right) * sign), std::max(0.f, box.h - (e.top + e.bottom) * sign)};
  };
  for (const Term& t : termsOf(s, Prop::ClipPath)) {
    if (t.isWord("padding-box") || t.isWord("content-box") || t.isWord("fill-box")) shrink(b, 1);
    if (t.isWord("content-box") || t.isWord("fill-box")) shrink(p, 1);
    if (t.isWord("margin-box")) shrink(m, -1);
  }
  return box;
}

std::optional<ClipShape> clipShapeOf(const ComputedStyle& s, const Rect& border, const Edges<float>& b, const Edges<float>& p, const Edges<float>& m) {
  if (isInitial(s, Prop::ClipPath)) return std::nullopt;
  const Rect box = clipBoxOf(s, border, b, p, m);
  const Terms& all = termsOf(s, Prop::ClipPath);
  const Term* shape = nullptr;
  bool hasBox = false;
  for (const Term& t : all) {
    if (t.is(Kind::Function)) shape = &t;
    hasBox |= t.is(Kind::Word);
  }
  if (!shape) {
    if (!hasBox) return std::nullopt;
    return ClipShape{box, all[0].isWord("border-box") ? cornersOf(s, border.w, border.h) : gfx::Corners()};
  }
  const std::string& name = shape->text;
  const auto& parts = shape->parts;
  if (name == "circle" || name == "ellipse") {
    Point center{box.w / 2, box.h / 2};
    float radius[2] = {-1, -1};
    size_t n = 0;
    const auto from = [&](const Term& t, bool isAcross) {
      const float l = std::abs(center.x), r = std::abs(box.w - center.x), top = std::abs(center.y), bottom = std::abs(box.h - center.y);
      if (t.is(Kind::Length)) {
        const float base = name == "circle" ? std::hypot(box.w, box.h) / std::numbers::sqrt2_v<float> : isAcross ? box.w : box.h;
        return std::max(0.f, t.toLength().resolve(base));
      }
      const bool isClosest = t.text.starts_with("closest");
      const auto pick = [&](float x, float y) { return isClosest ? std::min(x, y) : std::max(x, y); };
      if (t.text.ends_with("corner")) return pick(std::hypot(l, top), pick(std::hypot(r, top), pick(std::hypot(l, bottom), std::hypot(r, bottom))));
      if (name == "circle") return pick(pick(l, r), pick(top, bottom));
      return isAcross ? pick(l, r) : pick(top, bottom);
    };
    for (const Term& t : parts) {
      if (t.is(Kind::Position)) center = placeOf(t, box.w, box.h);
    }
    for (const Term& t : parts) {
      if (t.isWord("at")) break;
      if (n < 2) {
        radius[n] = from(t, n == 0);
        ++n;
      }
    }
    if (n == 0) {
      const Term side = Term::word("closest-side");
      radius[0] = from(side, true);
      radius[1] = from(side, false);
    }
    if (name == "circle") radius[1] = radius[0];
    ClipShape out{{box.x + center.x - radius[0], box.y + center.y - radius[1], 2 * radius[0], 2 * radius[1]}, {}};
    for (size_t i = 0; i < 4; ++i) {
      out.corners.x[i] = radius[0];
      out.corners.y[i] = radius[1];
    }
    return out;
  }
  if (name != "inset" && name != "xywh" && name != "rect") return std::nullopt;
  float v[4] = {};
  size_t n = 0, i = 0;
  for (; i < parts.size() && !parts[i].isWord("round"); ++i, ++n) {
    if (n == 4) return std::nullopt;
    const bool isDown = name == "xywh" ? n % 2 == 1 : n % 2 == 0;
    const float base = isDown ? box.h : box.w;
    v[n] = parts[i].isWord("auto") ? (n == 1 ? box.w : n == 2 ? box.h : 0) : parts[i].toLength().resolve(base);
  }
  Rect r;
  if (name == "xywh") {
    r = {box.x + v[0], box.y + v[1], std::max(0.f, v[2]), std::max(0.f, v[3])};
  } else if (name == "rect") {
    r = {box.x + v[3], box.y + v[0], std::max(0.f, v[1] - v[3]), std::max(0.f, v[2] - v[0])};
  } else {
    if (n < 2) v[1] = v[0];
    if (n < 3) v[2] = v[0];
    if (n < 4) v[3] = v[1];
    r = {box.x + v[3], box.y + v[0], std::max(0.f, box.w - v[1] - v[3]), std::max(0.f, box.h - v[0] - v[2])};
  }
  ClipShape out{r, {}};
  if (i < parts.size()) {
    std::vector<Length> radii[2];
    size_t k = 0;
    for (++i; i < parts.size(); ++i) {
      if (parts[i].is(Kind::Slash)) {
        k = 1;
      } else {
        radii[k].push_back(parts[i].toLength());
      }
    }
    if (radii[1].empty()) radii[1] = radii[0];
    for (size_t axis = 0; axis < 2; ++axis) {
      auto& list = radii[axis];
      if (list.empty()) return out;
      if (list.size() < 2) list.push_back(list[0]);
      if (list.size() < 3) list.push_back(list[0]);
      if (list.size() < 4) list.push_back(list[1]);
      for (size_t c = 0; c < 4; ++c) (axis == 0 ? out.corners.x : out.corners.y)[c] = std::max(0.f, list[c].resolve(axis == 0 ? box.w : box.h));
    }
    out.corners = fitted(out.corners, r.w, r.h);
  }
  return out;
}

bool findImage(gfx::DrawImage& draw, const ImageInfo& info, ImageProvider& images, float width, float height, const gfx::Rect& whole) {
  draw.image = info.id;
  if (!info.scalable) return info.id != 0;
  const auto picture = info.scalable->at(width, height);
  if (!picture) return false;
  static constexpr float kMaxWhole = 2048, kMaxSide = 4096;
  const auto pixels = [](float v) { return static_cast<int>(std::clamp(std::ceil(v), 1.f, kMaxSide)); };
  gfx::Rect area{0, 0, width, height};
  float w = whole.w, h = whole.h;
  // All of it, unless it is large, as it will stay the same then when it moves.
  const bool isRepeated = !draw.tile.empty();
  if (!isRepeated && (w > kMaxWhole || h > kMaxWhole)) {
    area = {draw.part.x * width, draw.part.y * height, draw.part.w * width, draw.part.h * height};
    w = draw.rect.w;
    h = draw.rect.h;
    draw.part = {0, 0, 1, 1};
  }
  draw.image = images.pictureFor(picture, area, pixels(w), pixels(h)).id;
  return draw.image != 0;
}

}  // namespace twb::layout
