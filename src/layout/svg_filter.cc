#include "layout/svg_filter.h"

#include <algorithm>
#include <cmath>
#include <map>

#include "css/terms.h"
#include "layout/paint_values.h"

namespace twb::layout {

using namespace css;
using dom::Element;
using gfx::Affine;
using gfx::Bitmap;
using gfx::IntRect;
using gfx::Pixel;
using gfx::Rect;
using svg::Along;
using svg::Room;
using Kind = SvgEffect::Kind;

namespace {

constexpr size_t kMaxEffects = 64;
constexpr int kMaxKernel = 15, kMaxOctaves = 10, kMaxRadius = 200;

// ---- Reading ----

// Where the results have their names.
struct Names {
  std::map<std::string, int, std::less<>> known;
  int last = SvgEffect::kSource;

  int of(const Element& e, std::string_view attribute) const {
    const std::string* const name = e.attribute(attribute);
    if (!name) return last;
    if (*name == "SourceGraphic") return SvgEffect::kSource;
    if (*name == "SourceAlpha") return SvgEffect::kSourceAlpha;
    if (*name == "BackgroundImage" || *name == "BackgroundAlpha" || *name == "FillPaint" || *name == "StrokePaint") return SvgEffect::kEmpty;
    const auto it = known.find(*name);
    return it == known.end() ? last : it->second;
  }
};

double numberOf(const Element& e, std::string_view name, double otherwise) {
  const std::string* const v = e.attribute(name);
  const auto all = v ? svg::numbersOf(*v) : std::vector<double>();
  return all.empty() || !std::isfinite(all[0]) ? otherwise : std::clamp(all[0], -1e6, 1e6);
}
std::pair<double, double> pairOf(const Element& e, std::string_view name, double otherwise) {
  const std::string* const v = e.attribute(name);
  const auto all = v ? svg::numbersOf(*v) : std::vector<double>();
  const double first = all.empty() ? otherwise : std::clamp(all[0], -1e6, 1e6);
  return {first, all.size() > 1 ? std::clamp(all[1], -1e6, 1e6) : first};
}

void readMatrix(const Element& e, SvgEffect& out) {
  const std::string& type = e.attributeOrEmpty("type");
  const auto values = svg::numbersOf(e.attributeOrEmpty("values"));
  if (type == "saturate") {
    out.matrix = saturation(static_cast<float>(values.empty() ? 1 : std::clamp(values[0], 0.0, 1e4)));
  } else if (type == "hueRotate") {
    out.matrix = hueRotation(values.empty() ? 0 : values[0]);
  } else if (type == "luminanceToAlpha") {
    out.matrix = {};
    out.matrix[15] = 0.2126f;
    out.matrix[16] = 0.7152f;
    out.matrix[17] = 0.0722f;
  } else {
    out.matrix = {1, 0, 0, 0, 0, 0, 1, 0, 0, 0, 0, 0, 1, 0, 0, 0, 0, 0, 1, 0};
    if (values.size() != 20) return;
    for (size_t i = 0; i < 20; ++i) out.matrix[i] = static_cast<float>(std::clamp(values[i], -1e6, 1e6));
  }
}

std::array<uint8_t, 256> tableOf(const Element* f) {
  std::array<uint8_t, 256> out;
  const std::string type = f ? f->attributeOrEmpty("type") : "";
  const auto values = f ? svg::numbersOf(f->attributeOrEmpty("tableValues")) : std::vector<double>();
  const auto number = [&](std::string_view name, double otherwise) { return f ? numberOf(*f, name, otherwise) : otherwise; };
  const double slope = number("slope", 1), intercept = number("intercept", 0), amplitude = number("amplitude", 1), exponent = number("exponent", 1), offset = number("offset", 0);
  for (size_t i = 0; i < 256; ++i) {
    const double c = static_cast<double>(i) / 255;
    double v = c;
    if (type == "linear") {
      v = slope * c + intercept;
    } else if (type == "gamma") {
      v = amplitude * std::pow(c, exponent) + offset;
    } else if (type == "discrete" && !values.empty()) {
      v = values[std::min(values.size() - 1, static_cast<size_t>(c * static_cast<double>(values.size())))];
    } else if (type == "table" && !values.empty()) {
      const double at = c * static_cast<double>(values.size() - 1);
      const size_t k = std::min(values.size() - 1, static_cast<size_t>(at)), next = std::min(values.size() - 1, k + 1);
      v = values[k] + (at - static_cast<double>(k)) * (values[next] - values[k]);
    }
    out[i] = static_cast<uint8_t>(std::lround(255 * std::clamp(std::isfinite(v) ? v : 0, 0.0, 1.0)));
  }
  return out;
}

void readConvolution(const Element& e, SvgEffect& out) {
  const auto [columns, rows] = pairOf(e, "order", 3);
  if (columns < 1 || rows < 1 || columns > kMaxKernel || rows > kMaxKernel || columns != std::floor(columns) || rows != std::floor(rows)) return;
  out.columns = static_cast<int>(columns);
  out.rows = static_cast<int>(rows);
  out.kernel = svg::numbersOf(e.attributeOrEmpty("kernelMatrix"));
  if (out.kernel.size() != static_cast<size_t>(out.columns * out.rows)) return;
  double sum = 0;
  for (const double v : out.kernel) sum += v;
  const double divisor = numberOf(e, "divisor", 0);
  const double by = divisor != 0 ? divisor : sum != 0 ? sum : 1;
  for (double& v : out.kernel) v /= by;
  std::reverse(out.kernel.begin(), out.kernel.end());
  out.targetX = static_cast<int>(numberOf(e, "targetX", out.columns / 2));
  out.targetY = static_cast<int>(numberOf(e, "targetY", out.rows / 2));
  if (out.targetX < 0 || out.targetX >= out.columns || out.targetY < 0 || out.targetY >= out.rows) return;
  out.bias = numberOf(e, "bias", 0);
  out.isOther = e.attributeOrEmpty("preserveAlpha") == "true";
  const std::string& edge = e.attributeOrEmpty("edgeMode");
  out.edge = edge == "wrap" ? SvgEffect::Edge::Wrap : edge == "none" ? SvgEffect::Edge::None : SvgEffect::Edge::Duplicate;
  out.kind = Kind::Convolution;
}

SvgEffect readEffect(const Element& e, const ComputedStyle& style, const Names& names) {
  SvgEffect out;
  const std::string_view name = e.name().str();
  const auto flood = [&] {
    const Term& t = termsOf(style, Prop::FloodColor)[0];
    gfx::Color c = t.is(Term::Kind::Color) ? t.color : style.color;
    c.a = static_cast<uint8_t>(std::lround(c.a * std::clamp(termsOf(style, Prop::FloodOpacity)[0].number, 0.0, 1.0)));
    return c;
  };
  const auto both = [&] { out.inputs = {names.of(e, "in"), names.of(e, "in2")}; };
  if (name != "feFlood" && name != "feTurbulence" && name != "feMerge" && name != "feImage") out.inputs = {names.of(e, "in")};
  if (name == "feGaussianBlur") {
    out.kind = Kind::Blur;
    std::tie(out.byX, out.byY) = pairOf(e, "stdDeviation", 0);
    if (out.byX < 0 || out.byY < 0) out.byX = out.byY = 0;
  } else if (name == "feOffset") {
    out.kind = Kind::Offset;
    out.byX = numberOf(e, "dx", 0);
    out.byY = numberOf(e, "dy", 0);
  } else if (name == "feFlood") {
    out.kind = Kind::Flood;
    out.color = flood();
  } else if (name == "feMerge") {
    out.kind = Kind::Merge;
    for (const Element* n = e.firstElementChild(); n && out.inputs.size() < kMaxEffects; n = n->nextElement()) {
      if (n->ns() == dom::Namespace::Svg && n->name() == "feMergeNode") out.inputs.push_back(names.of(*n, "in"));
    }
  } else if (name == "feComposite") {
    both();
    out.kind = Kind::Composite;
    const std::string& how = e.attributeOrEmpty("operator");
    if (how == "arithmetic") {
      out.kind = Kind::Arithmetic;
      out.factors = {numberOf(e, "k1", 0), numberOf(e, "k2", 0), numberOf(e, "k3", 0), numberOf(e, "k4", 0)};
    }
    out.how = how == "in"        ? gfx::Composite::SourceIn
              : how == "out"     ? gfx::Composite::SourceOut
              : how == "atop"    ? gfx::Composite::SourceAtop
              : how == "xor"     ? gfx::Composite::Xor
              : how == "lighter" ? gfx::Composite::Lighter
                                 : gfx::Composite::SourceOver;
  } else if (name == "feBlend") {
    both();
    out.kind = Kind::Composite;
    const gfx::BlendMode mode = blendModeOf(Term::word(e.attributeOrEmpty("mode")));
    if (mode != gfx::BlendMode::Normal && mode != gfx::BlendMode::PlusLighter) {
      out.how = static_cast<gfx::Composite>(static_cast<int>(gfx::Composite::Multiply) + static_cast<int>(mode) - 1);
    }
  } else if (name == "feColorMatrix") {
    out.kind = Kind::Matrix;
    readMatrix(e, out);
  } else if (name == "feComponentTransfer") {
    out.kind = Kind::Transfer;
    auto tables = std::make_shared<std::array<std::array<uint8_t, 256>, 4>>();
    static constexpr std::string_view kChannels[] = {"feFuncR", "feFuncG", "feFuncB", "feFuncA"};
    for (size_t i = 0; i < 4; ++i) {
      const Element* found = nullptr;
      for (const Element* f = e.firstElementChild(); f; f = f->nextElement()) {
        if (f->ns() == dom::Namespace::Svg && f->name() == kChannels[i]) found = f;  // the last one counts
      }
      (*tables)[i] = tableOf(found);
    }
    out.tables = std::move(tables);
  } else if (name == "feDropShadow") {
    out.kind = Kind::Shadow;
    out.byX = numberOf(e, "dx", 2);
    out.byY = numberOf(e, "dy", 2);
    out.sigma = std::max(0.0, pairOf(e, "stdDeviation", 2).first);
    out.color = flood();
  } else if (name == "feMorphology") {
    std::tie(out.byX, out.byY) = pairOf(e, "radius", 0);
    out.isOther = e.attributeOrEmpty("operator") == "dilate";
    out.kind = Kind::Morphology;
  } else if (name == "feTurbulence") {
    out.kind = Kind::Turbulence;
    std::tie(out.byX, out.byY) = pairOf(e, "baseFrequency", 0);
    if (out.byX < 0 || out.byY < 0) out.byX = out.byY = 0;
    out.octaves = static_cast<int>(std::clamp(numberOf(e, "numOctaves", 1), 0.0, static_cast<double>(kMaxOctaves)));
    out.seed = static_cast<int>(numberOf(e, "seed", 0));
    out.isOther = e.attributeOrEmpty("type") == "fractalNoise";
    out.isStitched = e.attributeOrEmpty("stitchTiles") == "stitch";
  } else if (name == "feTile") {
    out.kind = Kind::Tile;
  } else if (name == "feDisplacementMap") {
    both();
    out.kind = Kind::Displacement;
    out.factors[0] = numberOf(e, "scale", 0);
    const auto channel = [&](std::string_view attribute) {
      const std::string& v = e.attributeOrEmpty(attribute);
      return static_cast<uint8_t>(v == "R" ? 0 : v == "G" ? 1 : v == "B" ? 2 : 3);
    };
    out.channels = {channel("xChannelSelector"), channel("yChannelSelector")};
  } else if (name == "feConvolveMatrix") {
    readConvolution(e, out);
  }
  out.isLinear = !isWord(style, Prop::ColorInterpolationFilters, "srgb") && !isWord(style, Prop::ColorInterpolationFilters, "sRGB");
  return out;
}

Fingerprint fingerprintOf(const SvgFilter& f) {
  svg::Hasher h;
  h.add(uint64_t{f.isOfBox} | uint64_t{f.hasLengthsOfBox} << 1 | uint64_t{0x800});
  h.add(f.area);
  const auto number = [&](double v) { h.add(v); };
  for (const SvgEffect& e : f.effects) {
    h.add(uint64_t{static_cast<uint8_t>(e.kind)} | uint64_t{e.isLinear} << 8 | uint64_t{e.isOther} << 9 | uint64_t{e.isStitched} << 10 |
          uint64_t{static_cast<uint8_t>(e.how)} << 16 | uint64_t{static_cast<uint8_t>(e.edge)} << 24 | uint64_t{e.channels[0]} << 32 | uint64_t{e.channels[1]} << 36 |
          uint64_t{e.x.has_value()} << 40 | uint64_t{e.y.has_value()} << 41 | uint64_t{e.width.has_value()} << 42 | uint64_t{e.height.has_value()} << 43);
    h.add(uint64_t{e.color.r} | uint64_t{e.color.g} << 8 | uint64_t{e.color.b} << 16 | uint64_t{e.color.a} << 24);
    for (const int i : e.inputs) number(i);
    for (const auto& v : {e.x, e.y, e.width, e.height}) number(static_cast<double>(v.value_or(0)));
    for (const double v : {e.byX, e.byY, e.sigma, e.bias}) number(v);
    for (const double v : e.factors) number(v);
    for (const float v : e.matrix) number(static_cast<double>(v));
    for (const int v : {e.octaves, e.seed, e.columns, e.rows, e.targetX, e.targetY}) number(v);
    for (const double v : e.kernel) number(v);
    if (!e.tables) continue;
    for (const auto& table : *e.tables) {
      for (const uint8_t v : table) h.add(uint64_t{v});
    }
  }
  return h.value();
}

// ---- Colours ----

using Table = std::array<uint8_t, 256>;
const Table& toLinear() {
  static const Table table = [] {
    Table t;
    for (size_t i = 0; i < 256; ++i) {
      const double c = static_cast<double>(i) / 255;
      t[i] = static_cast<uint8_t>(std::lround(255 * (c <= 0.04045 ? c / 12.92 : std::pow((c + 0.055) / 1.055, 2.4))));
    }
    return t;
  }();
  return table;
}
const Table& fromLinear() {
  static const Table table = [] {
    Table t;
    for (size_t i = 0; i < 256; ++i) {
      const double c = static_cast<double>(i) / 255;
      t[i] = static_cast<uint8_t>(std::lround(255 * (c <= 0.0031308 ? c * 12.92 : 1.055 * std::pow(c, 1 / 2.4) - 0.055)));
    }
    return t;
  }();
  return table;
}

void look(Bitmap& b, const Table& table) {
  for (Pixel& p : b.pixels()) {
    if (p.a == 0) continue;
    const gfx::Color c = gfx::straight(p);
    p = gfx::premultiplied({table[c.r], table[c.g], table[c.b], c.a});
  }
}

gfx::Color inSpace(gfx::Color c, bool isLinear) {
  const Table& t = toLinear();
  return isLinear ? gfx::Color{t[c.r], t[c.g], t[c.b], c.a} : c;
}

uint8_t byteOf(double v) { return static_cast<uint8_t>(std::lround(std::clamp(v, 0.0, 255.0))); }

// ---- Noise ----

// As the specification has it, to the last bit.
class Noise {
 public:
  explicit Noise(int seed) {
    long s = seed <= 0 ? -(static_cast<long>(seed) % (kM - 1)) + 1 : std::min<long>(seed, kM - 1);
    const auto random = [&] {
      s = kA * (s % kQ) - kR * (s / kQ);
      if (s <= 0) s += kM;
      return s;
    };
    for (auto& channel : gradient_) {
      for (int i = 0; i < kSize; ++i) {
        lattice_[static_cast<size_t>(i)] = i;
        auto& g = channel[static_cast<size_t>(i)];
        for (double& v : g) v = static_cast<double>((random() % (kSize + kSize)) - kSize) / kSize;
        const double length = std::hypot(g[0], g[1]);
        if (length > 0) g = {g[0] / length, g[1] / length};
      }
    }
    for (int i = kSize - 1; i > 0; --i) std::swap(lattice_[static_cast<size_t>(i)], lattice_[static_cast<size_t>(random() % kSize)]);
    for (size_t i = 0; i < kSize + 2; ++i) {
      lattice_[kSize + i] = lattice_[i];
      for (auto& channel : gradient_) channel[kSize + i] = channel[i];
    }
  }

