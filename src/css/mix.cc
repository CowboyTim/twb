#include "css/mix.h"

#include <algorithm>
#include <cmath>
#include <numbers>
#include <numeric>

#include "css/fields.h"
#include "css/grid_values.h"
#include "css/matrix.h"
#include "css/terms.h"

namespace twb::css {
namespace {

using Kind = Term::Kind;

// So that 0.3 of 255 does not end up just below the half.
constexpr double kSlack = 1e-4;

// How much of each value goes in. Both entirely, if one is added to the other.
struct Weights {
  double from = 0, to = 1;
  bool isSum() const { return from == 1 && to == 1; }
  double of(double a, double b) const { return a * from + b * to; }
  // Where 1 is what changes nothing.
  double ofFactors(double a, double b) const { return isSum() ? a + b - 1 : of(a, b); }
  float of(float a, float b) const { return finite(of(static_cast<double>(a), static_cast<double>(b))); }
};

gfx::Color mixColors(gfx::Color a, gfx::Color b, Weights w) {
  // Weighted by how opaque they are, or else transparent black would darken what is near it.
  const double alpha = std::clamp(w.of(static_cast<double>(a.a), static_cast<double>(b.a)), 0.0, 255.0);
  if (alpha <= 0) return {0, 0, 0, 0};
  const auto channel = [&](uint8_t x, uint8_t y) {
    const double v = w.of(static_cast<double>(x) * a.a, static_cast<double>(y) * b.a) / alpha;
    return static_cast<uint8_t>(std::floor(0.5 + kSlack + std::clamp(v, 0.0, 254.9)));
  };
  return {channel(a.r, b.r), channel(a.g, b.g), channel(a.b, b.b), static_cast<uint8_t>(std::lround(alpha))};
}

// ---- Terms ----

struct TermMixer {
  Weights w;
  gfx::Color fromColor, toColor;  // currentcolor

  using Result = std::optional<Terms>;

  static bool isColor(const Term& t) { return t.is(Kind::Color) || t.is(Kind::CurrentColor); }

  std::optional<Term> one(const Term& a, const Term& b) const {
    if (isColor(a) && isColor(b)) {
      if (a.is(Kind::CurrentColor) && b.is(Kind::CurrentColor)) return a;
      Term c = Term::numeric(Kind::Color, 0);
      const gfx::Color ca = a.is(Kind::Color) ? a.color : fromColor, cb = b.is(Kind::Color) ? b.color : toColor;
      const ColorData* da = a.is(Kind::Color) ? a.colorData.get() : nullptr;
      const ColorData* db = b.is(Kind::Color) ? b.colorData.get() : nullptr;
      if (const auto mixed = mixInOklab(ca, da, cb, db, w.from, w.to)) {
        c.colorData = std::make_shared<const ColorData>(*mixed);
        c.color = toRgba(*mixed);
      } else {
        c.color = mixColors(ca, cb, w);
      }
      return c;
    }
    if (a.kind != b.kind) return std::nullopt;
    switch (a.kind) {
      case Kind::Number:
      case Kind::Angle:
      case Kind::Time:
      case Kind::Resolution: return Term::numeric(a.kind, w.of(a.number, b.number), a.unit);
      case Kind::Length: {
        Term l = Term::length(w.of(a.number, b.number), w.of(a.percent, b.percent));
        if (l.number == 0 && l.percent == 0 && (a.text == "%" || b.text == "%" || a.percent != 0 || b.percent != 0)) l.text = "%";
        return l;
      }
      case Kind::Position:
      case Kind::Function: {
        if (a.text != b.text || a.text.ends_with("gradient") || a.text == "image-set") return std::nullopt;
        auto parts = all(a.parts, b.parts);
        if (!parts) return std::nullopt;
        Term out = a;
        out.parts = std::move(*parts);
        return out;
      }
      default: return a == b ? std::optional(a) : std::nullopt;
    }
  }

  Result all(std::span<const Term> a, std::span<const Term> b) const {
    if (a.size() != b.size()) return std::nullopt;
    Terms out;
    out.reserve(a.size());
    for (size_t i = 0; i < a.size(); ++i) {
      auto t = one(a[i], b[i]);
      if (!t) return std::nullopt;
      out.push_back(std::move(*t));
    }
    return out;
  }

  // Layer by layer. The shorter list starts over.
  template <typename Expand>
  Result repeated(const Terms& a, const Terms& b, Expand expand) const {
    const auto from = layersOf(a), to = layersOf(b);
    const size_t n = std::lcm(from.size(), to.size());
    constexpr size_t kMax = 1000;
    if (n > kMax) return std::nullopt;
    Terms out;
    for (size_t i = 0; i < n; ++i) {
      const Terms x = expand(from[i % from.size()]), y = expand(to[i % to.size()]);
      auto layer = all(x, y);
      if (!layer) return std::nullopt;
      if (i > 0) out.push_back(Term::comma());
      std::move(layer->begin(), layer->end(), std::back_inserter(out));
    }
    return out;
  }

  // ---- Shadows ----

  Result shadows(const Terms& a, const Terms& b) const {
    const auto list = [](const Terms& t) {
      auto l = layersOf(t);
      if (t[0].isWord("none")) l.clear();
      return l;
    };
    const auto from = list(a), to = list(b);
    Terms out;
    for (size_t i = 0; i < std::max(from.size(), to.size()); ++i) {
      const auto nothing = [](std::span<const Term> like) {
        Terms t(like.begin(), like.end());
        for (Term& x : t) {
          if (isColor(x)) {
            x = Term::numeric(Kind::Color, 0);
            x.color = {0, 0, 0, 0};
          } else if (x.is(Kind::Length)) {
            x = Term::length(0);
          }
        }
        return t;
      };
      const Terms x = i < from.size() ? Terms(from[i].begin(), from[i].end()) : nothing(to[i]);
      const Terms y = i < to.size() ? Terms(to[i].begin(), to[i].end()) : nothing(from[i]);
      auto s = all(x, y);
      if (!s) return std::nullopt;
      if (s->size() > 3 && (*s)[3].is(Kind::Length)) (*s)[3].number = std::max(0.0, (*s)[3].number);  // the blur
      if (i > 0) out.push_back(Term::comma());
      std::move(s->begin(), s->end(), std::back_inserter(out));
    }
    if (out.empty()) out.push_back(Term::word("none"));
    return out;
  }

