#pragma once

#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "base/atom.h"
#include "css/style.h"
#include "css/style_engine.h"
#include "css/tokenizer.h"

namespace twb::css {

enum class Unit : uint8_t { Number, Px, Percent, Em, Rem, Vw, Vh, Vmin, Vmax, Deg, Ms };

// What relative units refer to.
struct LengthContext {
  float em = 16, rem = 16;
  Viewport viewport;
  // Set where percentages are of something known to the cascade.
  std::optional<float> percentBase;
};

// One step of a calc() expression in postfix order. A value on the evaluation
// stack is a number, or a sum of pixels and a percentage.
struct CalcOp {
  enum class Code : uint8_t {
    Push, Add, Subtract, Multiply, Divide, Min, Max, Abs, Sign, RoundNearest, RoundUp, RoundDown,
    RoundToZero, Mod, Rem, Sin, Cos, Tan, Asin, Acos, Atan, Atan2, Pow, Sqrt, Hypot, Log, Exp
  } code = Code::Push;
  Unit unit = Unit::Number;
  double number = 0;
};

struct ContentPart {
  enum class Kind : uint8_t { String, Attribute, OpenQuote, CloseQuote, Image, Counter, Counters } kind;
  std::string text;  // the string, the attribute's or counter's name, or a URL
  std::string separator = {};
  ListStyleType style = ListStyleType::Decimal;
};

enum class Prop : uint16_t;

// A declaration's value as written, for what only gets its meaning at computed
// value time: custom properties, and anything with var() or env().
struct RawValue : std::enable_shared_from_this<RawValue> {
  TokenList list;
  bool hasReferences = false;
  Prop property{};  // the declared property, perhaps a shorthand
  Atom name;        // of a custom property
};

struct GridData;  // see grid_values.h
struct Term;      // see terms.h

// A colour where gfx::Color would lose something: another space, channels outside
// sRGB, or `none`. Plain rgb() and hsl() colours are only gfx::Color.
struct ColorData {
  // The RGB spaces come first, and the XYZ ones after them, as color() takes them.
  enum class Space : uint8_t {
    Srgb, SrgbLinear, DisplayP3, DisplayP3Linear, A98Rgb, Rec2020, ProPhotoRgb, XyzD50, XyzD65,
    Hsl, Hwb, Lab, Lch, Oklab, Oklch
  };
  Space space = Space::Srgb;
  // As written: sRGB from 0 to 1, hue in degrees, hsl and hwb saturation and
  // lightness from 0 to 100, lab and oklab from their own ranges.
  double c[3] = {};
  double alpha = 1;
  uint8_t none = 0;  // bit i for channel i, bit 3 for the alpha
  bool operator==(const ColorData&) const = default;
};

// The colour that currentcolor stands for, where it is known.
struct CurrentColorValue {
  gfx::Color color;
  std::shared_ptr<const ColorData> data;  // if `color` is not plain sRGB
};

struct ValueData {
  std::vector<CalcOp> calc;
  std::vector<std::string> strings;  // font families, or one URL
  std::vector<ContentPart> content;
  std::vector<double> numbers;
  std::shared_ptr<const GridData> grid;
  std::shared_ptr<const std::vector<Term>> terms;
  std::shared_ptr<const ColorData> color;  // of a colour that gfx::Color cannot hold
  std::string text;  // of a colour that is not written as its colour: color-mix() and the like
  // A colour that needs the colour of the element, or lengths, when it is used: its tokens.
  bool deferred = false;
  TokenList tokens;
};

// A specified value.
struct Value {
  enum class Kind : uint8_t { Keyword, Numeric, Calc, Color, CurrentColor, Data, Terms } kind =
      Kind::Keyword;
  uint8_t keyword = 0;  // usually the value of the ComputedStyle field's enum
  Unit unit = Unit::Number;
  bool nonNegative = false;  // Calc: the result is clamped
  gfx::Color color;
  double number = 0;
  std::shared_ptr<const ValueData> data;

  static Value ofKeyword(uint8_t k) {
    Value v;
    v.keyword = k;
    return v;
  }
  template <typename E>
    requires std::is_enum_v<E>
  static Value ofKeyword(E e) {
    return ofKeyword(static_cast<uint8_t>(e));
  }
  static Value numeric(double n, Unit u) {
    Value v;
    v.kind = Kind::Numeric;
    v.number = n;
    v.unit = u;
    return v;
  }
  static Value ofColor(gfx::Color c) {
    Value v;
    v.kind = Kind::Color;
    v.color = c;
    return v;
  }
  bool isNumber() const { return kind == Kind::Numeric && unit == Unit::Number; }
};

// The channel keywords of a relative colour, for the calc() of its channels.
struct ChannelNames {
  std::string_view names[4];  // the last is alpha
  double values[4] = {};
};

struct ParseContext {
  const UrlResolver* resolve = nullptr;  // null if URLs were already resolved
  std::shared_ptr<const TokenText> text;  // of the tokens
  // Quirks mode is a property of the document, not of the sheet, so values that
  // only parse there are accepted but reported.
  bool allowQuirks = false;
  bool allowsThreePartPlaces = false;  // as only backgrounds do
  bool quirkUsed = false;
  bool allowsUnitless = false;  // lengths in the attributes of SVG are pixels
  bool ua = false;  // the built-in stylesheet has a few private keywords
  const ChannelNames* channels = nullptr;  // set in the channels of a relative colour
  // Colours: what currentcolor and lengths are, where they are known; and whether
  // a colour is being parsed, and found something that is only known when used.
  const CurrentColorValue* current = nullptr;
  const LengthContext* lengths = nullptr;
  bool deferring = false;
  bool deferred = false;
};

enum NumericFlags : unsigned {
  kNumber = 1,
  kLength = 2,
  kPercent = 4,
  kNonNegative = 8,
  kQuirkyLength = 16,  // unitless in quirks mode
  kAngle = 32,         // in degrees
  kTime = 64,          // in milliseconds
};

// These consume from the cursor only on success.
bool parseNumeric(Reader& c, unsigned flags, ParseContext& context, Value& out);
bool parseColor(Reader& c, ParseContext& context, Value& out);
// A colour parsed when it is used, with the colour of the element and its lengths.
Value resolveColor(const Value& v, const CurrentColorValue& current, const LengthContext& lengths);
// The sRGB colour that a colour in any space is painted with.
gfx::Color toRgba(const ColorData& color);
// Colours mixed in oklab, as interpolation does when either is not plain sRGB: `da` and `db` are
// their colours if they have one. Weights `wa` and `wb`; `none` is carried over and alpha
// premultiplied. Nothing if both are plain sRGB, which are mixed as before.
std::optional<ColorData> mixInOklab(gfx::Color a, const ColorData* da, gfx::Color b, const ColorData* db, double wa, double wb);
// url() in both forms. Gives the resolved URL, empty if it is to be ignored.
bool parseUrl(Reader& c, const ParseContext& context, std::string& out);

// For Numeric and Calc values.
Length toLength(const Value& v, const LengthContext& context);
double toNumber(const Value& v);
// How many pixels, degrees or milliseconds it has, or 1 if it is relative to something.
double unitFactor(std::string_view unit);
// Within the range where float still holds whole pixels, and never NaN.
float finite(double v);

std::optional<gfx::Color> namedColor(std::string_view name);
// Of a value that is a colour: the name that it was written with, or "".
std::string_view colorName(uint8_t keyword);
// A colour as it is written: its text if it has one, else its colour in the usual form.
std::string colorText(const Value& v);

}  // namespace twb::css