  struct Stitch {
    int width = 0, height = 0, wrapX = 0, wrapY = 0;
  };

  double at(size_t channel, double x, double y, const Stitch* stitch) const {
    const auto split = [](double v, int& b0, int& b1, double& r0) {
      const double t = v + 4096;
      b0 = static_cast<int>(t);
      b1 = b0 + 1;
      r0 = t - static_cast<double>(b0);
    };
    int bx0, bx1, by0, by1;
    double rx0, ry0;
    split(x, bx0, bx1, rx0);
    split(y, by0, by1, ry0);
    if (stitch) {
      if (bx0 >= stitch->wrapX) bx0 -= stitch->width;
      if (bx1 >= stitch->wrapX) bx1 -= stitch->width;
      if (by0 >= stitch->wrapY) by0 -= stitch->height;
      if (by1 >= stitch->wrapY) by1 -= stitch->height;
    }
    const auto low = [](int v) { return static_cast<size_t>(v & (kSize - 1)); };
    const auto i = static_cast<size_t>(lattice_[low(bx0)]), j = static_cast<size_t>(lattice_[low(bx1)]);
    const auto value = [&](size_t from, int by, double rx, double ry) {
      const auto& q = gradient_[channel][static_cast<size_t>(lattice_[from + low(by)])];
      return rx * q[0] + ry * q[1];
    };
    const auto curve = [](double t) { return t * t * (3 - 2 * t); };
    const double sx = curve(rx0), sy = curve(ry0);
    const double a = std::lerp(value(i, by0, rx0, ry0), value(j, by0, rx0 - 1, ry0), sx);
    const double b = std::lerp(value(i, by1, rx0, ry0 - 1), value(j, by1, rx0 - 1, ry0 - 1), sx);
    return std::lerp(a, b, sy);
  }

