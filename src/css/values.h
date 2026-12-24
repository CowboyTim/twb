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

enum class Unit : uint8_t { Number, Px, Percent, Em, Rem, Vw, Vh, Vmin, Vmax };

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
    RoundToZero, Mod, Rem
  } code = Code::Push;
  Unit unit = Unit::Number;
  double number = 0;
};

struct ContentPart {
  enum class Kind : uint8_t { String, Attribute, OpenQuote, CloseQuote } kind;
  std::string text;  // the string, or the attribute's name
};

enum class Prop : uint8_t;

// A declaration's value as written, for what only gets its meaning at computed
// value time: custom properties, and anything with var() or env().
struct RawValue : std::enable_shared_from_this<RawValue> {
  TokenList list;
  bool hasReferences = false;
  Prop property{};  // the declared property, perhaps a shorthand
  Atom name;        // of a custom property
};

struct GridData;  // see grid_values.h

struct ValueData {
  std::vector<CalcOp> calc;
  std::vector<std::string> strings;  // font families, or one URL
  std::vector<ContentPart> content;
  std::vector<double> numbers;
  std::shared_ptr<const GridData> grid;
};

// A specified value.
struct Value {
  enum class Kind : uint8_t { Keyword, Numeric, Calc, Color, CurrentColor, Data } kind =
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

struct ParseContext {
  const UrlResolver* resolve = nullptr;  // null if URLs were already resolved
  std::shared_ptr<const TokenText> text;  // of the tokens
  // Quirks mode is a property of the document, not of the sheet, so values that
  // only parse there are accepted but reported.
  bool allowQuirks = false;
  bool quirkUsed = false;
  bool ua = false;  // the built-in stylesheet has a few private keywords
};

enum NumericFlags : unsigned {
  kNumber = 1,
  kLength = 2,
  kPercent = 4,
  kNonNegative = 8,
  kQuirkyLength = 16,  // unitless in quirks mode
};

// These consume from the cursor only on success.
bool parseNumeric(Reader& c, unsigned flags, ParseContext& context, Value& out);
bool parseColor(Reader& c, ParseContext& context, Value& out);
// url() in both forms. Gives the resolved URL, empty if it is to be ignored.
bool parseUrl(Reader& c, const ParseContext& context, std::string& out);

// For Numeric and Calc values.
Length toLength(const Value& v, const LengthContext& context);
double toNumber(const Value& v);
// Within the range where float still holds whole pixels, and never NaN.
float finite(double v);

std::optional<gfx::Color> namedColor(std::string_view name);

}  // namespace twb::css
