#pragma once

#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "css/values.h"

// Values that are lists of words, numbers, functions and so on. Most properties that
// say how something is painted have them. What each may consist of is written down as
// a grammar, so that reading, computing, writing and animating them is the same for all.

namespace twb::css {

struct Term {
  enum class Kind : uint8_t {
    Word, Number, Length, Angle, Time, Resolution, Color, CurrentColor, Url, String, Function, Comma, Slash,
    // A place in an area. Specified: words and lengths. Computed: a length for each axis,
    // of which there is only one if `text` is "x" or "y".
    Position,
  };
  Kind kind = Kind::Word;
  Unit unit = Unit::Number;   // Length: px if computed
  bool nonNegative = false;   // of a calc()
  gfx::Color color;
  std::shared_ptr<const ColorData> colorData;  // if `color` is not plain sRGB
  // A colour worked out when it is used (see resolveDeferredColors); `text` is as written.
  std::shared_ptr<const ValueData> deferredColor;
  double number = 0;          // in pixels, degrees, milliseconds or dppx
  float percent = 0;          // is added to a computed length
  std::string text;           // the word, string, address or name; of specified numbers the unit
  std::vector<Term> parts;    // of a function or place
  std::shared_ptr<const ValueData> calc;  // of a specified length, if it depends on something

  static Term word(std::string_view s) {
    Term t;
    t.text = s;
    return t;
  }
  static Term numeric(Kind kind, double number, Unit unit = Unit::Number) {
    Term t;
    t.kind = kind;
    t.number = number;
    t.unit = unit;
    return t;
  }
  static Term length(double px, float percent = 0) {
    Term t = numeric(Kind::Length, px, Unit::Px);
    t.percent = percent;
    return t;
  }
  static Term comma() { return numeric(Kind::Comma, 0); }

  bool is(Kind k) const { return kind == k; }
  bool isWord(std::string_view s) const { return kind == Kind::Word && text == s; }
  bool isFunction(std::string_view s) const { return kind == Kind::Function && text == s; }
  // Of a computed length.
  Length toLength() const { return {false, finite(number), percent}; }
  // Colours are compared by what they are, not by where they are kept: a style computed again
  // has new ones. A deferred colour is equal to another with the same text.
  bool operator==(const Term& o) const {
    const auto same = [](const auto& x, const auto& y) { return x == y || (x && y && *x == *y); };
    return kind == o.kind && unit == o.unit && nonNegative == o.nonNegative && color == o.color &&
           same(colorData, o.colorData) && !deferredColor == !o.deferredColor && number == o.number &&
           percent == o.percent && text == o.text && parts == o.parts && calc == o.calc;
  }
};

using Terms = std::vector<Term>;

// The computed values of an element that are not the initial ones.
struct TermSet {
  struct Entry {
    Prop prop;
    std::shared_ptr<const Terms> terms;
  };
  std::vector<Entry> entries;  // by property
};

bool hasTerms(Prop prop);
// Those of a computed style. Never empty.
const Terms& termsOf(const ComputedStyle& style, Prop prop);
bool isInitial(const ComputedStyle& style, Prop prop);
// The first of them is this word.
inline bool isWord(const ComputedStyle& style, Prop prop, std::string_view word) { return termsOf(style, prop)[0].isWord(word); }
void setTerms(ComputedStyle& style, Prop prop, Terms terms);
void copyTerms(Prop prop, const ComputedStyle& from, ComputedStyle& to);

// The parts between the commas.
std::vector<std::span<const Term>> layersOf(std::span<const Term> terms);

// Consumes a value of the property.
bool parseTerms(Prop prop, Reader& c, ParseContext& context, Terms& out);
// Of a property with a value for each of several layers: one of these.
bool parseLayer(Prop prop, Reader& c, ParseContext& context, Terms& out);
// Consumes something of a grammar, such as "<color>".
bool parseGrammar(std::string_view grammar, Reader& c, ParseContext& context, Terms& out);
// The same, but also what a grammar cannot say has to be right. In the way it is written.
bool parseValueOf(std::string_view grammar, Reader& c, ParseContext& context, Terms& out);
const Terms& initialTerms(Prop prop);

// Of no property in particular.
Terms computeValue(const Terms& specified, const LengthContext& context);
Terms computeTerms(Prop prop, const Terms& specified, const LengthContext& context);
// Whether any colour in the terms, or in their parts, is worked out when used.
bool hasDeferredColor(const Terms& terms);
// The colours that are worked out when used, with the colour of the element and its lengths.
Terms resolveDeferredColors(const Terms& terms, const CurrentColorValue& current, const LengthContext& lengths);

// Leaves out what goes without saying, in computed values that did not come from there.
void shorten(Prop prop, Terms& terms);

std::string serialize(std::span<const Term> terms);
// The way custom properties have it.
std::string serializeCustom(std::span<const Term> terms);
// As above, and currentcolor as the colour that it is.
std::string serialize(std::span<const Term> terms, gfx::Color current);

}  // namespace twb::css