  // ---- Filters ----

  static bool isFactor(const std::string& filter) {
    return filter == "brightness" || filter == "contrast" || filter == "opacity" || filter == "saturate";
  }
  // With what is left out filled in; `isNothing` for one that has no effect.
  static Term fullFilter(const Term& f, bool isNothing) {
    Term out = f;
    if (f.text == "drop-shadow") {
      Term color = Term::numeric(Kind::CurrentColor, 0);
      Terms lengths;
      for (const Term& p : f.parts) {
        if (isColor(p)) color = p;
        if (p.is(Kind::Length)) lengths.push_back(isNothing ? Term::length(0) : p);
      }
      lengths.resize(3, Term::length(0));
      if (isNothing) {
        color = Term::numeric(Kind::Color, 0);
        color.color = {0, 0, 0, 0};
      }
      out.parts = {color};
      out.parts.insert(out.parts.end(), lengths.begin(), lengths.end());
      return out;
    }
    if (!isNothing && !f.parts.empty()) return out;
    out.parts = {f.text == "blur"         ? Term::length(0)
                 : f.text == "hue-rotate" ? Term::numeric(Kind::Angle, 0, Unit::Deg)
                                          : Term::numeric(Kind::Number, isNothing && !isFactor(f.text) ? 0 : 1)};
    return out;
  }
  Result filters(const Terms& a, const Terms& b) const {
    const std::span<const Term> from = a[0].isWord("none") ? std::span<const Term>() : a, to = b[0].isWord("none") ? std::span<const Term>() : b;
    Terms out;
    for (size_t i = 0; i < std::max(from.size(), to.size()); ++i) {
      const Term& like = i < from.size() ? from[i] : to[i];
      if (!like.is(Kind::Function)) return std::nullopt;
      if (i < from.size() && i < to.size() && !to[i].isFunction(like.text)) return std::nullopt;
      const Term x = i < from.size() ? fullFilter(from[i], false) : fullFilter(like, true);
      const Term y = i < to.size() ? fullFilter(to[i], false) : fullFilter(like, true);
      auto f = one(x, y);
      if (!f) return std::nullopt;
      if (f->text != "hue-rotate" && f->text != "drop-shadow") {
        Term& p = f->parts[0];
        if (isFactor(f->text)) p.number = w.ofFactors(x.parts[0].number, y.parts[0].number);
        p.number = std::max(0.0, p.number);
        if (!isFactor(f->text) && f->text != "blur") p.number = std::min(1.0, p.number);
        if (f->text == "opacity") p.number = std::min(1.0, p.number);
      }
      if (f->text == "drop-shadow") f->parts[3].number = std::max(0.0, f->parts[3].number);
      out.push_back(std::move(*f));
    }
    if (out.empty()) out.push_back(Term::word("none"));
    return out;
  }

  // ---- Transforms ----

  static Terms argumentsOf(const Term& f) {
    Terms out;
    std::copy_if(f.parts.begin(), f.parts.end(), std::back_inserter(out), [](const Term& t) { return !t.is(Kind::Comma); });
    return out;
  }
  static Term function(std::string name, const Terms& arguments) {
    Term f = Term::numeric(Kind::Function, 0);
    f.text = std::move(name);
    for (const Term& a : arguments) {
      if (!f.parts.empty()) f.parts.push_back(Term::comma());
      f.parts.push_back(a);
    }
    return f;
  }
  static Term numberTerm(double n) { return Term::numeric(Kind::Number, n); }
  static Term angleTerm(double degrees) { return Term::numeric(Kind::Angle, degrees, Unit::Deg); }

  // What it is a special case of.
  static std::string_view family(const std::string& name) {
    if (name.starts_with("translate")) return "translate";
    if (name.starts_with("scale")) return "scale";
    if (name.starts_with("rotate")) return "rotate";
    if (name.starts_with("matrix")) return "matrix";
    return name;
  }
  // Along x, y and z.
  static Terms threeParts(const Term& f, const Term& neutral) {
    const Terms args = argumentsOf(f);
    Terms out(3, neutral);
    if (args.empty()) return out;
    const char last = f.text.back();
    if (last == 'X') {
      out[0] = args[0];
    } else if (last == 'Y') {
      out[1] = args[0];
    } else if (last == 'Z') {
      out[2] = args[0];
    } else {
      out[0] = args[0];
      if (args.size() > 1) out[1] = args[1];
      if (args.size() > 2) out[2] = args[2];
      if (args.size() == 1 && f.text == "scale") out[1] = args[0];
    }
    return out;
  }
  struct Turn {
    double x = 0, y = 0, z = 1, angle = 0;
  };
  static Turn turnOf(const Term& f) {
    const Terms args = argumentsOf(f);
    if (args.empty()) return {};
    const char last = f.text.back();
    if (last == 'X') return {1, 0, 0, args[0].number};
    if (last == 'Y') return {0, 1, 0, args[0].number};
    if (args.size() < 4) return {0, 0, 1, args[0].number};
    return {args[0].number, args[1].number, args[2].number, args[3].number};
  }
  // About one axis if they have it in common.
  Turn mixTurns(Turn a, Turn b) const {
    const auto unit = [](Turn& t) {
      const double length = std::hypot(t.x, t.y, t.z);
      if (!(length > 0)) return t.angle = 0, void(t.z = 1);
      t.x /= length;
      t.y /= length;
      t.z /= length;
    };
    unit(a);
    unit(b);
    if (a.angle == 0) a = {b.x, b.y, b.z, 0};
    if (b.angle == 0) b = {a.x, a.y, a.z, 0};
    if (std::abs(a.x - b.x) + std::abs(a.y - b.y) + std::abs(a.z - b.z) < 1e-6) return {a.x, a.y, a.z, w.of(a.angle, b.angle)};
    const Matrix from = Matrix::rotation(a.x, a.y, a.z, a.angle), to = Matrix::rotation(b.x, b.y, b.z, b.angle);
    const auto d = decompose(w.isSum() ? to * from : css::mix(from, to, w.to));
    if (!d) return a;
    const auto [x, y, z, c] = d->quaternion;
    const double s = std::sqrt(std::max(0.0, 1 - c * c));
    if (s < 1e-9) return {0, 0, 1, 0};
    return {x / s, y / s, z / s, 2 * std::acos(std::clamp(c, -1.0, 1.0)) * 180 / std::numbers::pi};
  }