 private:
  static constexpr int kSize = 256;
  static constexpr long kM = 2147483647, kA = 16807, kQ = 127773, kR = 2836;
  std::array<int, 2 * kSize + 2> lattice_ = {};
  std::array<std::array<std::array<double, 2>, 2 * kSize + 2>, 4> gradient_ = {};
};

// ---- Applying ----

class Steps {
 public:
  Steps(const SvgFilter& filter, const Rect& box, const Affine& to, Bitmap& on)
      : f_(filter), box_(box), to_(to), w_(on.width()), h_(on.height()), area_(filter.areaFor(box)), whole_(pixelsOf(area_)) {
    cut(on, whole_);
    source_.pixels = std::make_shared<Bitmap>(on);
    source_.area = whole_;
  }

  Bitmap run() {
    std::vector<size_t> lastUse(f_.effects.size(), 0);
    for (size_t i = 0; i < f_.effects.size(); ++i) {
      for (const int from : f_.effects[i].inputs) {
        if (from >= 0) lastUse[static_cast<size_t>(from)] = i;
      }
    }
    results_.resize(f_.effects.size());
    for (size_t i = 0; i < f_.effects.size(); ++i) {
      const SvgEffect& e = f_.effects[i];
      Result out;
      out.isLinear = e.isLinear;
      out.area = regionOf(e);
      Bitmap b(w_, h_);
      step(e, b, out);
      cut(b, out.area);
      out.pixels = std::make_shared<Bitmap>(std::move(b));
      results_[i] = std::move(out);
      // They can be large.
      for (size_t k = 0; k < i; ++k) {
        if (lastUse[k] <= i) results_[k].pixels = nullptr;
      }
    }
    if (results_.empty()) return Bitmap(w_, h_);
    return *in(static_cast<int>(results_.size()) - 1, false);
  }

