#include <algorithm>
#include <array>
#include <cmath>
#include <numbers>

#include "base/strings.h"
#include "css/values.h"

namespace twb::css {
namespace {

struct Named {
  std::string_view name;
  uint32_t rgb;
};
// Sorted by name.
constexpr Named kNamed[] = {
    {"aliceblue", 0xf0f8ff}, {"antiquewhite", 0xfaebd7}, {"aqua", 0x00ffff},
    {"aquamarine", 0x7fffd4}, {"azure", 0xf0ffff}, {"beige", 0xf5f5dc}, {"bisque", 0xffe4c4},
    {"black", 0x000000}, {"blanchedalmond", 0xffebcd}, {"blue", 0x0000ff},
    {"blueviolet", 0x8a2be2}, {"brown", 0xa52a2a}, {"burlywood", 0xdeb887},
    {"cadetblue", 0x5f9ea0}, {"chartreuse", 0x7fff00}, {"chocolate", 0xd2691e},
    {"coral", 0xff7f50}, {"cornflowerblue", 0x6495ed}, {"cornsilk", 0xfff8dc},
    {"crimson", 0xdc143c}, {"cyan", 0x00ffff}, {"darkblue", 0x00008b}, {"darkcyan", 0x008b8b},
    {"darkgoldenrod", 0xb8860b}, {"darkgray", 0xa9a9a9}, {"darkgreen", 0x006400},
    {"darkgrey", 0xa9a9a9}, {"darkkhaki", 0xbdb76b}, {"darkmagenta", 0x8b008b},
    {"darkolivegreen", 0x556b2f}, {"darkorange", 0xff8c00}, {"darkorchid", 0x9932cc},
    {"darkred", 0x8b0000}, {"darksalmon", 0xe9967a}, {"darkseagreen", 0x8fbc8f},
    {"darkslateblue", 0x483d8b}, {"darkslategray", 0x2f4f4f}, {"darkslategrey", 0x2f4f4f},
    {"darkturquoise", 0x00ced1}, {"darkviolet", 0x9400d3}, {"deeppink", 0xff1493},
    {"deepskyblue", 0x00bfff}, {"dimgray", 0x696969}, {"dimgrey", 0x696969},
    {"dodgerblue", 0x1e90ff}, {"firebrick", 0xb22222}, {"floralwhite", 0xfffaf0},
    {"forestgreen", 0x228b22}, {"fuchsia", 0xff00ff}, {"gainsboro", 0xdcdcdc},
    {"ghostwhite", 0xf8f8ff}, {"gold", 0xffd700}, {"goldenrod", 0xdaa520}, {"gray", 0x808080},
    {"green", 0x008000}, {"greenyellow", 0xadff2f}, {"grey", 0x808080}, {"honeydew", 0xf0fff0},
    {"hotpink", 0xff69b4}, {"indianred", 0xcd5c5c}, {"indigo", 0x4b0082}, {"ivory", 0xfffff0},
    {"khaki", 0xf0e68c}, {"lavender", 0xe6e6fa}, {"lavenderblush", 0xfff0f5},
    {"lawngreen", 0x7cfc00}, {"lemonchiffon", 0xfffacd}, {"lightblue", 0xadd8e6},
    {"lightcoral", 0xf08080}, {"lightcyan", 0xe0ffff}, {"lightgoldenrodyellow", 0xfafad2},
    {"lightgray", 0xd3d3d3}, {"lightgreen", 0x90ee90}, {"lightgrey", 0xd3d3d3},
    {"lightpink", 0xffb6c1}, {"lightsalmon", 0xffa07a}, {"lightseagreen", 0x20b2aa},
    {"lightskyblue", 0x87cefa}, {"lightslategray", 0x778899}, {"lightslategrey", 0x778899},
    {"lightsteelblue", 0xb0c4de}, {"lightyellow", 0xffffe0}, {"lime", 0x00ff00},
    {"limegreen", 0x32cd32}, {"linen", 0xfaf0e6}, {"magenta", 0xff00ff}, {"maroon", 0x800000},
    {"mediumaquamarine", 0x66cdaa}, {"mediumblue", 0x0000cd}, {"mediumorchid", 0xba55d3},
    {"mediumpurple", 0x9370db}, {"mediumseagreen", 0x3cb371}, {"mediumslateblue", 0x7b68ee},
    {"mediumspringgreen", 0x00fa9a}, {"mediumturquoise", 0x48d1cc},
    {"mediumvioletred", 0xc71585}, {"midnightblue", 0x191970}, {"mintcream", 0xf5fffa},
    {"mistyrose", 0xffe4e1}, {"moccasin", 0xffe4b5}, {"navajowhite", 0xffdead},
    {"navy", 0x000080}, {"oldlace", 0xfdf5e6}, {"olive", 0x808000}, {"olivedrab", 0x6b8e23},
    {"orange", 0xffa500}, {"orangered", 0xff4500}, {"orchid", 0xda70d6},
    {"palegoldenrod", 0xeee8aa}, {"palegreen", 0x98fb98}, {"paleturquoise", 0xafeeee},
    {"palevioletred", 0xdb7093}, {"papayawhip", 0xffefd5}, {"peachpuff", 0xffdab9},
    {"peru", 0xcd853f}, {"pink", 0xffc0cb}, {"plum", 0xdda0dd}, {"powderblue", 0xb0e0e6},
    {"purple", 0x800080}, {"rebeccapurple", 0x663399}, {"red", 0xff0000},
    {"rosybrown", 0xbc8f8f}, {"royalblue", 0x4169e1}, {"saddlebrown", 0x8b4513},
    {"salmon", 0xfa8072}, {"sandybrown", 0xf4a460}, {"seagreen", 0x2e8b57},
    {"seashell", 0xfff5ee}, {"sienna", 0xa0522d}, {"silver", 0xc0c0c0}, {"skyblue", 0x87ceeb},
    {"slateblue", 0x6a5acd}, {"slategray", 0x708090}, {"slategrey", 0x708090},
    {"snow", 0xfffafa}, {"springgreen", 0x00ff7f}, {"steelblue", 0x4682b4}, {"tan", 0xd2b48c},
    {"teal", 0x008080}, {"thistle", 0xd8bfd8}, {"tomato", 0xff6347}, {"turquoise", 0x40e0d0},
    {"violet", 0xee82ee}, {"wheat", 0xf5deb3}, {"white", 0xffffff}, {"whitesmoke", 0xf5f5f5},
    {"yellow", 0xffff00}, {"yellowgreen", 0x9acd32},
};
// For Value::keyword of colours.
constexpr uint8_t kTransparent = 255;
static_assert(std::size(kNamed) < kTransparent);

static_assert(std::is_sorted(std::begin(kNamed), std::end(kNamed),
                             [](const Named& a, const Named& b) { return a.name < b.name; }));

constexpr Named kSystem[] = {
    {"accentcolor", 0x0075ff}, {"accentcolortext", 0xffffff}, {"activetext", 0xff0000},
    {"buttonborder", 0x767676}, {"buttonface", 0xefefef}, {"buttontext", 0x000000},
    {"canvas", 0xffffff}, {"canvastext", 0x000000}, {"field", 0xffffff},
    {"fieldtext", 0x000000}, {"graytext", 0x808080}, {"highlight", 0xb5d5ff},
    {"highlighttext", 0x000000}, {"linktext", 0x0000ee}, {"mark", 0xffff00},
    {"marktext", 0x000000}, {"selecteditem", 0x0075ff}, {"selecteditemtext", 0xffffff},
    {"visitedtext", 0x551a8b},
    // Deprecated names map to the ones above.
    {"activeborder", 0x767676}, {"activecaption", 0xffffff}, {"appworkspace", 0xffffff},
    {"background", 0xffffff}, {"buttonhighlight", 0xefefef}, {"buttonshadow", 0xefefef},
    {"captiontext", 0x000000}, {"inactiveborder", 0x767676}, {"inactivecaption", 0xffffff},
    {"inactivecaptiontext", 0x808080}, {"infobackground", 0xffffff}, {"infotext", 0x000000},
    {"menu", 0xffffff}, {"menutext", 0x000000}, {"scrollbar", 0xffffff},
    {"threeddarkshadow", 0x767676}, {"threedface", 0xefefef}, {"threedhighlight", 0x767676},
    {"threedlightshadow", 0x767676}, {"threedshadow", 0x767676}, {"window", 0xffffff},
    {"windowframe", 0x767676}, {"windowtext", 0x000000},
};

using Vec3 = std::array<double, 3>;

uint8_t toByte(double v) {
  return std::isnan(v) ? 0 : static_cast<uint8_t>(std::lround(std::clamp(v, 0.0, 1.0) * 255));
}
gfx::Color toColor(const Vec3& srgb, double alpha) {
  return {toByte(srgb[0]), toByte(srgb[1]), toByte(srgb[2]), toByte(alpha)};
}
Vec3 fromColor(gfx::Color c) { return {c.r / 255.0, c.g / 255.0, c.b / 255.0}; }

Vec3 multiply(const double (&m)[3][3], const Vec3& v) {
  Vec3 out{};
  for (size_t i = 0; i < 3; ++i) out[i] = m[i][0] * v[0] + m[i][1] * v[1] + m[i][2] * v[2];
  return out;
}

double gammaEncode(double v) {
  const double a = std::abs(v);
  return a <= 0.0031308 ? 12.92 * v : std::copysign(1.055 * std::pow(a, 1 / 2.4) - 0.055, v);
}
double gammaDecode(double v) {
  const double a = std::abs(v);
  return a <= 0.04045 ? v / 12.92 : std::copysign(std::pow((a + 0.055) / 1.055, 2.4), v);
}
Vec3 encode(const Vec3& v) { return {gammaEncode(v[0]), gammaEncode(v[1]), gammaEncode(v[2])}; }
Vec3 decode(const Vec3& v) { return {gammaDecode(v[0]), gammaDecode(v[1]), gammaDecode(v[2])}; }

// XYZ is relative to D65 unless noted.
constexpr double kXyzToLinear[3][3] = {
    {3.2409699419045226, -1.537383177570094, -0.4986107602930034},
    {-0.9692436362808796, 1.8759675015077202, 0.04155505740717559},
    {0.05563007969699366, -0.20397695888897652, 1.0569715142428786}};
constexpr double kLinearToXyz[3][3] = {
    {0.41239079926595934, 0.357584339383878, 0.1804807884018343},
    {0.21263900587151027, 0.715168678767756, 0.07219231536073371},
    {0.01933081871559182, 0.11919477979462598, 0.9505321522496607}};
constexpr double kP3ToXyz[3][3] = {{0.4865709486482162, 0.26566769316909306, 0.1982172852343625},
                                   {0.2289745640697488, 0.6917385218365064, 0.079286914093745},
                                   {0, 0.04511338185890264, 1.043944368900976}};
constexpr double kD50ToD65[3][3] = {
    {0.955473421488075, -0.02309845494876471, 0.06325924320057072},
    {-0.0283697093338637, 1.0099953980813041, 0.021041441191917323},
    {0.012314014864481998, -0.020507649298898964, 1.330365926242124}};
constexpr double kD65ToD50[3][3] = {
    {1.0479297925449969, 0.022946870601609652, -0.05019226628920524},
    {0.02962780877005599, 0.9904344267538799, -0.017073799063418826},
    {-0.009243040646204504, 0.015055191490298152, 0.7518742814281371}};
constexpr double kOklabToLms[3][3] = {{1, 0.3963377773761749, 0.2158037573099136},
                                      {1, -0.1055613458156586, -0.0638541728258133},
                                      {1, -0.0894841775298119, -1.2914855480194092}};
constexpr double kLmsToLinear[3][3] = {
    {4.0767416360759583, -3.3077115392580629, 0.2309699031821043},
    {-1.2684379732850315, 2.6097573492876882, -0.341319376002657},
    {-0.0041960761386756, -0.7034186179359362, 1.7076146940746117}};
constexpr double kLinearToLms[3][3] = {{0.4122214708, 0.5363325363, 0.0514459929},
                                       {0.2119034982, 0.6806995451, 0.1073969566},
                                       {0.0883024619, 0.2817188376, 0.6299787005}};
constexpr double kLmsToOklab[3][3] = {{0.2104542553, 0.7936177850, -0.0040720468},
                                      {1.9779984951, -2.4285922050, 0.4505937099},
                                      {0.0259040371, 0.7827717662, -0.8086757660}};
constexpr double kWhiteD50[3] = {0.9642956764295677, 1, 0.8251046025104602};

Vec3 oklabToSrgb(const Vec3& lab) {
  Vec3 lms = multiply(kOklabToLms, lab);
  for (double& v : lms) v = v * v * v;
  return encode(multiply(kLmsToLinear, lms));
}
Vec3 srgbToOklab(const Vec3& rgb) {
  Vec3 lms = multiply(kLinearToLms, decode(rgb));
  for (double& v : lms) v = std::cbrt(v);
  return multiply(kLmsToOklab, lms);
}
constexpr double kLabKappa = 24389.0 / 27, kLabEpsilon = 216.0 / 24389;
Vec3 labToSrgb(const Vec3& lab) {
  const double y = (lab[0] + 16) / 116;
  const Vec3 f{lab[1] / 500 + y, y, y - lab[2] / 200};
  Vec3 xyz;
  for (size_t i = 0; i < 3; ++i) {
    const double cube = f[i] * f[i] * f[i];
    xyz[i] = kWhiteD50[i] * (cube > kLabEpsilon ? cube : (116 * f[i] - 16) / kLabKappa);
  }
  return encode(multiply(kXyzToLinear, multiply(kD50ToD65, xyz)));
}
Vec3 srgbToLab(const Vec3& rgb) {
  Vec3 f = multiply(kD65ToD50, multiply(kLinearToXyz, decode(rgb)));
  for (size_t i = 0; i < 3; ++i) {
    const double v = f[i] / kWhiteD50[i];
    f[i] = v > kLabEpsilon ? std::cbrt(v) : (kLabKappa * v + 16) / 116;
  }
  return {116 * f[1] - 16, 500 * (f[0] - f[1]), 200 * (f[1] - f[2])};
}

constexpr double kDegree = std::numbers::pi / 180;
Vec3 fromPolar(const Vec3& lch) {
  return {lch[0], lch[1] * std::cos(lch[2] * kDegree), lch[1] * std::sin(lch[2] * kDegree)};
}
Vec3 toPolar(const Vec3& lab) {
  return {lab[0], std::hypot(lab[1], lab[2]), std::atan2(lab[2], lab[1]) / kDegree};
}

// Hue in degrees, the others from 0 to 1.
Vec3 hslToSrgb(double h, double s, double l) {
  const auto channel = [&](double n) {
    const double k = std::fmod(n + h / 30, 12);
    return l - s * std::min(l, 1 - l) * std::max(-1.0, std::min({k - 3, 9 - k, 1.0}));
  };
  return {channel(0), channel(8), channel(4)};
}
Vec3 srgbToHsl(const Vec3& c) {
  const double hi = std::max({c[0], c[1], c[2]}), lo = std::min({c[0], c[1], c[2]});
  const double l = (hi + lo) / 2, d = hi - lo;
  if (d == 0) return {0, 0, l};
  const double h = hi == c[0]   ? (c[1] - c[2]) / d + (c[1] < c[2] ? 6 : 0)
                   : hi == c[1] ? (c[2] - c[0]) / d + 2
                                : (c[0] - c[1]) / d + 4;
  return {h * 60, d / (1 - std::abs(2 * l - 1)), l};
}

double normalizeHue(double h) {
  h = std::fmod(h, 360);
  return std::isnan(h) ? 0 : h < 0 ? h + 360 : h;
}

struct Component {
  double value = 0;
  enum class Kind { None, Number, Percent, Angle } kind = Kind::None;
};

// Channel keywords of a relative colour: `from` names the channels of the origin colour.
struct Relative {
  bool on = false;
  std::string_view names[4];  // the last is alpha
  double values[4] = {};
};

bool parseComponent(Reader& c, ParseContext& context, const Relative& rel, Component& out) {
  if (c.consumeIdent("none")) {
    out = {};
    return true;
  }
  if (rel.on && !c.done() && c.peek()->is(TokenType::Ident)) {
    for (size_t i = 0; i < 4; ++i) {
      if (equalsIgnoreAsciiCase(c.peek()->text, rel.names[i])) {
        out = {rel.values[i], Component::Kind::Number};
        c.next();
        return true;
      }
    }
  }
  if (!c.done() && c.peek()->is(TokenType::Dimension)) {
    const Token& t = *c.peek();
    double factor;
    if (equalsIgnoreAsciiCase(t.text, "deg")) {
      factor = 1;
    } else if (equalsIgnoreAsciiCase(t.text, "grad")) {
      factor = 0.9;
    } else if (equalsIgnoreAsciiCase(t.text, "rad")) {
      factor = 1 / kDegree;
    } else if (equalsIgnoreAsciiCase(t.text, "turn")) {
      factor = 360;
    } else {
      return false;
    }
    out = {t.number * factor, Component::Kind::Angle};
    c.next();
    return true;
  }
  Value v;
  if (!parseNumeric(c, kNumber, context, v) && !parseNumeric(c, kPercent, context, v)) {
    return false;
  }
  out = {v.number, v.unit == Unit::Percent ? Component::Kind::Percent : Component::Kind::Number};
  return true;
}

// The value where a percentage of 100 stands for `full`.
double scaled(const Component& c, double full) {
  return c.kind == Component::Kind::Percent ? c.value * full / 100 : c.value;
}

struct Components {
  Component c[3];
  double alpha = 1;
  uint8_t none = 0;  // bit i for channel i, bit 3 for the alpha
  bool legacy = false;  // comma-separated
};

bool parseComponents(Reader& c, ParseContext& context, const Relative& rel, bool allowLegacy, Components& out) {
  for (int i = 0; i < 3; ++i) {
    if (i == 1 && allowLegacy) out.legacy = c.consume(TokenType::Comma);
    if (i == 2 && out.legacy && !c.consume(TokenType::Comma)) return false;
    if (!parseComponent(c, context, rel, out.c[i])) return false;
    if (out.c[i].kind == Component::Kind::None) out.none |= uint8_t(1 << i);
  }
  if (out.legacy) {
    for (const Component& x : out.c) {
      if (x.kind == Component::Kind::None) return false;
    }
  }
  if (c.done()) return true;
  if (!(out.legacy ? c.consume(TokenType::Comma) : c.consumeDelim('/'))) return false;
  Component alpha;
  if (!parseComponent(c, context, rel, alpha) || alpha.kind == Component::Kind::Angle || !c.done()) {
    return false;
  }
  if (alpha.kind == Component::Kind::None) out.none |= 8;
  out.alpha = std::clamp(scaled(alpha, 1), 0.0, 1.0);
  return true;
}

bool isHueKind(const Component& c) { return c.kind != Component::Kind::Percent; }
bool isPlain(const Component& c) { return c.kind != Component::Kind::Angle; }

void invert3(const double (&m)[3][3], double (&out)[3][3]) {
  const double det = m[0][0] * (m[1][1] * m[2][2] - m[1][2] * m[2][1]) - m[0][1] * (m[1][0] * m[2][2] - m[1][2] * m[2][0]) +
                     m[0][2] * (m[1][0] * m[2][1] - m[1][1] * m[2][0]);
  for (size_t i = 0; i < 3; ++i) {
    for (size_t j = 0; j < 3; ++j) {
      const size_t r0 = (j + 1) % 3, r1 = (j + 2) % 3, c0 = (i + 1) % 3, c1 = (i + 2) % 3;
      out[i][j] = (m[r0][c0] * m[r1][c1] - m[r0][c1] * m[r1][c0]) / det;
    }
  }
}

// The channels that `space` has for the sRGB colour `srgb`, from 0 to 1, with hue in degrees.
void channelsOf(ColorData::Space space, const Vec3& srgb, double (&out)[3]) {
  using Space = ColorData::Space;
  Vec3 v{};
  double xyzToP3[3][3];
  invert3(kP3ToXyz, xyzToP3);
  switch (space) {
    case Space::Srgb: v = srgb; break;
    case Space::SrgbLinear: v = decode(srgb); break;
    case Space::DisplayP3: v = encode(multiply(xyzToP3, multiply(kLinearToXyz, decode(srgb)))); break;
    case Space::XyzD65: v = multiply(kLinearToXyz, decode(srgb)); break;
    case Space::XyzD50: v = multiply(kD65ToD50, multiply(kLinearToXyz, decode(srgb))); break;
    case Space::Hsl: {
      v = srgbToHsl(srgb);
      v[1] *= 100;
      v[2] *= 100;
      break;
    }
    case Space::Hwb: {
      v = {srgbToHsl(srgb)[0], 100 * std::min({srgb[0], srgb[1], srgb[2]}), 100 * (1 - std::max({srgb[0], srgb[1], srgb[2]}))};
      break;
    }
    case Space::Lab: v = srgbToLab(srgb); break;
    case Space::Lch: v = toPolar(srgbToLab(srgb)); break;
    case Space::Oklab: v = srgbToOklab(srgb); break;
    case Space::Oklch: v = toPolar(srgbToOklab(srgb)); break;
  }
  for (size_t i = 0; i < 3; ++i) out[i] = v[i];
}

// The sRGB colour of a colour in any space, from 0 to 1 and not clamped.
Vec3 srgbOf(const ColorData& d) {
  using Space = ColorData::Space;
  const auto ch = [&](int i) { return d.none >> i & 1 ? 0.0 : d.c[i]; };
  const Vec3 v{ch(0), ch(1), ch(2)};
  Vec3 srgb;
  switch (d.space) {
    case Space::Srgb: srgb = v; break;
    case Space::SrgbLinear: srgb = encode(v); break;
    case Space::DisplayP3: srgb = encode(multiply(kXyzToLinear, multiply(kP3ToXyz, decode(v)))); break;
    case Space::XyzD65: srgb = encode(multiply(kXyzToLinear, v)); break;
    case Space::XyzD50: srgb = encode(multiply(kXyzToLinear, multiply(kD50ToD65, v))); break;
    case Space::Hsl: srgb = hslToSrgb(v[0], v[1] / 100, v[2] / 100); break;
    case Space::Hwb: {
      const double w = v[1] / 100, b = v[2] / 100;
      if (w + b >= 1) {
        const double gray = w / (w + b);
        srgb = {gray, gray, gray};
        break;
      }
      srgb = hslToSrgb(v[0], 1, 0.5);
      for (double& x : srgb) x = x * (1 - w - b) + w;
      break;
    }
    case Space::Lab: srgb = labToSrgb(v); break;
    case Space::Lch: srgb = labToSrgb(fromPolar({v[0], std::max(v[1], 0.0), v[2]})); break;
    case Space::Oklab: srgb = oklabToSrgb(v); break;
    case Space::Oklch: srgb = oklabToSrgb(fromPolar({v[0], std::max(v[1], 0.0), v[2]})); break;
  }
  return srgb;
}

bool parseColorAt(Reader& c, ParseContext& context, int depth, Value& out);

// The colour as written, in its own space. `plain` is set for the colours that
// gfx::Color holds exactly: legacy rgb() and hsl() without `none`.
bool parseColorFunction(std::string_view name, Reader c, ParseContext& context, int depth, ColorData& out, bool& plain) {
  Components p;
  const auto is = [&](std::string_view s) { return equalsIgnoreAsciiCase(name, s); };
  using Kind = Component::Kind;
  using Space = ColorData::Space;
  plain = false;

  // `from` takes the colour that the channel keywords refer to.
  Relative rel;
  if (c.consumeIdent("from")) {
    Value origin;
    if (!parseColorAt(c, context, depth + 1, origin) || origin.kind != Value::Kind::Color) return false;
    rel.on = true;
    rel.values[3] = origin.data && origin.data->color ? origin.data->color->alpha : origin.color.a / 255.0;
    // The origin's channels are taken in the space of the function, below.
    out = origin.data && origin.data->color ? *origin.data->color : ColorData{};
    if (!origin.data || !origin.data->color) {
      out.c[0] = origin.color.r / 255.0;
      out.c[1] = origin.color.g / 255.0;
      out.c[2] = origin.color.b / 255.0;
      out.alpha = origin.color.a / 255.0;
    }
  }
  const Vec3 srgb = rel.on ? srgbOf(out) : Vec3{};
  // Sets the names and values of the channels of `space`, the way they are written.
  const auto relative = [&](Space space, std::string_view a, std::string_view b, std::string_view z, double scale) {
    if (!rel.on) return;
    double v[3];
    channelsOf(space, srgb, v);
    rel.names[0] = a;
    rel.names[1] = b;
    rel.names[2] = z;
    rel.names[3] = "alpha";
    for (size_t i = 0; i < 3; ++i) rel.values[i] = v[i] * scale;
  };

  if (is("rgb") || is("rgba")) {
    relative(Space::Srgb, "r", "g", "b", 255);
    if (!parseComponents(c, context, rel, true, p)) return false;
    for (size_t i = 0; i < 3; ++i) {
      if (!isPlain(p.c[i]) || (p.legacy && p.c[i].kind != p.c[0].kind)) return false;
      out.c[i] = std::clamp(scaled(p.c[i], 255) / 255, 0.0, 1.0);
    }
    out.space = Space::Srgb;
    out.none = p.none;
    out.alpha = p.alpha;
    plain = p.none == 0 && !rel.on;
    return true;
  }
  if (is("hsl") || is("hsla") || is("hwb")) {
    const bool hwb = is("hwb");
    if (hwb) {
      relative(Space::Hwb, "h", "w", "b", 1);
    } else {
      relative(Space::Hsl, "h", "s", "l", 1);
    }
    if (!parseComponents(c, context, rel, !hwb, p) || !isHueKind(p.c[0])) return false;
    for (int i = 0; i < 2; ++i) {
      const Component& x = p.c[i + 1];
      if (!isPlain(x) || (p.legacy && x.kind != Kind::Percent)) return false;
    }
    out.space = hwb ? Space::Hwb : Space::Hsl;
    out.c[0] = normalizeHue(p.c[0].value);
    out.c[1] = std::clamp(scaled(p.c[1], 100), 0.0, 100.0);
    out.c[2] = std::clamp(scaled(p.c[2], 100), 0.0, 100.0);
    out.none = p.none;
    out.alpha = p.alpha;
    plain = p.none == 0 && !rel.on;
    return true;
  }
  const bool ok = is("oklab") || is("oklch");
  if (ok || is("lab") || is("lch")) {
    const bool polar = is("oklch") || is("lch");
    if (ok) {
      relative(polar ? Space::Oklch : Space::Oklab, "l", polar ? "c" : "a", polar ? "h" : "b", 1);
    } else {
      relative(polar ? Space::Lch : Space::Lab, "l", polar ? "c" : "a", polar ? "h" : "b", 1);
    }
    if (!parseComponents(c, context, rel, false, p) || !isPlain(p.c[0]) || !isPlain(p.c[1])) {
      return false;
    }
    const double full = ok ? 0.4 : polar ? 150 : 125;
    out.space = ok ? (polar ? Space::Oklch : Space::Oklab) : (polar ? Space::Lch : Space::Lab);
    out.c[0] = std::clamp(scaled(p.c[0], ok ? 1 : 100), 0.0, ok ? 1.0 : 100.0);
    out.c[1] = scaled(p.c[1], full);
    if (polar) {
      if (!isHueKind(p.c[2])) return false;
      out.c[1] = std::max(out.c[1], 0.0);
      out.c[2] = normalizeHue(p.c[2].value);
    } else {
      if (!isPlain(p.c[2])) return false;
      out.c[2] = scaled(p.c[2], full);
    }
    out.none = p.none;
    out.alpha = p.alpha;
    return true;
  }
  if (is("color")) {
    if (c.done() || !c.peek()->is(TokenType::Ident)) return false;
    const std::string space = toAsciiLower(c.peek()->text);
    c.next();
    Space target;
    if (space == "srgb") {
      target = Space::Srgb;
    } else if (space == "srgb-linear") {
      target = Space::SrgbLinear;
    } else if (space == "display-p3") {
      target = Space::DisplayP3;
    } else if (space == "xyz" || space == "xyz-d65") {
      target = Space::XyzD65;
    } else if (space == "xyz-d50") {
      target = Space::XyzD50;
    } else {
      return false;
    }
    if (target == Space::XyzD65 || target == Space::XyzD50) {
      relative(target, "x", "y", "z", 1);
    } else {
      relative(target, "r", "g", "b", 1);
    }
    if (!parseComponents(c, context, rel, false, p)) return false;
    for (size_t i = 0; i < 3; ++i) {
      if (!isPlain(p.c[i])) return false;
      out.c[i] = scaled(p.c[i], 1);
    }
    out.space = target;
    out.none = p.none;
    out.alpha = p.alpha;
    return true;
  }
  return false;
}

// 0 if there is none.
uint8_t indexOfName(std::string_view name) {
  const std::string lower = toAsciiLower(name);
  if (lower == "transparent") return kTransparent;
  const auto it = std::lower_bound(std::begin(kNamed), std::end(kNamed), lower, [](const Named& n, const std::string& s) { return n.name < s; });
  return it != std::end(kNamed) && it->name == lower ? static_cast<uint8_t>(it - std::begin(kNamed) + 1) : 0;
}

bool parseColorAt(Reader& c, ParseContext& context, int depth, Value& out);

bool parseColorMix(Reader c, ParseContext& context, int depth, gfx::Color& out) {
  if (!c.consumeIdent("in") || c.done() || !c.peek()->is(TokenType::Ident)) return false;
  const std::string space = toAsciiLower(c.peek()->text);
  c.next();
  // Only the default hue interpolation, "shorter hue", is supported.
  if (c.consumeIdent("shorter") && !c.consumeIdent("hue")) return false;

  Vec3 colors[2];
  double alpha[2];
  std::optional<double> share[2];
  for (int i = 0; i < 2; ++i) {
    if (!c.consume(TokenType::Comma)) return false;
    Value percent, color;
    if (parseNumeric(c, kPercent | kNonNegative, context, percent)) share[i] = percent.number;
    if (!parseColorAt(c, context, depth + 1, color) || color.kind != Value::Kind::Color) {
      return false;
    }
    if (!share[i] && parseNumeric(c, kPercent | kNonNegative, context, percent)) {
      share[i] = percent.number;
    }
    if (share[i] && *share[i] > 100) return false;
    colors[i] = fromColor(color.color);
    alpha[i] = color.color.a / 255.0;
  }
  if (!c.done()) return false;
  double first = share[0] ? *share[0] : share[1] ? 100 - *share[1] : 50;
  const double second = share[1] ? *share[1] : 100 - first;
  const double total = first + second;
  if (total <= 0) return false;
  first /= total;

  using Convert = Vec3 (*)(const Vec3&);
  Convert to, from;
  int hue = -1;  // index of the hue component
  const auto same = +[](const Vec3& v) { return v; };
  if (space == "srgb") {
    to = from = same;
  } else if (space == "srgb-linear" || space == "xyz" || space == "xyz-d65" ||
             space == "xyz-d50") {
    to = decode;
    from = encode;
  } else if (space == "oklab") {
    to = srgbToOklab;
    from = oklabToSrgb;
  } else if (space == "lab") {
    to = srgbToLab;
    from = labToSrgb;
  } else if (space == "oklch") {
    to = +[](const Vec3& v) { return toPolar(srgbToOklab(v)); };
    from = +[](const Vec3& v) { return oklabToSrgb(fromPolar(v)); };
    hue = 2;
  } else if (space == "lch") {
    to = +[](const Vec3& v) { return toPolar(srgbToLab(v)); };
    from = +[](const Vec3& v) { return labToSrgb(fromPolar(v)); };
    hue = 2;
  } else if (space == "hsl") {
    to = srgbToHsl;
    from = +[](const Vec3& v) { return hslToSrgb(v[0], v[1], v[2]); };
    hue = 0;
  } else {
    return false;
  }
  Vec3 a = to(colors[0]), b = to(colors[1]), mix{};
  if (hue >= 0) {
    // Greys have no hue of their own, and neither does "transparent".
    const size_t h = static_cast<size_t>(hue);
    const auto grey = [](const Vec3& v) {
      return std::max({v[0], v[1], v[2]}) - std::min({v[0], v[1], v[2]}) < 1e-6;
    };
    if (grey(colors[0])) a[h] = b[h];
    if (grey(colors[1])) b[h] = a[h];
    if (b[h] - a[h] > 180) a[h] += 360;
    if (b[h] - a[h] < -180) b[h] += 360;
  }
  const double mixed = alpha[0] * first + alpha[1] * (1 - first);
  for (size_t i = 0; i < 3; ++i) {
    if (static_cast<int>(i) == hue) {
      mix[i] = normalizeHue(a[i] * first + b[i] * (1 - first));
    } else if (mixed > 0) {
      mix[i] = (a[i] * alpha[0] * first + b[i] * alpha[1] * (1 - first)) / mixed;
    }
  }
  out = toColor(from(mix), mixed * std::min(total / 100, 1.0));
  return true;
}

bool parseHex(std::string_view s, gfx::Color& out) {
  if (s.size() != 3 && s.size() != 4 && s.size() != 6 && s.size() != 8) return false;
  uint8_t digits[8];
  for (size_t i = 0; i < s.size(); ++i) {
    const char c = asciiLower(s[i]);
    if (isAsciiDigit(c)) {
      digits[i] = static_cast<uint8_t>(c - '0');
    } else if (c >= 'a' && c <= 'f') {
      digits[i] = static_cast<uint8_t>(c - 'a' + 10);
    } else {
      return false;
    }
  }
  const bool isShort = s.size() <= 4;
  uint8_t v[4] = {0, 0, 0, 255};
  for (size_t i = 0; i < s.size() / (isShort ? 1 : 2); ++i) {
    v[i] = static_cast<uint8_t>(isShort ? digits[i] * 17 : digits[2 * i] * 16 + digits[2 * i + 1]);
  }
  out = {v[0], v[1], v[2], v[3]};
  return true;
}

// Colors without '#', in quirks mode.
bool parseQuirkyHex(const Token& t, const ParseContext& context, gfx::Color& out) {
  std::string digits;
  if (t.is(TokenType::Ident)) {
    digits = t.text;
  } else if ((t.is(TokenType::Number) || t.is(TokenType::Dimension)) && t.isInteger &&
             !t.hasSign) {
    const std::string& source = context.text->source;
    size_t end = t.start;
    while (end < source.size() && isAsciiAlnum(source[end])) ++end;
    digits = source.substr(t.start, end - t.start);
    if (digits.size() < 6) digits.insert(0, 6 - digits.size(), '0');
  }
  return (digits.size() == 3 || digits.size() == 6) && parseHex(digits, out);
}

bool parseColorAt(Reader& c, ParseContext& context, int depth, Value& out) {
  uint8_t name = 0;
  if (c.done()) return false;
  const Token& t = *c.peek();
  gfx::Color color;
  if (t.is(TokenType::Hash)) {
    if (!parseHex(t.text, color)) return false;
  } else if (t.is(TokenType::Function)) {
    if (depth > 8) return false;
    if (isFunction(t, "color-mix")) {
      if (!parseColorMix(Reader(c.contents()), context, depth, color)) return false;
    } else if (isFunction(t, "light-dark")) {
      // There is only a light scheme.
      Reader inside(c.contents());
      Value light, dark;
      if (!parseColorAt(inside, context, depth + 1, light) || !inside.consume(TokenType::Comma) ||
          !parseColorAt(inside, context, depth + 1, dark) || !inside.done()) {
        return false;
      }
      out = light;
      c.next();
      return true;
    } else {
      ColorData data;
      bool plain = false;
      if (!parseColorFunction(t.text, Reader(c.contents()), context, depth, data, plain)) return false;
      color = toRgba(data);
      if (!plain) {
        auto extra = std::make_shared<ValueData>();
        extra->color = std::make_shared<const ColorData>(data);
        out = Value::ofColor(color);
        out.data = std::move(extra);
        c.next();
        return true;
      }
    }
  } else if (isIdent(t, "currentcolor")) {
    out = Value();
    out.kind = Value::Kind::CurrentColor;
    c.next();
    return true;
  } else if (const auto named = t.is(TokenType::Ident) ? namedColor(t.text) : std::nullopt) {
    color = *named;
    name = indexOfName(t.text);
  } else if (depth == 0 && context.allowQuirks && parseQuirkyHex(t, context, color)) {
    context.quirkUsed = true;
  } else {
    return false;
  }
  out = Value::ofColor(color);
  out.keyword = name;
  c.next();
  return true;
}

}  // namespace

std::string_view colorName(uint8_t n) { return n == kTransparent ? "transparent" : n > 0 && n <= std::size(kNamed) ? kNamed[n - 1].name : ""; }

std::optional<gfx::Color> namedColor(std::string_view name) {
  if (name.size() > 24) return std::nullopt;
  const std::string lower = toAsciiLower(name);
  const auto it = std::lower_bound(std::begin(kNamed), std::end(kNamed), lower,
                                   [](const Named& n, const std::string& s) { return n.name < s; });
  if (it != std::end(kNamed) && it->name == lower) return gfx::Color::rgb(it->rgb);
  if (lower == "transparent") return gfx::Color{0, 0, 0, 0};
  for (const Named& n : kSystem) {
    if (n.name == lower) return gfx::Color::rgb(n.rgb);
  }
  return std::nullopt;
}

bool parseColor(Reader& c, ParseContext& context, Value& out) {
  return parseColorAt(c, context, 0, out);
}

gfx::Color toRgba(const ColorData& d) {
  return toColor(srgbOf(d), d.none & 8 ? 0 : d.alpha);
}

}  // namespace twb::css