  static Term neutral(const Term& f) {
    Term out = f;
    const std::string_view kind = family(f.text);
    if (kind == "matrix") {
      Terms args = argumentsOf(f);
      const size_t step = args.size() == 16 ? 5 : 3;
      for (size_t i = 0; i < args.size(); ++i) args[i] = numberTerm(i % step == 0 && (args.size() == 16 || i < 4) ? 1 : 0);
      return function(f.text, args);
    }
    if (kind == "perspective") {
      out.parts = {Term::word("none")};
      return out;
    }
    const bool isAxis = f.text == "rotate3d";
    size_t i = 0;
    for (Term& p : out.parts) {
      if (p.is(Kind::Comma)) continue;
      if (kind == "scale") {
        p = numberTerm(1);
      } else if (!isAxis || i == 3) {
        const bool isPercent = p.is(Kind::Length) && p.percent != 0;
        p.number = 0;
        p.percent = 0;
        p.text = isPercent ? "%" : "";
      }
      ++i;
    }
    return out;
  }

  std::optional<Term> transform(const Term& a, const Term& b) const {
    const std::string_view kind = family(a.text);
    if (kind != family(b.text)) return std::nullopt;
    if (kind == "matrix") return ofMatrices(matrixOf(a, 0, 0), matrixOf(b, 0, 0));
    if (kind == "perspective") {
      // One that is far away is as good as none.
      const auto strength = [](const Term& f) { return f.parts[0].is(Kind::Length) ? 1 / std::max(1.0, f.parts[0].number) : 0; };
      const double s = w.of(strength(a), strength(b));
      return function(a.text, {s > 0 ? Term::length(1 / s) : Term::word("none")});
    }
    if (kind == "rotate") {
      const auto name = [](const Term& f) { return f.text == "rotateZ" ? std::string("rotate") : f.text; };
      if (name(a) == name(b) && a.text != "rotate3d") return function(a.text, {angleTerm(w.of(turnOf(a).angle, turnOf(b).angle))});
      const Turn t = mixTurns(turnOf(a), turnOf(b));
      return function("rotate3d", {numberTerm(t.x), numberTerm(t.y), numberTerm(t.z), angleTerm(t.angle)});
    }
    if (kind == "translate" || kind == "scale") {
      const bool isScale = kind == "scale";
      const Term nothing = isScale ? numberTerm(1) : Term::length(0);
      const Terms x = threeParts(a, nothing), y = threeParts(b, nothing);
      Terms parts;
      for (size_t i = 0; i < 3; ++i) {
        if (isScale) {
          parts.push_back(numberTerm(w.ofFactors(x[i].number, y[i].number)));
        } else {
          auto l = one(x[i], y[i]);
          if (!l) return std::nullopt;
          parts.push_back(std::move(*l));
        }
      }
      if (a.text == b.text && argumentsOf(a).size() == 1 && a.text.size() == kind.size() + 1) {
        const char last = a.text.back();
        return function(a.text, {parts[last == 'X' ? 0 : last == 'Y' ? 1 : 2]});
      }
      const auto isDeep = [](const Term& f) { return f.text.ends_with('d') || f.text.back() == 'Z'; };
      if (isDeep(a) || isDeep(b)) return function(std::string(kind) + "3d", parts);
      parts.pop_back();
      return function(std::string(kind), parts);
    }
    if (a.text != b.text) return std::nullopt;
    // skew() may have one angle or two.
    Terms x = argumentsOf(a), y = argumentsOf(b);
    const size_t n = std::max(x.size(), y.size());
    x.resize(n, angleTerm(0));
    y.resize(n, angleTerm(0));
    auto parts = all(x, y);
    return parts ? std::optional(function(a.text, *parts)) : std::nullopt;
  }

  Term ofMatrices(const Matrix& a, const Matrix& b) const {
    const Matrix m = w.isSum() ? a * b : css::mix(a, b, w.to);
    Terms args;
    const bool isFlat = m.isFlat();
    for (size_t i = 0; i < 16; ++i) {
      if (!isFlat || (i % 4 < 2 && i / 4 != 2)) args.push_back(numberTerm(m.m[i]));
    }
    return function(isFlat ? "matrix" : "matrix3d", args);
  }

  static bool dependsOnSize(std::span<const Term> list) {
    return std::any_of(list.begin(), list.end(), [](const Term& t) { return t.percent != 0 || dependsOnSize(t.parts); });
  }

  Result transforms(const Terms& a, const Terms& b) const {
    std::span<const Term> from = a, to = b;
    if (from[0].isWord("none")) from = {};
    if (to[0].isWord("none")) to = {};
    Terms out;
    for (size_t i = 0; i < std::max(from.size(), to.size()); ++i) {
      const Term x = i < from.size() ? from[i] : neutral(to[i]), y = i < to.size() ? to[i] : neutral(from[i]);
      if (auto f = transform(x, y)) {
        out.push_back(std::move(*f));
        continue;
      }
      // From here on they have nothing in common but the outcome.
      const auto restA = from.subspan(i), restB = to.subspan(i);
      if (dependsOnSize(restA) || dependsOnSize(restB)) {
        Term lists[2] = {Term::numeric(Kind::Function, 0), Term::numeric(Kind::Function, 0)};
        lists[0].parts.assign(restA.begin(), restA.end());
        lists[1].parts.assign(restB.begin(), restB.end());
        out.push_back(function(std::string(kMixedTransforms), {lists[0], lists[1], numberTerm(w.to)}));
      } else {
        out.push_back(ofMatrices(matrixOf(restA, 0, 0), matrixOf(restB, 0, 0)));
      }
      break;
    }
    if (out.empty()) out.push_back(Term::word("none"));
    return out;
  }