 private:
  struct Result {
    std::shared_ptr<const Bitmap> pixels;
    bool isLinear = false;
    IntRect area;
  };

  static IntRect bounded(const Rect& d) {
    static constexpr float kFar = 1 << 20;
    const Rect r = d.intersected({-kFar, -kFar, 2 * kFar, 2 * kFar});
    const int x = static_cast<int>(std::lround(r.x)), y = static_cast<int>(std::lround(r.y));
    return {x, y, static_cast<int>(std::lround(r.right())) - x, static_cast<int>(std::lround(r.bottom())) - y};
  }
  IntRect pixelsOf(const Rect& r) const { return bounded(svg::mapped(r, to_)); }

  double lengthX(double v) const { return f_.hasLengthsOfBox ? v * static_cast<double>(box_.w) : v; }
  double lengthY(double v) const { return f_.hasLengthsOfBox ? v * static_cast<double>(box_.h) : v; }
  double scaleX() const { return std::hypot(to_.a, to_.b); }
  double scaleY() const { return std::hypot(to_.c, to_.d); }
  gfx::Point moved(double x, double y) const {
    x = lengthX(x);
    y = lengthY(y);
    return {to_.a * x + to_.c * y, to_.b * x + to_.d * y};
  }

  IntRect regionOf(const SvgEffect& e) const {
    if (!e.x && !e.y && !e.width && !e.height) return whole_;
    Rect r = area_;
    const auto place = [&](const std::optional<float>& v, float origin, float size, float otherwise) {
      return !v ? otherwise : f_.hasLengthsOfBox ? origin + *v * size : *v;
    };
    r.x = place(e.x, box_.x, box_.w, area_.x);
    r.y = place(e.y, box_.y, box_.h, area_.y);
    r.w = place(e.width, 0, box_.w, area_.w);
    r.h = place(e.height, 0, box_.h, area_.h);
    return pixelsOf(r).intersected(whole_);
  }

