#include <algorithm>
#include <array>
#include <cmath>
#include <numbers>

#include "base/strings.h"
#include "css/serialize.h"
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
  ChannelNames channels;
  uint8_t none = 0;  // bit i where the origin's channel i is `none`, bit 3 for the alpha
};

bool parseComponent(Reader& c, ParseContext& context, const Relative& rel, Component& out) {
  if (c.consumeIdent("none")) {
    out = {};
    return true;
  }
  if (rel.on && !c.done() && c.peek()->is(TokenType::Ident)) {
    for (size_t i = 0; i < 4; ++i) {
      if (equalsIgnoreAsciiCase(c.peek()->text, rel.channels.names[i])) {
        // A channel that is `none` in the origin stays `none` in the same space.
        out = rel.none >> i & 1 ? Component{} : Component{rel.channels.values[i], Component::Kind::Number};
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
  // calc() in the channels may name the channels of the origin.
  const ChannelNames* outer = context.channels;
  context.channels = rel.on ? &rel.channels : nullptr;
  Value v;
  const bool parsed = parseNumeric(c, kNumber, context, v) || parseNumeric(c, kPercent, context, v);
  // An angle from calc(), as the hue of hsl() and hwb(), is in degrees.
  const bool angle = !parsed && parseNumeric(c, kAngle, context, v);
  context.channels = outer;
  if (!parsed && !angle) return false;
  out = {v.number, angle ? Component::Kind::Angle : v.unit == Unit::Percent ? Component::Kind::Percent : Component::Kind::Number};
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
  std::string text[4];  // as written, for a relative colour
};

// A part of a relative colour as it is written: numbers and percentages as they are read.
std::string partText(Tokens t) {
  t = trimSpace(t);
  if (t.size() == 1 && t[0].is(TokenType::Number)) return serialize(t[0].number);
  if (t.size() == 1 && t[0].is(TokenType::Percentage)) return serialize(t[0].number) + "%";
  if (t.size() == 1 && t[0].is(TokenType::Ident)) return toAsciiLower(t[0].text);
  return serializeTokens(t);
}

bool parseComponents(Reader& c, ParseContext& context, const Relative& rel, bool allowLegacy, Components& out) {
  for (int i = 0; i < 3; ++i) {
    if (i == 1 && allowLegacy) out.legacy = c.consume(TokenType::Comma);
    if (i == 2 && out.legacy && !c.consume(TokenType::Comma)) return false;
    const Tokens before = c.rest();
    if (!parseComponent(c, context, rel, out.c[i])) return false;
    if (rel.on) out.text[i] = partText(before.subspan(0, before.size() - c.rest().size()));
    if (out.c[i].kind == Component::Kind::None) out.none |= uint8_t(1 << i);
  }
  if (out.legacy) {
    for (const Component& x : out.c) {
      if (x.kind == Component::Kind::None) return false;
    }
  }
  if (c.done()) {
    // A relative colour without an alpha of its own takes the alpha of its origin.
    if (rel.on) {
      out.alpha = rel.channels.values[3];
      out.none |= rel.none & 8;
    }
    return true;
  }
  if (!(out.legacy ? c.consume(TokenType::Comma) : c.consumeDelim('/'))) return false;
  Component alpha;
  const Tokens before = c.rest();
  if (!parseComponent(c, context, rel, alpha) || alpha.kind == Component::Kind::Angle || !c.done()) {
    return false;
  }
  if (rel.on) out.text[3] = partText(before.subspan(0, before.size() - c.rest().size()));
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

constexpr double kA98ToXyz[3][3] = {{0.5767309, 0.1855540, 0.1881852},
                                    {0.2973769, 0.6273491, 0.0752741},
                                    {0.0270343, 0.0706872, 0.9911085}};
constexpr double kRec2020ToXyz[3][3] = {{0.6369580, 0.1446169, 0.1688810},
                                        {0.2627002, 0.6779981, 0.0593017},
                                        {0.0000000, 0.0280727, 1.0609851}};
// ProPhoto RGB has the D50 white, so it is adapted to D65 with the matrix above.
constexpr double kProPhotoToXyzD50[3][3] = {{0.7977604, 0.1351917, 0.0313534},
                                            {0.2880746, 0.7118432, 0.0000822},
                                            {0.0000000, 0.0000000, 0.8251046}};
constexpr double kRec2020Alpha = 1.09929682680944, kRec2020Beta = 0.018053968510807;

// From linear light of an RGB space to XYZ with the D65 white.
void linearToXyzMatrix(ColorData::Space s, double (&m)[3][3]) {
  using Space = ColorData::Space;
  if (s == Space::ProPhotoRgb) {
    for (size_t i = 0; i < 3; ++i) {
      for (size_t j = 0; j < 3; ++j) {
        m[i][j] = kD50ToD65[i][0] * kProPhotoToXyzD50[0][j] + kD50ToD65[i][1] * kProPhotoToXyzD50[1][j] +
                  kD50ToD65[i][2] * kProPhotoToXyzD50[2][j];
      }
    }
    return;
  }
  const double(*src)[3] = kLinearToXyz;
  if (s == Space::DisplayP3 || s == Space::DisplayP3Linear) src = kP3ToXyz;
  if (s == Space::A98Rgb) src = kA98ToXyz;
  if (s == Space::Rec2020) src = kRec2020ToXyz;
  for (size_t i = 0; i < 3; ++i) {
    for (size_t j = 0; j < 3; ++j) m[i][j] = src[i][j];
  }
}
Vec3 linearToXyz(ColorData::Space s, const Vec3& v) {
  double m[3][3];
  linearToXyzMatrix(s, m);
  return multiply(m, v);
}
Vec3 xyzToLinear(ColorData::Space s, const Vec3& xyz) {
  double m[3][3], inverse[3][3];
  linearToXyzMatrix(s, m);
  invert3(m, inverse);
  return multiply(inverse, xyz);
}

double a98Decode(double v) { return std::copysign(std::pow(std::abs(v), 563.0 / 256), v); }
double a98Encode(double v) { return std::copysign(std::pow(std::abs(v), 256.0 / 563), v); }
double rec2020Decode(double v) {
  const double a = std::abs(v);
  return a < 4.5 * kRec2020Beta ? v / 4.5 : std::copysign(std::pow((a + kRec2020Alpha - 1) / kRec2020Alpha, 1 / 0.45), v);
}
double rec2020Encode(double v) {
  const double a = std::abs(v);
  return a < kRec2020Beta ? 4.5 * v : std::copysign(kRec2020Alpha * std::pow(a, 0.45) - (kRec2020Alpha - 1), v);
}
double proPhotoDecode(double v) {
  const double a = std::abs(v);
  return a < 16.0 / 512 ? v / 16 : std::copysign(std::pow(a, 1.8), v);
}
double proPhotoEncode(double v) {
  const double a = std::abs(v);
  return a >= 1.0 / 512 ? std::copysign(std::pow(a, 1 / 1.8), v) : 16 * v;
}
Vec3 eachOf(const Vec3& v, double (*f)(double)) { return {f(v[0]), f(v[1]), f(v[2])}; }

// The transfer functions of the RGB spaces, between their channel values and linear light.
Vec3 decodeOf(ColorData::Space s, const Vec3& v) {
  using Space = ColorData::Space;
  switch (s) {
    case Space::Srgb:
    case Space::DisplayP3: return decode(v);
    case Space::A98Rgb: return eachOf(v, a98Decode);
    case Space::Rec2020: return eachOf(v, rec2020Decode);
    case Space::ProPhotoRgb: return eachOf(v, proPhotoDecode);
    default: return v;  // the linear spaces
  }
}
Vec3 encodeOf(ColorData::Space s, const Vec3& v) {
  using Space = ColorData::Space;
  switch (s) {
    case Space::Srgb:
    case Space::DisplayP3: return encode(v);
    case Space::A98Rgb: return eachOf(v, a98Encode);
    case Space::Rec2020: return eachOf(v, rec2020Encode);
    case Space::ProPhotoRgb: return eachOf(v, proPhotoEncode);
    default: return v;
  }
}

// The channels that `space` has for the sRGB colour `srgb`, from 0 to 1, with hue in degrees.
void channelsOf(ColorData::Space space, const Vec3& srgb, double (&out)[3]) {
  using Space = ColorData::Space;
  Vec3 v{};
  const Vec3 xyz = multiply(kLinearToXyz, decode(srgb));
  switch (space) {
    case Space::Srgb: v = srgb; break;
    case Space::SrgbLinear: v = decode(srgb); break;
    case Space::DisplayP3:
    case Space::DisplayP3Linear:
    case Space::A98Rgb:
    case Space::Rec2020:
    case Space::ProPhotoRgb: v = encodeOf(space, xyzToLinear(space, xyz)); break;
    case Space::XyzD65: v = xyz; break;
    case Space::XyzD50: v = multiply(kD65ToD50, xyz); break;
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
    case Space::DisplayP3:
    case Space::DisplayP3Linear:
    case Space::A98Rgb:
    case Space::Rec2020:
    case Space::ProPhotoRgb: srgb = encode(multiply(kXyzToLinear, linearToXyz(d.space, decodeOf(d.space, v)))); break;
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

// The space that a name in color() or color-mix() stands for.
std::optional<ColorData::Space> spaceNamed(std::string_view name) {
  using Space = ColorData::Space;
  constexpr std::pair<std::string_view, Space> kSpaces[] = {
      {"srgb", Space::Srgb}, {"srgb-linear", Space::SrgbLinear}, {"display-p3", Space::DisplayP3},
      {"display-p3-linear", Space::DisplayP3Linear}, {"a98-rgb", Space::A98Rgb}, {"rec2020", Space::Rec2020},
      {"prophoto-rgb", Space::ProPhotoRgb}, {"xyz", Space::XyzD65}, {"xyz-d65", Space::XyzD65},
      {"xyz-d50", Space::XyzD50}, {"hsl", Space::Hsl}, {"hwb", Space::Hwb}, {"lab", Space::Lab},
      {"lch", Space::Lch}, {"oklab", Space::Oklab}, {"oklch", Space::Oklch}};
  for (const auto& [n, space] : kSpaces) {
    if (equalsIgnoreAsciiCase(name, n)) return space;
  }
  return std::nullopt;
}

// The relative colour as it is written, with its origin as it is.
std::string relativeText(std::string_view name, const std::string& origin, std::string_view space, const Components& p) {
  std::string text = std::string(name) + "(from " + origin;
  if (!space.empty()) text += " " + std::string(space);
  for (size_t i = 0; i < 4; ++i) {
    if (!p.text[i].empty()) text += i == 3 ? " / " + p.text[i] : " " + p.text[i];
  }
  return text + ")";
}

// The colour as written, in its own space. `plain` is set for the colours that
// gfx::Color holds exactly: legacy rgb() and hsl() without `none`.
bool parseColorFunction(std::string_view name, Reader c, ParseContext& context, int depth, ColorData& out, bool& plain,
                        std::string& text) {
  Components p;
  const auto is = [&](std::string_view s) { return equalsIgnoreAsciiCase(name, s); };
  using Kind = Component::Kind;
  using Space = ColorData::Space;
  plain = false;
  std::string originText;

  // `from` takes the colour that the channel keywords refer to.
  Relative rel;
  if (c.consumeIdent("from")) {
    Value origin;
    if (!parseColorAt(c, context, depth + 1, origin)) return false;
    originText = colorText(origin);
    // A currentcolor that is not known yet is transparent here, and the colour is worked out when used.
    if (origin.kind == Value::Kind::CurrentColor) origin = Value::ofColor(gfx::Color{});
    rel.on = true;
    // The origin's channels are taken in the space of the function, below.
    out = origin.data && origin.data->color ? *origin.data->color : ColorData{};
    if (!origin.data || !origin.data->color) {
      out.c[0] = origin.color.r / 255.0;
      out.c[1] = origin.color.g / 255.0;
      out.c[2] = origin.color.b / 255.0;
      out.alpha = origin.color.a / 255.0;
    }
    // Missing components count as zero, and the alpha of the origin is its own.
    rel.channels.values[3] = out.none & 8 ? 0 : out.alpha;
    rel.none = out.none & 8;
  }
  const Vec3 srgb = rel.on ? srgbOf(out) : Vec3{};
  // Sets the names and values of the channels of `space`, the way they are written.
  const auto relative = [&](Space space, std::string_view a, std::string_view b, std::string_view z, double scale) {
    if (!rel.on) return;
    // In the space of the origin, its channels are used as they are, `none` included.
    const bool same = out.space == space;
    double v[3];
    if (same) {
      std::copy(std::begin(out.c), std::end(out.c), v);
    } else {
      channelsOf(space, srgb, v);
    }
    rel.channels.names[0] = a;
    rel.channels.names[1] = b;
    rel.channels.names[2] = z;
    rel.channels.names[3] = "alpha";
    for (size_t i = 0; i < 3; ++i) rel.channels.values[i] = v[i] * scale;
    rel.none = (same ? out.none & 7 : 0) | (rel.none & 8);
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
    if (rel.on) text = relativeText("rgb", originText, "", p);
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
    if (rel.on && out.none == 0) {
      // Without `none`, a relative hsl() or hwb() is kept as sRGB, as rgb() is: that is its computed value.
      const Vec3 result = srgbOf(out);
      out.space = Space::Srgb;
      for (size_t i = 0; i < 3; ++i) out.c[i] = std::clamp(result[i], 0.0, 1.0);
    }
    if (rel.on) text = relativeText(hwb ? "hwb" : "hsl", originText, "", p);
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
    if (rel.on) text = relativeText(polar ? (ok ? "oklch" : "lch") : (ok ? "oklab" : "lab"), originText, "", p);
    return true;
  }
  if (is("color")) {
    if (c.done() || !c.peek()->is(TokenType::Ident)) return false;
    // Only the spaces of color() are allowed: those up to XYZ.
    const auto named = spaceNamed(c.peek()->text);
    if (!named || *named > Space::XyzD65) return false;
    const Space target = *named;
    const std::string spaceWord = toAsciiLower(c.peek()->text);
    c.next();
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
    if (rel.on) text = relativeText("color", originText, spaceWord, p);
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

// Whether the hue of a colour in `space` makes no difference to it, so that it can be replaced.
bool powerlessHue(ColorData::Space s, const double (&c)[3], uint8_t none) {
  using Space = ColorData::Space;
  switch (s) {
    case Space::Hsl: return !(none >> 1 & 1) && c[1] == 0;
    case Space::Hwb: return !(none >> 1 & 1) && !(none >> 2 & 1) && c[1] + c[2] >= 100;
    case Space::Lch:
    case Space::Oklch: return !(none >> 1 & 1) && std::abs(c[1]) < 1e-6;
    default: return false;
  }
}

// The index of the hue channel of `space`, or -1.
int hueIndex(ColorData::Space s) {
  using Space = ColorData::Space;
  return s == Space::Hsl || s == Space::Hwb ? 0 : s == Space::Lch || s == Space::Oklch ? 2 : -1;
}

enum class HueMethod : uint8_t { Shorter, Longer, Increasing, Decreasing };

std::optional<HueMethod> hueMethodNamed(std::string_view name) {
  constexpr std::pair<std::string_view, HueMethod> kMethods[] = {{"shorter", HueMethod::Shorter},
                                                                 {"longer", HueMethod::Longer},
                                                                 {"increasing", HueMethod::Increasing},
                                                                 {"decreasing", HueMethod::Decreasing}};
  for (const auto& [n, method] : kMethods) {
    if (equalsIgnoreAsciiCase(name, n)) return method;
  }
  return std::nullopt;
}

// Moves the hue of `a` or `b` by a turn, so that the mix goes the way that `method` says.
void adjustHues(HueMethod method, double& a, double& b) {
  const double d = b - a;
  switch (method) {
    case HueMethod::Shorter:
      if (d > 180) a += 360;
      if (d < -180) b += 360;
      break;
    case HueMethod::Longer:
      if (d > 0 && d < 180) a += 360;
      if (d <= 0 && d > -180) b += 360;
      break;
    case HueMethod::Increasing:
      if (d < 0) b += 360;
      break;
    case HueMethod::Decreasing:
      if (d > 0) a += 360;
      break;
  }
}

// One colour of color-mix() with its percentage, if it has one.
struct MixItem {
  Value color;
  std::optional<double> share;
};

bool parseMixItem(Reader& c, ParseContext& context, int depth, MixItem& out) {
  Value percent;
  if (parseNumeric(c, kPercent | kNonNegative, context, percent)) out.share = percent.number;
  if (!parseColorAt(c, context, depth + 1, out.color)) return false;
  if (!out.share && parseNumeric(c, kPercent | kNonNegative, context, percent)) out.share = percent.number;
  return !out.share || *out.share <= 100;
}

// The sRGB colour of a colour value, from 0 to 1 and not clamped.
Vec3 srgbOfValue(const Value& v) { return v.data && v.data->color ? srgbOf(*v.data->color) : fromColor(v.color); }

// What a channel of a space is, for carrying over a missing component to another space (css-color-4,
// "Interpolating with Missing Components"): only the analogous channels carry over.
enum class Part : uint8_t { Other, Lightness, A, B, Chroma, Hue, Red, Green, Blue, X, Y, Z };

Part partOf(ColorData::Space space, int channel) {
  using Space = ColorData::Space;
  constexpr Part kRgb[] = {Part::Red, Part::Green, Part::Blue};
  constexpr Part kXyz[] = {Part::X, Part::Y, Part::Z};
  constexpr Part kHsl[] = {Part::Hue, Part::Chroma, Part::Lightness};  // saturation is a chroma
  constexpr Part kHwb[] = {Part::Hue, Part::Other, Part::Other};
  constexpr Part kLab[] = {Part::Lightness, Part::A, Part::B};
  constexpr Part kLch[] = {Part::Lightness, Part::Chroma, Part::Hue};
  const Part* parts = nullptr;
  switch (space) {
    case Space::Srgb:
    case Space::SrgbLinear:
    case Space::DisplayP3:
    case Space::DisplayP3Linear:
    case Space::A98Rgb:
    case Space::Rec2020:
    case Space::ProPhotoRgb: parts = kRgb; break;
    case Space::XyzD50:
    case Space::XyzD65: parts = kXyz; break;
    case Space::Hsl: parts = kHsl; break;
    case Space::Hwb: parts = kHwb; break;
    case Space::Lab:
    case Space::Oklab: parts = kLab; break;
    case Space::Lch:
    case Space::Oklch: parts = kLch; break;
  }
  return channel >= 0 && channel < 3 ? parts[channel] : Part::Other;
}

// The colour of a colour value in `space`, from 0 to 1 per channel, with what it has of `none`.
void channelsIn(const Value& v, ColorData::Space space, double (&c)[3], double& alpha, uint8_t& none) {
  if (v.data && v.data->color && v.data->color->space == space) {
    std::copy(std::begin(v.data->color->c), std::end(v.data->color->c), c);
    alpha = v.data->color->alpha;
    none = v.data->color->none;
    return;
  }
  double channels[3];
  channelsOf(space, srgbOfValue(v), channels);
  std::copy(std::begin(channels), std::end(channels), c);
  alpha = v.data && v.data->color ? v.data->color->alpha : v.color.a / 255.0;
  // Of the channels that are analogous to one of `space`.
  none = 0;
  if (v.data && v.data->color) {
    const ColorData& from = *v.data->color;
    for (int j = 0; j < 3; ++j) {
      for (int k = 0; k < 3; ++k) {
        if (partOf(space, j) != Part::Other && partOf(space, j) == partOf(from.space, k) && (from.none >> k & 1)) none |= 1 << j;
      }
    }
    if (from.none & 8) none |= 8;
  }
}

// color-mix(). The colour keeps its space, and its text is what the function is written as.
bool parseColorMix(Reader c, ParseContext& context, int depth, Value& out) {
  using Space = ColorData::Space;
  Space space = Space::Oklab;  // without `in`
  HueMethod method = HueMethod::Shorter;
  std::string spaceText;
  const bool inSpace = c.consumeIdent("in");
  if (inSpace) {
    if (c.done() || !c.peek()->is(TokenType::Ident)) return false;
    const auto named = spaceNamed(c.peek()->text);
    if (!named) return false;
    space = *named;
    spaceText = toAsciiLower(c.peek()->text);
    c.next();
    if (!c.done() && c.peek()->is(TokenType::Ident)) {
      if (const auto m = hueMethodNamed(c.peek()->text)) {
        // Only the spaces with a hue have a way to go round.
        if (hueIndex(space) < 0) return false;
        method = *m;
        c.next();
        if (!c.consumeIdent("hue")) return false;
      }
    }
    if (!c.consume(TokenType::Comma)) return false;
  }
  MixItem items[2];
  if (!parseMixItem(c, context, depth, items[0])) return false;
  // One colour alone is the colour itself: it is mixed with nothing.
  const bool single = c.done();
  if (single) {
    items[1] = items[0];
  } else if (!c.consume(TokenType::Comma) || !parseMixItem(c, context, depth, items[1]) || !c.done()) {
    return false;
  }
  // Percentages that are not given are what the other one leaves.
  double first = items[0].share ? *items[0].share : items[1].share ? 100 - *items[1].share : 50;
  double second = items[1].share ? *items[1].share : 100 - first;
  if (single) {
    first = items[0].share ? *items[0].share : 100;
    second = 0;
  }
  const double total = first + second;
  // Nothing of either colour: they are mixed evenly, and the result is transparent.
  const double percentFirst = first, percentSecond = second;
  first = total > 0 ? first / total : 0.5;

  double a[3] = {}, b[3] = {};
  double alphaA = 1, alphaB = 1;
  uint8_t noneA = 0, noneB = 0;
  channelsIn(items[0].color, space, a, alphaA, noneA);
  channelsIn(items[1].color, space, b, alphaB, noneB);
  // A missing alpha takes the alpha of the other colour.
  if (noneA & 8 && !(noneB & 8)) alphaA = alphaB;
  if (noneB & 8 && !(noneA & 8)) alphaB = alphaA;
  // A channel that is `none` in one colour takes the value of the other.
  const int hue = hueIndex(space);
  for (size_t i = 0; i < 3; ++i) {
    const bool missingA = noneA >> i & 1, missingB = noneB >> i & 1;
    if (missingA && !missingB) a[i] = b[i];
    if (missingB && !missingA) b[i] = a[i];
  }
  if (hue >= 0) {
    // A colour without a hue of its own takes the hue of the other one.
    const size_t h = static_cast<size_t>(hue);
    if (powerlessHue(space, a, noneA) && !(noneA >> h & 1)) a[h] = b[h];
    if (powerlessHue(space, b, noneB) && !(noneB >> h & 1)) b[h] = a[h];
    adjustHues(method, a[h], b[h]);
  }
  // Colours are mixed premultiplied by alpha, which is not done for hue.
  const double weightA = alphaA * first, weightB = alphaB * (1 - first);
  const double mixedAlpha = weightA + weightB;
  ColorData mix;
  mix.space = space;
  for (size_t i = 0; i < 3; ++i) {
    const bool bothNone = (noneA >> i & 1) && (noneB >> i & 1);
    if (bothNone) {
      mix.none |= uint8_t(1 << i);
    } else if (static_cast<int>(i) == hue) {
      mix.c[i] = normalizeHue(a[i] * first + b[i] * (1 - first));
    } else {
      mix.c[i] = mixedAlpha > 0 ? (a[i] * weightA + b[i] * weightB) / mixedAlpha : a[i] * first + b[i] * (1 - first);
    }
  }
  mix.alpha = mixedAlpha * std::min(total / 100, 1.0);
  // Missing in both, the alpha is missing too.
  if (noneA & 8 && noneB & 8) mix.none |= 8;
  // A legacy hsl() or hwb() that has nothing missing is an sRGB colour.
  if ((space == Space::Hsl || space == Space::Hwb) && mix.none == 0) {
    const Vec3 rgb = srgbOf(mix);
    mix.space = Space::Srgb;
    for (size_t i = 0; i < 3; ++i) mix.c[i] = rgb[i];
  }

  // As written: the spaces and percentages are the ones given, with 50% and 50% left out.
  std::string text = "color-mix(in " + (inSpace ? spaceText : std::string("oklab"));
  if (method != HueMethod::Shorter) {
    constexpr std::string_view kNames[] = {"shorter", "longer", "increasing", "decreasing"};
    text += " " + std::string(kNames[static_cast<size_t>(method)]) + " hue";
  }
  const bool shares = !(percentFirst == 50 && percentSecond == 50) && !single;
  for (int i = 0; i < (single ? 1 : 2); ++i) {
    text += ", " + colorText(items[i].color);
    if (shares) text += " " + serialize(i ? percentSecond : percentFirst) + "%";
  }
  text += ")";
  out = Value::ofColor(toRgba(mix));
  auto data = std::make_shared<ValueData>();
  data->color = std::make_shared<const ColorData>(mix);
  data->text = std::move(text);
  out.data = std::move(data);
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
      Value mix;
      if (!parseColorMix(Reader(c.contents()), context, depth, mix)) return false;
      out = std::move(mix);
      c.next();
      return true;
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
    } else if (isFunction(t, "contrast-color")) {
      // Black or white, whichever has the higher contrast with the colour.
      Reader inside(c.contents());
      Value of;
      if (!parseColorAt(inside, context, depth + 1, of) || !inside.done()) return false;
      out = Value::ofColor(gfx::Color{});  // a currentcolor not known yet is worked out when used
      if (of.kind != Value::Kind::CurrentColor) {
        const Vec3 linear = decode(srgbOfValue(of));
        const double luminance = 0.2126 * linear[0] + 0.7152 * linear[1] + 0.0722 * linear[2];
        out = Value::ofColor(luminance > 0.179 ? gfx::Color{0, 0, 0, 255} : gfx::Color{255, 255, 255, 255});
      }
      auto data = std::make_shared<ValueData>();
      data->text = "contrast-color(" + colorText(of) + ")";
      out.data = std::move(data);
      c.next();
      return true;
    } else if (isFunction(t, "alpha")) {
      // alpha(from <color> / <alpha>): the colour in its own space, with its alpha changed.
      Reader inside(c.contents());
      if (!inside.consumeIdent("from")) return false;
      Value origin;
      if (!parseColorAt(inside, context, depth + 1, origin) || !inside.consumeDelim('/')) return false;
      // As written, before a currentcolor that is not known yet is made transparent below.
      const std::string originText = colorText(origin);
      // A currentcolor not known yet is transparent here, and the colour is worked out when used.
      if (origin.kind == Value::Kind::CurrentColor) origin = Value::ofColor(gfx::Color{});
      ColorData data;
      if (origin.data && origin.data->color) {
        data = *origin.data->color;
      } else {
        data.c[0] = origin.color.r / 255.0;
        data.c[1] = origin.color.g / 255.0;
        data.c[2] = origin.color.b / 255.0;
        data.alpha = origin.color.a / 255.0;
      }
      // Only the alpha is a channel here; the origin's alpha is what `alpha` means.
      Relative rel;
      rel.on = true;
      rel.channels.names[3] = "alpha";
      rel.channels.values[3] = data.none & 8 ? 0 : data.alpha;
      rel.none = data.none & 8;
      Component alpha;
      const Tokens before = inside.rest();
      if (!parseComponent(inside, context, rel, alpha) || alpha.kind == Component::Kind::Angle || !inside.done()) return false;
      const std::string alphaText = partText(before.subspan(0, before.size() - inside.rest().size()));
      if (alpha.kind == Component::Kind::None) {
        data.none |= 8;
      } else {
        data.none &= static_cast<uint8_t>(~8);
        data.alpha = std::clamp(scaled(alpha, 1), 0.0, 1.0);
      }
      auto extra = std::make_shared<ValueData>();
      extra->color = std::make_shared<const ColorData>(data);
      extra->text = "alpha(from " + originText + " / " + alphaText + ")";
      out = Value::ofColor(toRgba(data));
      out.data = std::move(extra);
      c.next();
      return true;
    } else {
      ColorData data;
      bool plain = false;
      std::string text;
      if (!parseColorFunction(t.text, Reader(c.contents()), context, depth, data, plain, text)) return false;
      color = toRgba(data);
      if (!plain) {
        auto extra = std::make_shared<ValueData>();
        extra->color = std::make_shared<const ColorData>(data);
        extra->text = std::move(text);
        out = Value::ofColor(color);
        out.data = std::move(extra);
        c.next();
        return true;
      }
    }
  } else if (isIdent(t, "currentcolor")) {
    if (context.current) {
      out = Value::ofColor(context.current->color);
      if (context.current->data) {
        auto extra = std::make_shared<ValueData>();
        extra->color = context.current->data;
        out.data = std::move(extra);
      }
      c.next();
      return true;
    }
    // Inside a function it is known only when the colour is used.
    if (depth > 0) context.deferred = true;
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

std::string colorText(const Value& v) {
  if (v.kind == Value::Kind::CurrentColor) return "currentcolor";
  if (v.data && !v.data->text.empty()) return v.data->text;
  if (v.data && v.data->color) return serialize(*v.data->color);
  return v.keyword ? std::string(colorName(v.keyword)) : serialize(v.color);
}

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
  const bool outerDeferred = context.deferred, outerDeferring = context.deferring;
  context.deferred = false;
  context.deferring = true;
  const Tokens before = c.rest();
  const bool ok = parseColorAt(c, context, 0, out);
  if (ok && context.deferred) {
    // Kept as written, to be worked out when it is used.
    const Tokens used = trimSpace(before.subspan(0, before.size() - c.rest().size()));
    auto data = std::make_shared<ValueData>();
    if (out.data) *data = *out.data;
    data->deferred = true;
    // Tokenized again, so that they own their text: `used` may point into text that is gone by then.
    data->tokens = tokenize(serializeTokens(used));
    // A light-dark() is written as it is, not as its light colour.
    if (data->text.empty() || (!used.empty() && isFunction(used[0], "light-dark"))) data->text = serializeTokens(used);
    out.kind = Value::Kind::Color;
    out.data = std::move(data);
  }
  context.deferred = outerDeferred;
  context.deferring = outerDeferring;
  return ok;
}

Value resolveColor(const Value& v, const CurrentColorValue& current, const LengthContext& lengths) {
  ParseContext context;
  context.current = &current;
  context.lengths = &lengths;
  Reader c(v.data->tokens.tokens);
  Value out;
  if (!parseColor(c, context, out) || context.deferred || !c.done()) return Value::ofColor(gfx::Color{});
  return out;
}

gfx::Color toRgba(const ColorData& d) {
  return toColor(srgbOf(d), d.none & 8 ? 0 : d.alpha);
}

std::optional<ColorData> mixInOklab(gfx::Color a, const ColorData* da, gfx::Color b, const ColorData* db, double wa, double wb) {
  if (!da && !db) return std::nullopt;
  const auto asData = [](gfx::Color c) {
    ColorData d;
    d.c[0] = c.r / 255.0;
    d.c[1] = c.g / 255.0;
    d.c[2] = c.b / 255.0;
    d.alpha = c.a / 255.0;
    return d;
  };
  const ColorData ca = da ? *da : asData(a);
  const ColorData cb = db ? *db : asData(b);
  // Of the channels of oklab, which are missing: only lightness, a and b, and alpha, are analogous.
  const auto missingOf = [](const ColorData& d) {
    constexpr Part kOklab[] = {Part::Lightness, Part::A, Part::B};
    std::array<bool, 4> out{};
    for (int i = 0; i < 3; ++i) {
      for (int k = 0; k < 3; ++k) out[i] = out[i] || (partOf(d.space, k) == kOklab[i] && (d.none >> k & 1));
    }
    out[3] = (d.none & 8) != 0;
    return out;
  };
  const auto ma = missingOf(ca), mb = missingOf(cb);
  // Lightness, a, b and alpha of each. A missing one takes the value of the other, and if both
  // are missing, the result is missing too.
  const auto parts = [](const ColorData& d) {
    const Vec3 lab = srgbToOklab(srgbOf(d));
    return std::array<double, 4>{lab[0], lab[1], lab[2], d.none & 8 ? 0.0 : d.alpha};
  };
  auto va = parts(ca), vb = parts(cb);
  uint8_t none = 0;
  for (int i = 0; i < 4; ++i) {
    const bool na = ma[i], nb = mb[i];
    if (na && nb) none |= 1 << i;
    if (na && !nb) va[i] = vb[i];
    if (nb && !na) vb[i] = va[i];
  }
  const double alpha = wa * va[3] + wb * vb[3];
  std::array<double, 4> out{};
  out[3] = alpha;
  for (int i = 0; i < 3; ++i) {
    if (none >> i & 1) continue;
    // Premultiplied by alpha, then taken out again.
    const double num = wa * va[3] * va[i] + wb * vb[3] * vb[i];
    out[i] = alpha > 0 ? num / alpha : 0;
  }
  // Lightness can overshoot when weights are beyond 0 and 1, but it stays between black and white.
  out[0] = std::clamp(out[0], 0.0, 1.0);
  ColorData r;
  r.space = ColorData::Space::Oklab;
  r.c[0] = out[0];
  r.c[1] = out[1];
  r.c[2] = out[2];
  // Rounding in the weights must not leave 0.9999999 for 1, which would be written out.
  const double clamped = std::clamp(out[3], 0.0, 1.0);
  r.alpha = std::abs(clamped - std::round(clamped)) < 1e-9 ? std::round(clamped) : clamped;
  r.none = none;
  return r;
}

}  // namespace twb::css