  // ---- Others ----

  Result translate(const Terms& a, const Terms& b) const {
    const auto full = [&](const Terms& t) {
      Terms out = t[0].isWord("none") ? Terms() : t;
      out.resize(3, Term::length(0));
      return out;
    };
    auto out = all(full(a), full(b));
    if (out) shorten(Prop::Translate, *out);
    return out;
  }
  Result scale(const Terms& a, const Terms& b) const {
    const auto at = [](const Terms& t, size_t i) {
      if (t[0].isWord("none")) return 1.0;
      return i < t.size() ? t[i].number : i == 1 ? t[0].number : 1.0;
    };
    Terms out;
    for (size_t i = 0; i < 3; ++i) out.push_back(numberTerm(w.ofFactors(at(a, i), at(b, i))));
    shorten(Prop::Scale, out);
    return out;
  }
  Result rotate(const Terms& a, const Terms& b) const {
    const auto turn = [](const Terms& t) -> Turn {
      if (t[0].isWord("none")) return {};
      if (t[0].isWord("x")) return {1, 0, 0, t[1].number};
      if (t[0].isWord("y")) return {0, 1, 0, t[1].number};
      if (t.size() == 4) return {t[0].number, t[1].number, t[2].number, t[3].number};
      return {0, 0, 1, t.back().number};
    };
    const Turn t = mixTurns(turn(a), turn(b));
    Terms out = {numberTerm(t.x), numberTerm(t.y), numberTerm(t.z), angleTerm(t.angle)};
    shorten(Prop::Rotate, out);
    return out;
  }
  // One to four values for the sides, which may be followed by a word.
  static Terms sides(std::span<const Term> t) {
    Terms out(t.begin(), t.end()), rest;
    while (!out.empty() && out.back().isWord("fill")) {
      rest.push_back(out.back());
      out.pop_back();
    }
    if (out.size() == 1) out.push_back(out[0]);
    if (out.size() == 2) out.push_back(out[0]);
    if (out.size() == 3) out.push_back(out[1]);
    out.insert(out.end(), rest.begin(), rest.end());
    return out;
  }
  Result shapes(const Terms& a, const Terms& b) const {
    if (auto out = all(a, b)) return out;
    if (a.size() != b.size() || !a[0].isFunction("inset") || !b[0].isFunction("inset")) return std::nullopt;
    const auto full = [](Term f) {
      size_t n = 0;
      while (n < f.parts.size() && f.parts[n].is(Kind::Length)) ++n;
      Terms parts = sides(std::span(f.parts).first(n));
      parts.push_back(Term::word("round"));
      // The radii, horizontal and vertical.
      const std::span<const Term> rest = n < f.parts.size() ? std::span<const Term>(f.parts).subspan(n + 1) : std::span<const Term>();
      const auto slash = std::find_if(rest.begin(), rest.end(), [](const Term& t) { return t.is(Kind::Slash); });
      const auto before = static_cast<size_t>(slash - rest.begin());
      const Terms zero = {Term::length(0)};
      const Terms x = sides(rest.empty() ? std::span<const Term>(zero) : rest.first(before));
      const Terms y = slash == rest.end() ? x : sides(rest.subspan(before + 1));
      parts.insert(parts.end(), x.begin(), x.end());
      parts.push_back(Term::numeric(Kind::Slash, 0));
      parts.insert(parts.end(), y.begin(), y.end());
      f.parts = std::move(parts);
      return f;
    };
    Terms x = a, y = b;
    x[0] = full(a[0]);
    y[0] = full(b[0]);
    return all(x, y);
  }
};

void clampAll(Terms& terms) {
  for (Term& t : terms) {
    if (t.is(Kind::Number) || (t.is(Kind::Length) && t.percent == 0)) t.number = std::max(0.0, t.number);
    if (t.is(Kind::Length) && t.number == 0) t.percent = std::max(0.f, t.percent);
  }
}

std::optional<Terms> mixTerms(Prop p, const Terms& a, const Terms& b, const TermMixer& m) {
  const auto plain = [](std::span<const Term> t) { return Terms(t.begin(), t.end()); };
  const auto twice = [](std::span<const Term> t) {
    Terms out(t.begin(), t.end());
    if (out.size() == 1 && !out[0].isWord("cover") && !out[0].isWord("contain")) out.push_back(out[0]);
    return out;
  };
  std::optional<Terms> out;
  switch (p) {
    case Prop::BoxShadow:
    case Prop::TextShadow: return m.shadows(a, b);
    case Prop::Filter:
    case Prop::BackdropFilter: return m.filters(a, b);
    case Prop::Transform: return m.transforms(a, b);
    case Prop::Translate: return m.translate(a, b);
    case Prop::Scale: return m.scale(a, b);
    case Prop::Rotate: return m.rotate(a, b);
    case Prop::ClipPath: return m.shapes(a, b);
    case Prop::BackgroundPositionX:
    case Prop::BackgroundPositionY:
    case Prop::MaskPosition: return m.repeated(a, b, plain);
    case Prop::BackgroundSize:
    case Prop::MaskSize:
      out = m.repeated(a, b, [&](std::span<const Term> t) {
        Terms full = twice(t);
        if (t.size() == 1 && full.size() == 2) full[1] = Term::word("auto");
        return full;
      });
      break;
    case Prop::RadiusTopLeft:
    case Prop::RadiusTopRight:
    case Prop::RadiusBottomRight:
    case Prop::RadiusBottomLeft: out = m.all(twice(a), twice(b)); break;
    case Prop::BorderImageSlice:
    case Prop::BorderImageWidth:
    case Prop::BorderImageOutset: out = m.all(TermMixer::sides(a), TermMixer::sides(b)); break;
    case Prop::OutlineWidth:
    case Prop::Perspective:
    case Prop::TextDecorationThickness: out = m.all(a, b); break;
    case Prop::LineClamp:
      out = m.all(a, b);
      if (out && (*out)[0].is(Kind::Number)) (*out)[0].number = std::max(1.0, std::round((*out)[0].number));
      return out;
    default: return m.all(a, b);
  }
  if (!out) return out;
  clampAll(*out);
  if (p != Prop::OutlineWidth) shorten(p, *out);
  return out;
}

// ---- Fields ----

// Not below zero, unless the two parts have different signs, which only the size can tell.
Length atLeastZero(Length l) {
  if (l.percent == 0) l.px = std::max(0.f, l.px);
  if (l.px == 0) l.percent = std::max(0.f, l.percent);
  return l;
}

bool mixLength(const Length& a, const Length& b, Weights w, Length& out) {
  if (a.isAuto || b.isAuto) return false;
  out = {false, w.of(a.px, b.px), w.of(a.percent, b.percent)};
  return true;
}
bool mixSize(const Length& a, const Length& b, Weights w, Length& out) {
  if (!mixLength(a, b, w, out)) return false;
  out = atLeastZero(out);
  return true;
}

bool mixTracks(const TrackList& a, const TrackList& b, Weights w, TrackList& out) {
  using Repeat = TrackList::Repeat;
  if (a.tracks.size() != b.tracks.size() || a.repeat != Repeat::None || b.repeat != Repeat::None || a.isNone()) return false;
  const auto breadth = [&](const TrackBreadth& x, const TrackBreadth& y, TrackBreadth& r) {
    if (x.kind != y.kind) return false;
    r = x;
    if (x.kind == TrackBreadth::Kind::Fraction) r.fraction = std::max(0.f, w.of(x.fraction, y.fraction));
    return x.kind != TrackBreadth::Kind::Length || mixSize(x.length, y.length, w, r.length);
  };
  TrackList mixed = w.to >= 0.5 ? b : a;
  for (size_t i = 0; i < a.tracks.size(); ++i) {
    const TrackSize &x = a.tracks[i], &y = b.tracks[i];
    TrackSize& r = mixed.tracks[i];
    if (x.hasLimit != y.hasLimit || !breadth(x.min, y.min, r.min) || !breadth(x.max, y.max, r.max)) return false;
    if (x.hasLimit && !mixSize(x.limit, y.limit, w, r.limit)) return false;
  }
  out = std::move(mixed);
  return true;
}

// Returns false if there is nothing between the two.
bool mixFields(Prop p, const ComputedStyle& a, const ComputedStyle& b, Weights w, ComputedStyle& out) {
  if (hasTerms(p)) {
    auto terms = mixTerms(p, termsOf(a, p), termsOf(b, p), {w, a.color, b.color});
    if (!terms) return false;
    setTerms(out, p, std::move(*terms));
    return true;
  }
  const auto number = [&](float ComputedStyle::* f, float least = -1e30f, float most = 1e30f) {
    out.*f = std::clamp(w.of(a.*f, b.*f), least, most);
    return true;
  };
  const auto size = [&](Length ComputedStyle::* f) { return mixSize(a.*f, b.*f, w, out.*f); };
  const auto color = [&](gfx::Color x, gfx::Color y, gfx::Color& r) {
    r = mixColors(x, y, w);
    return true;
  };
  // Colours that are not plain sRGB are mixed in oklab, and the result is kept as such.
  const auto styledColor = [&](gfx::Color x, const ColorData* dx, gfx::Color y, const ColorData* dy, gfx::Color& r,
                               std::shared_ptr<const ColorData>& rd) {
    if (const auto mixed = mixInOklab(x, dx, y, dy, w.from, w.to)) {
      rd = std::make_shared<const ColorData>(*mixed);
      r = toRgba(*mixed);
      return true;
    }
    rd = nullptr;
    r = mixColors(x, y, w);
    return true;
  };
  const auto width = [&](BorderSide Edges<BorderSide>::* side) {
    (out.border.*side).width = std::max(0.f, w.of((a.border.*side).width, (b.border.*side).width));
    return true;
  };
  const auto borderColor = [&](BorderSide Edges<BorderSide>::* side) {
    return color((a.border.*side).color, (b.border.*side).color, (out.border.*side).color);
  };
  // Halves go up, also below zero.
  const auto whole = [&](int x, int y) { return static_cast<int>(std::floor(0.5 + kSlack + std::clamp(w.of(static_cast<double>(x), static_cast<double>(y)), -2147483647.0, 2147483647.0))); };
  using Sides = Edges<BorderSide>;
  switch (p) {
    case Prop::Color: return styledColor(a.color, a.colorData.get(), b.color, b.colorData.get(), out.color, out.colorData);
    case Prop::FontSize: return number(&ComputedStyle::fontSize, 0);
    case Prop::FontWeight: out.fontWeight = static_cast<uint16_t>(std::clamp(whole(a.fontWeight, b.fontWeight), 1, 1000)); return true;
    case Prop::LineHeight:
      if (a.lineHeight.kind != b.lineHeight.kind || a.lineHeight.kind == LineHeight::Kind::Normal) return false;
      out.lineHeight = {a.lineHeight.kind, std::max(0.f, w.of(a.lineHeight.value, b.lineHeight.value))};
      return true;
    case Prop::LetterSpacing: return number(&ComputedStyle::letterSpacing);
    case Prop::WordSpacing: return number(&ComputedStyle::wordSpacing);
    case Prop::TextIndent: return mixLength(a.textIndent, b.textIndent, w, out.textIndent);
    case Prop::TabSize: out.tabSize = static_cast<uint8_t>(std::clamp(whole(a.tabSize, b.tabSize), 0, 255)); return true;
    case Prop::Visibility:
      // Visible all the way, if it is so at one end.
      if (a.visibility == b.visibility || (a.visibility != Visibility::Visible && b.visibility != Visibility::Visible)) return false;
      out.visibility = w.to <= 0 ? a.visibility : w.to >= 1 ? b.visibility : Visibility::Visible;
      return true;
    case Prop::BorderSpacingX: return number(&ComputedStyle::borderSpacingX, 0);
    case Prop::BorderSpacingY: return number(&ComputedStyle::borderSpacingY, 0);
    case Prop::Width: return size(&ComputedStyle::width);
    case Prop::Height: return size(&ComputedStyle::height);
    case Prop::MinWidth: return size(&ComputedStyle::minWidth);
    case Prop::MinHeight: return size(&ComputedStyle::minHeight);
    case Prop::MaxWidth: return size(&ComputedStyle::maxWidth);
    case Prop::MaxHeight: return size(&ComputedStyle::maxHeight);
    case Prop::AspectRatio: {
      if (!(a.aspectRatio > 0) || !(b.aspectRatio > 0) || a.aspectRatioAuto != b.aspectRatioAuto) return false;
      const auto log = [](float r) { return std::log(static_cast<double>(r)); };
      const double ratio = std::exp(std::clamp(w.of(log(a.aspectRatio), log(b.aspectRatio)), -50.0, 50.0));
      out.aspectRatio = finite(ratio);
      out.aspectRatioAuto = a.aspectRatioAuto;
      out.aspectTerms[0] = out.aspectRatio;
      out.aspectTerms[1] = 1;
      return true;
    }
    case Prop::FlexGrow: return number(&ComputedStyle::flexGrow, 0);
    case Prop::FlexShrink: return number(&ComputedStyle::flexShrink, 0);
    case Prop::FlexBasis: return size(&ComputedStyle::flexBasis);
    case Prop::Order: out.order = whole(a.order, b.order); return true;
    case Prop::RowGap: return size(&ComputedStyle::rowGap);
    case Prop::ColumnGap: return size(&ComputedStyle::columnGap);
    case Prop::GridTemplateRows:
    case Prop::GridTemplateColumns: {
      if (!a.grid || !b.grid) return false;
      const auto list = p == Prop::GridTemplateRows ? &GridContainer::rows : &GridContainer::columns;
      GridContainer grid = out.grid ? *out.grid : GridContainer();
      if (!mixTracks((*a.grid).*list, (*b.grid).*list, w, grid.*list)) return false;
      out.grid = std::make_shared<const GridContainer>(std::move(grid));
      return true;
    }
    case Prop::MarginTop: return mixLength(a.margin.top, b.margin.top, w, out.margin.top);
    case Prop::MarginRight: return mixLength(a.margin.right, b.margin.right, w, out.margin.right);
    case Prop::MarginBottom: return mixLength(a.margin.bottom, b.margin.bottom, w, out.margin.bottom);
    case Prop::MarginLeft: return mixLength(a.margin.left, b.margin.left, w, out.margin.left);
    case Prop::PaddingTop: return mixSize(a.padding.top, b.padding.top, w, out.padding.top);
    case Prop::PaddingRight: return mixSize(a.padding.right, b.padding.right, w, out.padding.right);
    case Prop::PaddingBottom: return mixSize(a.padding.bottom, b.padding.bottom, w, out.padding.bottom);
    case Prop::PaddingLeft: return mixSize(a.padding.left, b.padding.left, w, out.padding.left);
    case Prop::Top: return mixLength(a.inset.top, b.inset.top, w, out.inset.top);
    case Prop::Right: return mixLength(a.inset.right, b.inset.right, w, out.inset.right);
    case Prop::Bottom: return mixLength(a.inset.bottom, b.inset.bottom, w, out.inset.bottom);
    case Prop::Left: return mixLength(a.inset.left, b.inset.left, w, out.inset.left);
    case Prop::BorderTopWidth: return width(&Sides::top);
    case Prop::BorderRightWidth: return width(&Sides::right);
    case Prop::BorderBottomWidth: return width(&Sides::bottom);
    case Prop::BorderLeftWidth: return width(&Sides::left);
    case Prop::BorderTopColor: return borderColor(&Sides::top);
    case Prop::BorderRightColor: return borderColor(&Sides::right);
    case Prop::BorderBottomColor: return borderColor(&Sides::bottom);
    case Prop::BorderLeftColor: return borderColor(&Sides::left);
    case Prop::BackgroundColor:
      return styledColor(a.backgroundColor, a.backgroundColorData.get(), b.backgroundColor, b.backgroundColorData.get(),
                         out.backgroundColor, out.backgroundColorData);
    case Prop::TextDecorationColor: return color(a.textDecoration.color, b.textDecoration.color, out.textDecoration.color);
    case Prop::VerticalAlign:
      // The baseline is where 0 is.
      if ((a.verticalAlign != VerticalAlign::Length && a.verticalAlign != VerticalAlign::Baseline) ||
          (b.verticalAlign != VerticalAlign::Length && b.verticalAlign != VerticalAlign::Baseline) || a.verticalAlign == b.verticalAlign) {
        if (a.verticalAlign != VerticalAlign::Length || b.verticalAlign != VerticalAlign::Length) return false;
      }
      out.verticalAlign = VerticalAlign::Length;
      return mixLength(a.verticalAlignLength, b.verticalAlignLength, w, out.verticalAlignLength);
    case Prop::Opacity: return number(&ComputedStyle::opacity, 0, 1);
    case Prop::ZIndex:
      if (a.zIndexAuto || b.zIndexAuto) return false;
      out.zIndexAuto = false;
      out.zIndex = whole(a.zIndex, b.zIndex);
      return true;
    default: return false;
  }
}

}  // namespace

bool isAnimatable(Prop p) {
  if (static_cast<size_t>(p) >= kPhysicalCount || p == Prop::Direction || p == Prop::WillChange) return false;
  return p < Prop::TransitionProperty || p > Prop::AnimationComposition;
}

bool isPaintOnly(Prop p) {
  switch (p) {
    case Prop::Transform:
    case Prop::TransformOrigin:
    case Prop::Translate:
    case Prop::Rotate:
    case Prop::Scale:
    case Prop::Opacity:
    case Prop::Filter:
    case Prop::BackdropFilter:
    case Prop::ClipPath:
    case Prop::BoxShadow:
    case Prop::BackgroundColor:
    case Prop::BackgroundPositionX:
    case Prop::BackgroundPositionY:
    case Prop::BackgroundSize:
    case Prop::BorderTopColor:
    case Prop::BorderRightColor:
    case Prop::BorderBottomColor:
    case Prop::BorderLeftColor:
    case Prop::RadiusTopLeft:
    case Prop::RadiusTopRight:
    case Prop::RadiusBottomRight:
    case Prop::RadiusBottomLeft:
    case Prop::OutlineColor:
    case Prop::OutlineOffset:
    case Prop::OutlineWidth: return true;
    default: return false;
  }
}

bool isSame(Prop p, const ComputedStyle& a, const ComputedStyle& b) {
  if (hasTerms(p)) return (css::isInherited(p) ? a.inheritedTerms == b.inheritedTerms : a.terms == b.terms) || termsOf(a, p) == termsOf(b, p);
  const auto same = [](const auto& x, const auto& y) { return x == y || (x && y && *x == *y); };
  switch (p) {
#define X(name, field) \
  case Prop::name: return a.field == b.field;
    TWB_CSS_FIELDS(X)
#undef X
    case Prop::TextDecorationLine:
      return a.textDecoration.underline == b.textDecoration.underline && a.textDecoration.overline == b.textDecoration.overline &&
             a.textDecoration.lineThrough == b.textDecoration.lineThrough;
    case Prop::AspectRatio: return a.aspectRatio == b.aspectRatio && a.aspectRatioAuto == b.aspectRatioAuto;
    case Prop::VerticalAlign: return a.verticalAlign == b.verticalAlign && a.verticalAlignLength == b.verticalAlignLength;
    case Prop::ZIndex: return a.zIndex == b.zIndex && a.zIndexAuto == b.zIndexAuto;
    case Prop::Content: return a.content == b.content && (a.contentInserts == b.contentInserts || (a.contentInserts && b.contentInserts && *a.contentInserts == *b.contentInserts));
    case Prop::GridTemplateRows: return same(a.grid, b.grid) || (a.grid && b.grid && a.grid->rows == b.grid->rows);
    case Prop::GridTemplateColumns: return same(a.grid, b.grid) || (a.grid && b.grid && a.grid->columns == b.grid->columns);
    case Prop::GridTemplateAreas:
    case Prop::GridAutoRows:
    case Prop::GridAutoColumns:
    case Prop::GridAutoFlow: return same(a.grid, b.grid);
    case Prop::GridRowStart:
    case Prop::GridColumnStart:
    case Prop::GridRowEnd:
    case Prop::GridColumnEnd: return same(a.gridPlacement, b.gridPlacement);
    default: return true;
  }
}

namespace {
bool hasOklabTerm(const Terms& terms) {
  return std::any_of(terms.begin(), terms.end(), [](const Term& t) { return t.colorData || hasOklabTerm(t.parts); });
}
}  // namespace

bool hasOklabColor(Prop p, const ComputedStyle& s) {
  if (p == Prop::Color) return s.colorData != nullptr;
  if (p == Prop::BackgroundColor) return s.backgroundColorData != nullptr;
  return hasTerms(p) && hasOklabTerm(termsOf(s, p));
}

bool mix(Prop p, const ComputedStyle& from, const ComputedStyle& to, double at, ComputedStyle& out) {
  // A colour that is not plain sRGB is in oklab even at the ends.
  const bool styled = hasOklabColor(p, from) || hasOklabColor(p, to);
  if ((at == 0 || at == 1) && styled && mixFields(p, from, to, {1 - at, at}, out)) return true;
  if (at == 0 || at == 1) {
    copyProperty(p, at == 0 ? from : to, out);
    return true;
  }
  if (mixFields(p, from, to, {1 - at, at}, out)) return true;
  if (p == Prop::Display && (from.display == Display::None) != (to.display == Display::None)) {
    // It is there as long as it is at one end.
    const bool isAtStart = to.display == Display::None;
    copyProperty(p, at <= 0 ? from : at >= 1 ? to : isAtStart ? from : to, out);
    return false;
  }
  copyProperty(p, at < 0.5 ? from : to, out);
  return false;
}

void combine(Prop p, const ComputedStyle& under, const ComputedStyle& value, Composite how, ComputedStyle& out) {
  if (how != Composite::Replace) {
    if (how == Composite::Add && (p == Prop::Transform || p == Prop::Filter || p == Prop::BackdropFilter || p == Prop::BoxShadow || p == Prop::TextShadow)) {
      // One list after the other.
      const Terms &a = termsOf(under, p), &b = termsOf(value, p);
      if (a[0].isWord("none")) return copyProperty(p, value, out);
      if (b[0].isWord("none")) return copyProperty(p, under, out);
      Terms both = a;
      if (p == Prop::BoxShadow || p == Prop::TextShadow) both.push_back(Term::comma());
      constexpr size_t kMost = 5000;  // what is animated over and over must not grow without end
      if (both.size() + b.size() > kMost) return copyProperty(p, value, out);
      both.insert(both.end(), b.begin(), b.end());
      return setTerms(out, p, std::move(both));
    }
    const bool isSum = p != Prop::Visibility && p != Prop::AspectRatio && p != Prop::FontWeight;
    if ((isSum || p == Prop::FontWeight) && mixFields(p, under, value, {1, 1}, out)) return;
  }
  copyProperty(p, value, out);
}

static std::optional<Terms> weighted(std::string_view grammar, const Terms& a, const Terms& b, Weights w, gfx::Color current) {
  const TermMixer m{w, current, current};
  if (grammar == "<url>" || grammar == "<image>" || grammar == "<string>") return std::nullopt;
  if (grammar.starts_with("<transform>")) {
    const auto from = layersOf(a), to = layersOf(b);
    if (from.size() != to.size()) return std::nullopt;
    Terms out;
    for (size_t i = 0; i < from.size(); ++i) {
      if (i > 0) out.push_back(Term::comma());
      auto part = m.transforms(Terms(from[i].begin(), from[i].end()), Terms(to[i].begin(), to[i].end()));
      if (!part) return part;
      for (Term& t : *part) {
        if (t.isFunction("scale") && t.parts.size() == 3 && t.parts[0] == t.parts[2]) t.parts.resize(1);
        out.push_back(std::move(t));
      }
    }
    return out;
  }
  auto out = m.all(a, b);
  if (out && grammar == "<integer>") {
    for (Term& t : *out) t.number = std::floor(t.number + 0.5);
  }
  return out;
}
std::optional<Terms> mixValues(std::string_view grammar, const Terms& from, const Terms& to, double at, gfx::Color current) {
  // Colours that are worked out when used are worked out before they are mixed.
  const CurrentColorValue now{current, nullptr};
  std::optional<Terms> fromNow, toNow;
  if (hasDeferredColor(from)) fromNow = resolveDeferredColors(from, now, {});
  if (hasDeferredColor(to)) toNow = resolveDeferredColors(to, now, {});
  return weighted(grammar, fromNow ? *fromNow : from, toNow ? *toNow : to, {1 - at, at}, current);
}
std::optional<Terms> combineValues(std::string_view grammar, const Terms& under, const Terms& value, Composite how, gfx::Color current) {
  if (how == Composite::Replace) return value;
  const CurrentColorValue now{current, nullptr};
  std::optional<Terms> underNow, valueNow;
  if (hasDeferredColor(under)) underNow = resolveDeferredColors(under, now, {});
  if (hasDeferredColor(value)) valueNow = resolveDeferredColors(value, now, {});
  constexpr size_t kMost = 5000;
  if (grammar == "<transform>+" && how == Composite::Add && under.size() + value.size() < kMost) {
    Terms both = under;
    both.insert(both.end(), value.begin(), value.end());
    return both;
  }
  return weighted(grammar, underNow ? *underNow : under, valueNow ? *valueNow : value, {1, 1}, current);
}

// ---- Timing functions ----

namespace {

double bezier(double x1, double y1, double x2, double y2, double x) {
  // Beyond the ends it goes on in the direction that it has there.
  if (x <= 0) return x1 > 0 ? x * y1 / x1 : y1 == 0 && x2 > 0 ? x * y2 / x2 : x1 == 0 && y1 == 0 && x2 == 0 && y2 == 0 ? x : 0;
  if (x >= 1) {
    const double dx = 1 - x2, dy = 1 - y2;
    if (dx > 0) return 1 + (x - 1) * dy / dx;
    if (y2 == 1 && x1 < 1) return 1 + (x - 1) * (1 - y1) / (1 - x1);
    return x2 == 1 && y2 == 1 && x1 == 1 && y1 == 1 ? x : 1;
  }
  const auto at = [](double a, double b, double t) { return ((1 - 3 * b + 3 * a) * t + (3 * b - 6 * a)) * t * t + 3 * a * t; };
  // It rises all the way, so that halving finds the place.
  double low = 0, high = 1, t = x;
  for (int i = 0; i < 40; ++i) {
    const double v = at(x1, x2, t);
    if (std::abs(v - x) < 1e-9) break;
    (v < x ? low : high) = t;
    t = (low + high) / 2;
  }
  return at(y1, y2, t);
}

double steps(const Term& f, double x, bool isBefore) {
  const double n = std::max(1.0, std::floor(f.parts[0].number));
  const std::string_view where = f.parts.size() > 2 ? std::string_view(f.parts[2].text) : "end";
  const bool atStart = where == "start" || where == "jump-start" || where == "jump-both";
  double step = std::floor(x * n);
  if (atStart) ++step;
  if (isBefore && std::fmod(x * n, 1) == 0) --step;
  if (x >= 0 && step < 0) step = 0;
  const double jumps = where == "jump-both" ? n + 1 : where == "jump-none" ? std::max(1.0, n - 1) : n;
  if (x <= 1 && step > jumps) step = jumps;
  return step / jumps;
}

double linear(const Term& f, double x) {
  struct Point {
    double in, out;
    bool isPlaced;
  };
  std::vector<Point> points;
  for (const auto layer : layersOf(f.parts)) {
    double out = 0;
    std::vector<double> places;
    for (const Term& t : layer) {
      if (t.is(Kind::Number)) out = t.number;
      if (t.is(Kind::Length)) places.push_back(static_cast<double>(t.percent) / 100);
    }
    if (places.empty()) points.push_back({0, out, false});
    for (const double p : places) points.push_back({p, out, true});
  }
  if (points.empty()) return x;
  if (points.size() == 1) return points[0].out;
  if (!points.front().isPlaced) points.front() = {0, points.front().out, true};
  if (!points.back().isPlaced) points.back() = {1, points.back().out, true};
  double most = points[0].in;
  for (Point& p : points) {
    if (p.isPlaced) p.in = most = std::max(most, p.in);
  }
  for (size_t i = 1; i < points.size(); ++i) {
    if (points[i].isPlaced) continue;
    size_t next = i;
    while (!points[next].isPlaced) ++next;
    const double from = points[i - 1].in, step = (points[next].in - from) / static_cast<double>(next - i + 1);
    for (size_t k = i; k < next; ++k) points[k] = {from + step * static_cast<double>(k - i + 1), points[k].out, true};
  }
  // The last point that is not after it, but not the very last one.
  size_t i = 0;
  while (i + 2 < points.size() && points[i + 1].in <= x) ++i;
  const Point &a = points[i], &b = points[i + 1];
  if (a.in == b.in) return x < a.in ? a.out : b.out;
  return a.out + (b.out - a.out) * (x - a.in) / (b.in - a.in);
}

}  // namespace

double ease(const Term& f, double x, bool isBefore) {
  if (f.is(Kind::Word)) {
    if (f.text == "ease") return bezier(0.25, 0.1, 0.25, 1, x);
    if (f.text == "ease-in") return bezier(0.42, 0, 1, 1, x);
    if (f.text == "ease-out") return bezier(0, 0, 0.58, 1, x);
    if (f.text == "ease-in-out") return bezier(0.42, 0, 0.58, 1, x);
    return x;
  }
  if (f.text == "cubic-bezier" && f.parts.size() == 7) return bezier(f.parts[0].number, f.parts[2].number, f.parts[4].number, f.parts[6].number, x);
  if (f.text == "steps" && !f.parts.empty()) return steps(f, x, isBefore);
  if (f.text == "linear") return linear(f, x);
  return x;
}

}  // namespace twb::css