  static void cut(Bitmap& b, const IntRect& to) {
    for (int y = 0; y < b.height(); ++y) {
      Pixel* const row = b.row(y);
      const bool isOutside = y < to.y || y >= to.bottom() || to.empty();
      const int left = isOutside ? b.width() : std::clamp(to.x, 0, b.width()), right = isOutside ? b.width() : std::clamp(to.right(), left, b.width());
      std::fill(row, row + left, Pixel{});
      std::fill(row + right, row + b.width(), Pixel{});
    }
  }

  // What an earlier step has made, with the colours as this one wants them.
  std::shared_ptr<const Bitmap> in(int from, bool isLinear) const {
    if (from == SvgEffect::kEmpty) return std::make_shared<Bitmap>(w_, h_);
    if (from == SvgEffect::kSourceAlpha) {
      auto out = std::make_shared<Bitmap>(*source_.pixels);
      for (Pixel& p : out->pixels()) p = {0, 0, 0, p.a};
      return out;
    }
    const Result& r = from < 0 ? source_ : results_[static_cast<size_t>(from)];
    if (!r.pixels) return std::make_shared<Bitmap>(w_, h_);
    if (r.isLinear == isLinear) return r.pixels;
    auto out = std::make_shared<Bitmap>(*r.pixels);
    look(*out, isLinear ? toLinear() : fromLinear());
    return out;
  }
  IntRect areaOf(int from) const { return from < 0 ? whole_ : results_[static_cast<size_t>(from)].area; }

  void step(const SvgEffect& e, Bitmap& b, Result& out) const {
    const auto input = [&](size_t i) { return in(i < e.inputs.size() ? e.inputs[i] : SvgEffect::kEmpty, e.isLinear); };
    switch (e.kind) {
      case Kind::Nothing: return;
      case Kind::Blur:
        b = *input(0);
        gfx::blur(b, lengthX(e.byX) * scaleX(), lengthY(e.byY) * scaleY());
        return;
      case Kind::Offset: {
        const gfx::Point by = moved(e.byX, e.byY);
        const auto whole = [](double v) { return static_cast<int>(std::lround(std::clamp(v, -1e6, 1e6))); };
        gfx::drawBitmap(b, *input(0), whole(by.x), whole(by.y), 1);
        return;
      }
      case Kind::Flood:
        out.isLinear = false;
        std::fill(b.pixels().begin(), b.pixels().end(), gfx::premultiplied(e.color));
        return;
      case Kind::Merge:
        for (size_t i = 0; i < e.inputs.size(); ++i) gfx::drawBitmap(b, *input(i), 0, 0, 1);
        return;
      case Kind::Composite:
        b = *input(1);
        gfx::drawBitmap(b, *input(0), 0, 0, 1, {.how = e.how});
        return;
      case Kind::Arithmetic: return arithmetic(e, b, *input(0), *input(1));
      case Kind::Matrix: {
        b = *input(0);
        gfx::Filter f;
        f.matrix = e.matrix;
        gfx::apply(b, {f});
        return;
      }
      case Kind::Transfer:
        b = *input(0);
        for (Pixel& p : b.pixels()) {
          const gfx::Color c = gfx::straight(p);
          const auto& t = *e.tables;
          p = gfx::premultiplied({t[0][c.r], t[1][c.g], t[2][c.b], t[3][c.a]});
        }
        return;
      case Kind::Shadow: {
        b = *input(0);
        const gfx::Point by = moved(e.byX, e.byY);
        gfx::Filter f;
        f.kind = gfx::Filter::Kind::DropShadow;
        f.dx = static_cast<float>(by.x);
        f.dy = static_cast<float>(by.y);
        f.sigma = static_cast<float>(lengthX(e.sigma) * scaleX());
        f.color = inSpace(e.color, e.isLinear);
        gfx::apply(b, {f});
        return;
      }
      case Kind::Morphology: return morphology(e, b, *input(0));
      case Kind::Turbulence: return turbulence(e, b);
      case Kind::Tile: {
        const auto from = input(0);
        const IntRect area = e.inputs.empty() ? IntRect{} : areaOf(e.inputs[0]);
        if (area.empty()) return;
        const auto within = [](int v, int start, int size) { return start + ((v - start) % size + size) % size; };
        for (int y = 0; y < h_; ++y) {
          const int fromY = within(y, area.y, area.h);
          if (fromY < 0 || fromY >= h_) continue;
          for (int x = 0; x < w_; ++x) {
            const int fromX = within(x, area.x, area.w);
            if (fromX >= 0 && fromX < w_) b.row(y)[x] = from->row(fromY)[fromX];
          }
        }
        return;
      }
      case Kind::Displacement: {
        const auto from = input(0), map = input(1);
        const double scale = e.factors[0];
        for (int y = 0; y < h_; ++y) {
          for (int x = 0; x < w_; ++x) {
            const gfx::Color c = gfx::straight(map->row(y)[x]);
            const uint8_t v[4] = {c.r, c.g, c.b, c.a};
            const gfx::Point by = moved(scale * (v[e.channels[0]] / 255.0 - 0.5), scale * (v[e.channels[1]] / 255.0 - 0.5));
            const double atX = std::floor(x + 0.5 + by.x), atY = std::floor(y + 0.5 + by.y);
            if (atX >= 0 && atY >= 0 && atX < w_ && atY < h_) b.row(y)[x] = from->row(static_cast<int>(atY))[static_cast<int>(atX)];
          }
        }
        return;
      }
      case Kind::Convolution: return convolution(e, b, *input(0), out.area);
    }
  }

  static void arithmetic(const SvgEffect& e, Bitmap& b, const Bitmap& one, const Bitmap& two) {
    const auto [k1, k2, k3, k4] = e.factors;
    const auto pixels = b.pixels();
    for (size_t i = 0; i < pixels.size(); ++i) {
      const Pixel &p = one.pixels()[i], &q = two.pixels()[i];
      const auto mix = [&](uint8_t v, uint8_t w) { return byteOf(k1 * v * w / 255 + k2 * v + k3 * w + k4 * 255); };
      const uint8_t a = mix(p.a, q.a);
      pixels[i] = {std::min(a, mix(p.r, q.r)), std::min(a, mix(p.g, q.g)), std::min(a, mix(p.b, q.b)), a};
    }
  }

  void morphology(const SvgEffect& e, Bitmap& b, const Bitmap& from) const {
    const auto radius = [](double v) { return static_cast<int>(std::clamp(std::round(v), 0.0, static_cast<double>(kMaxRadius))); };
    const int rx = radius(lengthX(e.byX) * scaleX()), ry = radius(lengthY(e.byY) * scaleY());
    if (e.byX < 0 || e.byY < 0 || (e.byX == 0 && e.byY == 0)) return;
    const auto pick = [&](Pixel p, Pixel q) {
      const auto one = [&](uint8_t v, uint8_t w) { return e.isOther ? std::max(v, w) : std::min(v, w); };
      return Pixel{one(p.r, q.r), one(p.g, q.g), one(p.b, q.b), one(p.a, q.a)};
    };
    // The best of each window, from what is best up to and from the nearest multiple of its size.
    const auto along = [&](int length, int reach, auto get, auto set) {
      const int size = 2 * reach + 1;
      std::vector<Pixel> padded(static_cast<size_t>(length + 2 * reach)), before(padded.size()), after(padded.size());
      for (int i = 0; i < length; ++i) padded[static_cast<size_t>(i + reach)] = get(i);
      const int n = static_cast<int>(padded.size());
      for (int i = 0; i < n; ++i) before[static_cast<size_t>(i)] = i % size == 0 ? padded[static_cast<size_t>(i)] : pick(before[static_cast<size_t>(i - 1)], padded[static_cast<size_t>(i)]);
      for (int i = n; i-- > 0;) after[static_cast<size_t>(i)] = i == n - 1 || (i + 1) % size == 0 ? padded[static_cast<size_t>(i)] : pick(after[static_cast<size_t>(i + 1)], padded[static_cast<size_t>(i)]);
      for (int i = 0; i < length; ++i) set(i, pick(after[static_cast<size_t>(i)], before[static_cast<size_t>(i + 2 * reach)]));
    };
    for (int y = 0; y < h_; ++y) along(w_, rx, [&](int x) { return from.row(y)[x]; }, [&](int x, Pixel p) { b.row(y)[x] = p; });
    for (int x = 0; x < w_; ++x) along(h_, ry, [&](int y) { return b.row(y)[x]; }, [&](int y, Pixel p) { b.row(y)[x] = p; });
  }

  void turbulence(const SvgEffect& e, Bitmap& b) const {
    const auto back = to_.inverse();
    if (!back) return;
    const Noise noise(e.seed);
    double fx = e.byX, fy = e.byY;
    Noise::Stitch first;
    if (e.isStitched) {
      // So that a whole number of waves fits.
      const auto fitted = [](double f, double size) {
        if (f == 0 || !(size > 0)) return f;
        const double low = std::floor(size * f) / size, high = std::ceil(size * f) / size;
        return low > 0 && f / low < high / f ? low : high;
      };
      fx = fitted(fx, static_cast<double>(area_.w));
      fy = fitted(fy, static_cast<double>(area_.h));
      const auto part = [](double v) { return static_cast<int>(std::clamp(v, -1e6, 1e6)); };
      first.width = part(static_cast<double>(area_.w) * fx + 0.5);
      first.height = part(static_cast<double>(area_.h) * fy + 0.5);
      first.wrapX = part(static_cast<double>(area_.x) * fx + 4096 + first.width);
      first.wrapY = part(static_cast<double>(area_.y) * fy + 4096 + first.height);
    }
    const IntRect to = regionOf(e).intersected(b.area());
    for (int y = to.y; y < to.bottom(); ++y) {
      for (int x = to.x; x < to.right(); ++x) {
        const gfx::Point p = back->map({x + 0.5, y + 0.5});
        double v[4];
        for (size_t channel = 0; channel < 4; ++channel) {
          double sum = 0, ratio = 1, atX = p.x * fx, atY = p.y * fy;
          Noise::Stitch stitch = first;
          for (int octave = 0; octave < e.octaves; ++octave) {
            // Far away there is nothing.
            if (!(std::abs(atX) < 1e8) || !(std::abs(atY) < 1e8)) break;
            const double n = noise.at(channel, atX, atY, e.isStitched ? &stitch : nullptr);
            sum += (e.isOther ? n : std::abs(n)) / ratio;
            atX *= 2;
            atY *= 2;
            ratio *= 2;
            stitch.width *= 2;
            stitch.height *= 2;
            stitch.wrapX = 2 * stitch.wrapX - 4096;
            stitch.wrapY = 2 * stitch.wrapY - 4096;
          }
          v[channel] = 255 * (e.isOther ? (sum + 1) / 2 : sum);
        }
        b.row(y)[x] = gfx::premultiplied({byteOf(v[0]), byteOf(v[1]), byteOf(v[2]), byteOf(v[3])});
      }
    }
  }

  void convolution(const SvgEffect& e, Bitmap& b, const Bitmap& from, const IntRect& region) const {
    const IntRect area = region.intersected(b.area());
    if (area.empty()) return;
    const auto place = [&](int v, int start, int size) {
      if (v >= start && v < start + size) return v;
      if (e.edge == SvgEffect::Edge::None) return -1;
      return e.edge == SvgEffect::Edge::Wrap ? start + ((v - start) % size + size) % size : std::clamp(v, start, start + size - 1);
    };
    for (int y = area.y; y < area.bottom(); ++y) {
      for (int x = area.x; x < area.right(); ++x) {
        double sum[4] = {};
        for (int j = 0; j < e.rows; ++j) {
          const int fromY = place(y + j - e.targetY, area.y, area.h);
          if (fromY < 0) continue;
          for (int i = 0; i < e.columns; ++i) {
            const int fromX = place(x + i - e.targetX, area.x, area.w);
            if (fromX < 0) continue;
            const double k = e.kernel[static_cast<size_t>(j * e.columns + i)];
            const Pixel p = from.row(fromY)[fromX];
            const gfx::Color c = e.isOther ? gfx::straight(p) : gfx::Color{p.r, p.g, p.b, p.a};
            sum[0] += k * c.r;
            sum[1] += k * c.g;
            sum[2] += k * c.b;
            sum[3] += k * c.a;
          }
        }
        const uint8_t before = from.row(y)[x].a;
        if (e.isOther) {
          const auto v = [&](size_t i) { return byteOf(sum[i] + e.bias * 255); };
          b.row(y)[x] = gfx::premultiplied({v(0), v(1), v(2), before});
        } else {
          const uint8_t a = byteOf(sum[3] + e.bias * before);
          const auto v = [&](size_t i) { return std::min(a, byteOf(sum[i] + e.bias * before)); };
          b.row(y)[x] = {v(0), v(1), v(2), a};
        }
      }
    }
  }

  const SvgFilter& f_;
  const Rect box_;
  const Affine to_;
  const int w_, h_;
  const Rect area_;      // in the coordinates of what is drawn
  const IntRect whole_;  // the same in pixels
  Result source_;
  std::vector<Result> results_;
};

}  // namespace

Rect SvgFilter::areaFor(const Rect& box) const {
  return isOfBox ? Rect{box.x + area.x * box.w, box.y + area.y * box.h, area.w * box.w, area.h * box.h} : area;
}

std::shared_ptr<const SvgFilter> readFilter(const Element& e, const Room& room, const std::function<std::shared_ptr<const ComputedStyle>(const Element&)>& styleOf) {
  auto out = std::make_shared<SvgFilter>();
  out->isOfBox = e.attributeOrEmpty("filterUnits") != "userSpaceOnUse";
  out->hasLengthsOfBox = e.attributeOrEmpty("primitiveUnits") == "objectBoundingBox";
  const auto own = styleOf(e);
  const auto length = [&](const Element& of, const ComputedStyle& style, std::string_view name, Along along, bool isPart) -> std::optional<float> {
    const std::string* const v = of.attribute(name);
    if (!v) return std::nullopt;
    Room here = room;
    here.style = &style;
    if (isPart) here.width = here.height = 1;
    const auto got = svg::parseLength(*v, here, svg::basisOf(here, along));
    return got ? std::optional(static_cast<float>(std::clamp(*got, -1e6, 1e6))) : std::nullopt;
  };
  const Room parts = [&] {
    Room r = room;
    if (out->isOfBox) r.width = r.height = 1;
    return r;
  }();
  const auto side = [&](std::string_view name, Along along, float part) {
    return length(e, *own, name, along, out->isOfBox).value_or(part * static_cast<float>(svg::basisOf(parts, along)));
  };
  out->area = {side("x", Along::X, -0.1f), side("y", Along::Y, -0.1f), side("width", Along::X, 1.2f), side("height", Along::Y, 1.2f)};
  Names names;
  for (const Element* step = e.firstElementChild(); step && out->effects.size() < kMaxEffects; step = step->nextElement()) {
    if (step->ns() != dom::Namespace::Svg || !step->name().str().starts_with("fe")) continue;
    const auto style = styleOf(*step);
    SvgEffect effect = readEffect(*step, *style, names);
    effect.x = length(*step, *style, "x", Along::X, out->hasLengthsOfBox);
    effect.y = length(*step, *style, "y", Along::Y, out->hasLengthsOfBox);
    effect.width = length(*step, *style, "width", Along::X, out->hasLengthsOfBox);
    effect.height = length(*step, *style, "height", Along::Y, out->hasLengthsOfBox);
    names.last = static_cast<int>(out->effects.size());
    if (const std::string* const result = step->attribute("result")) names.known[*result] = names.last;
    out->effects.push_back(std::move(effect));
  }
  out->fingerprint = fingerprintOf(*out);
  return out;
}

void apply(Bitmap& on, const SvgFilter& filter, const Rect& box, const Affine& to) { on = Steps(filter, box, to, on).run(); }

std::vector<gfx::Filter> filtersLike(const SvgFilter& filter, const Rect& box) {
  std::vector<gfx::Filter> out;
  const double w = filter.hasLengthsOfBox ? static_cast<double>(box.w) : 1, h = filter.hasLengthsOfBox ? static_cast<double>(box.h) : 1;
  for (size_t i = 0; i < filter.effects.size() && out.size() < 16; ++i) {
    const SvgEffect& e = filter.effects[i];
    const int before = i == 0 ? SvgEffect::kSource : static_cast<int>(i) - 1;
    if (e.inputs != std::vector<int>{before}) return {};
    gfx::Filter f;
    if (e.kind == Kind::Matrix) {
      f.matrix = e.matrix;
    } else if (e.kind == Kind::Blur) {
      f.kind = gfx::Filter::Kind::Blur;
      f.sigma = static_cast<float>(std::min(2000.0, (e.byX * w + e.byY * h) / 2));
    } else if (e.kind == Kind::Shadow) {
      f.kind = gfx::Filter::Kind::DropShadow;
      f.sigma = static_cast<float>(std::min(2000.0, e.sigma * w));
      f.dx = static_cast<float>(e.byX * w);
      f.dy = static_cast<float>(e.byY * h);
      f.color = e.color;
    } else {
      return {};
    }
    out.push_back(f);
  }
  return out;
}

}  // namespace twb::layout
