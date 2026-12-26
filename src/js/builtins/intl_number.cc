#include <unicode/decimfmt.h>
#include <unicode/numberformatter.h>
#include <unicode/numberrangeformatter.h>
#include <unicode/numfmt.h>
#include <unicode/numsys.h>
#include <unicode/plurrule.h>
#include <unicode/reldatefmt.h>
#include <unicode/strenum.h>
#include <unicode/ucurr.h>
#include <unicode/unumberformatter.h>
#include <unicode/unumberrangeformatter.h>

#include <algorithm>
#include <cmath>

#include "js/bigint.h"
#include "js/builtins/intl.h"
#include "js/numbers.h"

namespace twb::js::intl {
namespace {

using icu::number::LocalizedNumberFormatter;
using icu::number::LocalizedNumberRangeFormatter;
using icu::number::Precision;
using icu::number::UnlocalizedNumberFormatter;

Thrown failed(VM& vm) { return vm.throwRangeError("this number cannot be written"); }

// ---- How many digits ----

struct Digits {
  enum class Kind : uint8_t { Fraction, Significant, More, Less } kind = Kind::Fraction;
  int minInteger = 1, minFraction = 0, maxFraction = 0, minSignificant = 0, maxSignificant = 0, increment = 1;
  std::string mode, priority, trailingZero;
};

bool readDigits(VM& vm, Object* o, int minDefault, int maxDefault, bool isCompact, Digits& d) {
  TRY(const auto minInteger, numberOption(vm, o, "minimumIntegerDigits", 1, 21, 1));
  TRY(const Value minF, o->get(vm, vm.key("minimumFractionDigits")));
  TRY(const Value maxF, o->get(vm, vm.key("maximumFractionDigits")));
  TRY(const Value minS, o->get(vm, vm.key("minimumSignificantDigits")));
  TRY(const Value maxS, o->get(vm, vm.key("maximumSignificantDigits")));
  d.minInteger = *minInteger;
  TRY(const auto increment, numberOption(vm, o, "roundingIncrement", 1, 5000, 1));
  constexpr int kIncrements[] = {1, 2, 5, 10, 20, 25, 50, 100, 200, 250, 500, 1000, 2000, 2500, 5000};
  if (std::find(std::begin(kIncrements), std::end(kIncrements), *increment) == std::end(kIncrements)) return vm.throwRangeError("the rounding increment is not valid");
  d.increment = *increment;
  TRY(const auto mode, textOption(vm, o, "roundingMode", {"ceil", "floor", "expand", "trunc", "halfCeil", "halfFloor", "halfExpand", "halfTrunc", "halfEven"}, "halfExpand"));
  TRY(const auto priority, textOption(vm, o, "roundingPriority", {"auto", "morePrecision", "lessPrecision"}, "auto"));
  TRY(const auto zero, textOption(vm, o, "trailingZeroDisplay", {"auto", "stripIfInteger"}, "auto"));
  d.mode = *mode;
  d.priority = *priority;
  d.trailingZero = *zero;
  if (d.increment != 1) maxDefault = minDefault;
  const bool hasSignificant = !minS.isUndefined() || !maxS.isUndefined(), hasFraction = !minF.isUndefined() || !maxF.isUndefined();
  bool needsSignificant = true, needsFraction = true;
  if (*priority == "auto") {
    needsSignificant = hasSignificant;
    if (needsSignificant || (!hasFraction && isCompact)) needsFraction = false;
  }
  if (needsSignificant) {
    d.minSignificant = 1;
    d.maxSignificant = 21;
    if (hasSignificant) {
      TRY(const auto min, numberFrom(vm, minS, "minimumSignificantDigits", 1, 21, 1));
      TRY(const auto max, numberFrom(vm, maxS, "maximumSignificantDigits", *min, 21, 21));
      d.minSignificant = *min;
      d.maxSignificant = *max;
    }
  }
  if (needsFraction) {
    d.minFraction = minDefault;
    d.maxFraction = maxDefault;
    if (hasFraction) {
      TRY(const auto min, numberFrom(vm, minF, "minimumFractionDigits", 0, 100, {}));
      TRY(const auto max, numberFrom(vm, maxF, "maximumFractionDigits", 0, 100, {}));
      d.minFraction = min.value_or(std::min(minDefault, max.value_or(minDefault)));
      d.maxFraction = max.value_or(std::max(maxDefault, d.minFraction));
      if (d.minFraction > d.maxFraction) return vm.throwRangeError("there are more digits at least than at most");
    }
  }
  if (!needsSignificant && !needsFraction) {
    d.minFraction = d.maxFraction = 0;
    d.minSignificant = 1;
    d.maxSignificant = 2;
    d.kind = Digits::Kind::More;
    d.priority = "morePrecision";
  } else {
    d.kind = *priority == "morePrecision"   ? Digits::Kind::More
             : *priority == "lessPrecision" ? Digits::Kind::Less
             : hasSignificant               ? Digits::Kind::Significant
                                            : Digits::Kind::Fraction;
  }
  if (d.increment != 1) {
    if (d.kind != Digits::Kind::Fraction) return vm.throwTypeError("a rounding increment only works with digits after the point");
    if (d.maxFraction != d.minFraction) return vm.throwRangeError("a rounding increment needs a fixed number of digits");
  }
  return true;
}

Precision precisionOf(const Digits& d) {
  const auto finish = [&](const Precision& p) { return d.trailingZero == "stripIfInteger" ? p.trailingZeroDisplay(UNUM_TRAILING_ZERO_HIDE_IF_WHOLE) : p; };
  if (d.kind == Digits::Kind::Significant) return finish(Precision::minMaxSignificantDigits(d.minSignificant, d.maxSignificant));
  if (d.increment != 1) return finish(Precision::incrementExact(d.increment, static_cast<int16_t>(-d.maxFraction)).withMinFraction(d.minFraction));
  const icu::number::FractionPrecision f = Precision::minMaxFraction(d.minFraction, d.maxFraction);
  if (d.kind == Digits::Kind::Fraction) return finish(f);
  return finish(f.withSignificantDigits(d.minSignificant, d.maxSignificant, d.kind == Digits::Kind::More ? UNUM_ROUNDING_PRIORITY_RELAXED : UNUM_ROUNDING_PRIORITY_STRICT));
}
UNumberFormatRoundingMode modeOf(const std::string& s) {
  constexpr std::pair<const char*, UNumberFormatRoundingMode> kModes[] = {
      {"ceil", UNUM_ROUND_CEILING}, {"floor", UNUM_ROUND_FLOOR}, {"expand", UNUM_ROUND_UP}, {"trunc", UNUM_ROUND_DOWN}, {"halfCeil", UNUM_ROUND_HALF_CEILING},
      {"halfFloor", UNUM_ROUND_HALF_FLOOR}, {"halfExpand", UNUM_ROUND_HALFUP}, {"halfTrunc", UNUM_ROUND_HALFDOWN}, {"halfEven", UNUM_ROUND_HALFEVEN}};
  return std::find_if(std::begin(kModes), std::end(kModes), [&](const auto& m) { return s == m.first; })->second;
}

void putDigits(VM& vm, Object* o, const Digits& d) {
  put(vm, o, "minimumIntegerDigits", d.minInteger);
  if (d.kind != Digits::Kind::Significant) {
    put(vm, o, "minimumFractionDigits", d.minFraction);
    put(vm, o, "maximumFractionDigits", d.maxFraction);
  }
  if (d.kind != Digits::Kind::Fraction) {
    put(vm, o, "minimumSignificantDigits", d.minSignificant);
    put(vm, o, "maximumSignificantDigits", d.maxSignificant);
  }
}
void putRounding(VM& vm, Object* o, const Digits& d) {
  put(vm, o, "roundingIncrement", d.increment);
  put(vm, o, "roundingMode", d.mode);
  put(vm, o, "roundingPriority", d.priority);
  put(vm, o, "trailingZeroDisplay", d.trailingZero);
}

// ---- Values ----

// A number as a double, or as decimal digits if a double can't hold it.
struct Number {
  double value = 0;
  std::string digits;
  bool isNegative() const { return digits.empty() ? std::signbit(value) && value == value : digits[0] == '-'; }
  icu::Formattable formattable() const {
    if (digits.empty()) return icu::Formattable(value);
    UErrorCode status = U_ZERO_ERROR;
    return icu::Formattable(digits, status);
  }
};

Number numberOf(VM& vm, Value v) {
  TRY(const Value p, toPrimitive(vm, v, Hint::Number));
  if (p.isBigInt()) return {0, p.asBigInt()->toString()};
  TRY(const double d, toNumber(vm, p));
  if (!p.isString() || !std::isfinite(d)) return {d, {}};
  // Texts can have more digits than a double.
  const std::string text = p.asString()->toUtf8();
  const size_t from = text.find_first_of("+-.0123456789"), to = text.find_last_of(".0123456789");
  if (from == std::string::npos || to == std::string::npos || to - from > 1000) return {d, {}};
  std::string s = text.substr(from, to - from + 1);
  if (s.find_first_of("xXoObBeE") != std::string::npos || s.size() < 16) return {d, {}};
  if (s[0] == '+') s.erase(0, 1);
  return {d, s};
}

icu::number::FormattedNumber format(const LocalizedNumberFormatter& f, const Number& n, UErrorCode& status) {
  return n.digits.empty() ? f.formatDouble(n.value, status) : f.formatDecimal(n.digits, status);
}

const char* typeOf(int32_t field, const Number& n, bool isUnit) {
  switch (field) {
    case UNUM_INTEGER_FIELD: return !n.digits.empty() || std::isfinite(n.value) ? "integer" : n.value != n.value ? "nan" : "infinity";
    case UNUM_FRACTION_FIELD: return "fraction";
    case UNUM_DECIMAL_SEPARATOR_FIELD: return "decimal";
    case UNUM_EXPONENT_SYMBOL_FIELD: return "exponentSeparator";
    case UNUM_EXPONENT_SIGN_FIELD: return "exponentMinusSign";
    case UNUM_EXPONENT_FIELD: return "exponentInteger";
    case UNUM_GROUPING_SEPARATOR_FIELD: return "group";
    case UNUM_CURRENCY_FIELD: return "currency";
    case UNUM_PERCENT_FIELD: return isUnit ? "unit" : "percentSign";
    case UNUM_SIGN_FIELD: return n.isNegative() ? "minusSign" : "plusSign";
    case UNUM_MEASURE_UNIT_FIELD: return "unit";
    case UNUM_COMPACT_FIELD: return "compact";
    case UNUM_APPROXIMATELY_SIGN_FIELD: return "approximatelySign";
    default: return "literal";
  }
}

// ---- NumberFormat ----

class NumberFormat final : public IntlObject {
 public:
  static constexpr Kind kKind = Kind::NumberFormat;
  static constexpr const char* kName = "NumberFormat";
  explicit NumberFormat(Shape* shape) : IntlObject(shape, kKind) {}
  void trace(Tracer& t) override {
    Object::trace(t);
    t.visit(bound);
  }
  std::string locale, numbering, style, currency, currencyDisplay, currencySign, unit, unitDisplay, notation, compactDisplay, sign, grouping;
  Digits digits;
  LocalizedNumberFormatter formatter;
  std::unique_ptr<LocalizedNumberRangeFormatter> range;  // made when it is needed
  NativeFunction* bound = nullptr;
};

bool isUnit(const std::string& s) {
  const auto isKnown = [](const std::string& u) { return std::any_of(std::begin(kUnits), std::end(kUnits), [&](const char* k) { return u == k; }); };
  if (isKnown(s)) return true;
  const size_t per = s.find("-per-");
  return per != std::string::npos && isKnown(s.substr(0, per)) && isKnown(s.substr(per + 5));
}

NumberFormat* makeNumberFormat(VM& vm, Shape* shape, Value locales, Value options) {
  std::vector<std::string> requested;
  TRY_VOID(readLocales(vm, locales, requested));
  TRY(Object* o, optionsFrom(vm, options, true));
  TRY_VOID(readMatcher(vm, o));
  TRY(const auto numbering, typeOption(vm, o, "numberingSystem"));
  std::vector<Extension> extensions = {{"nu", numbering, numberingSystems}};
  const Resolved r = resolveLocale(requested, extensions);

  TRY(const auto style, textOption(vm, o, "style", {"decimal", "percent", "currency", "unit"}, "decimal"));
  TRY(const auto currency, textOption(vm, o, "currency", {}));
  if (currency && (currency->size() != 3 || !std::all_of(currency->begin(), currency->end(), [](char ch) { return (ch >= 'a' && ch <= 'z') || (ch >= 'A' && ch <= 'Z'); }))) {
    return vm.throwRangeError("'" + *currency + "' is no code of a currency");
  }
  if (!currency && *style == "currency") return vm.throwTypeError("the currency is missing");
  TRY(const auto currencyDisplay, textOption(vm, o, "currencyDisplay", {"code", "symbol", "narrowSymbol", "name"}, "symbol"));
  TRY(const auto currencySign, textOption(vm, o, "currencySign", {"standard", "accounting"}, "standard"));
  TRY(const auto unit, textOption(vm, o, "unit", {}));
  if (unit && !isUnit(*unit)) return vm.throwRangeError("'" + *unit + "' is no unit");
  if (!unit && *style == "unit") return vm.throwTypeError("the unit is missing");
  TRY(const auto unitDisplay, textOption(vm, o, "unitDisplay", {"short", "narrow", "long"}, "short"));
  TRY(const auto notation, textOption(vm, o, "notation", {"standard", "scientific", "engineering", "compact"}, "standard"));

  int minDigits = 0, maxDigits = *style == "percent" ? 0 : 3;
  UErrorCode status = U_ZERO_ERROR;
  const std::string code = currency ? upper(*currency) : "";
  if (*style == "currency" && *notation == "standard") {
    icu::UnicodeString name(code.c_str(), -1, US_INV);
    minDigits = maxDigits = ucurr_getDefaultFractionDigits(name.getTerminatedBuffer(), &status);
  }
  auto* const f = vm.heap().make<NumberFormat>(shape);
  const Handle<NumberFormat> kept(vm, f);
  TRY_VOID(readDigits(vm, o, minDigits, maxDigits, *notation == "compact", f->digits));
  TRY(const auto compactDisplay, textOption(vm, o, "compactDisplay", {"short", "long"}, "short"));
  const std::string usual = *notation == "compact" ? "min2" : "auto";
  TRY(const Value grouping, o->get(vm, vm.key("useGrouping")));
  f->grouping = usual;
  if (grouping == Value(true)) {
    f->grouping = "always";
  } else if (!grouping.isUndefined()) {
    if (!toBoolean(grouping)) {
      f->grouping = "";
    } else {
      TRY(const auto s, textOption(vm, o, "useGrouping", {"min2", "auto", "always", "true", "false"}));
      if (s && *s != "true" && *s != "false") f->grouping = *s;
    }
  }
  TRY(const auto sign, textOption(vm, o, "signDisplay", {"auto", "never", "always", "exceptZero", "negative"}, "auto"));

  f->locale = r.locale;
  f->numbering = extensions[0].value;
  f->style = *style;
  f->currency = code;
  f->currencyDisplay = *currencyDisplay;
  f->currencySign = *currencySign;
  f->unit = unit.value_or("");
  f->unitDisplay = *unitDisplay;
  f->notation = *notation;
  f->compactDisplay = *compactDisplay;
  f->sign = *sign;

  UnlocalizedNumberFormatter n = icu::number::NumberFormatter::with()
                                     .precision(precisionOf(f->digits))
                                     .roundingMode(modeOf(f->digits.mode))
                                     .integerWidth(icu::number::IntegerWidth::zeroFillTo(f->digits.minInteger))
                                     .grouping(f->grouping.empty() ? UNUM_GROUPING_OFF : f->grouping == "min2" ? UNUM_GROUPING_MIN2 : f->grouping == "always" ? UNUM_GROUPING_ON_ALIGNED : UNUM_GROUPING_AUTO);
  if (*style == "percent") {
    n = n.unit(icu::MeasureUnit::getPercent()).scale(icu::number::Scale::powerOfTen(2));
  } else if (*style == "currency") {
    n = n.unit(icu::CurrencyUnit(icu::StringPiece(code), status))
            .unitWidth(*currencyDisplay == "code" ? UNUM_UNIT_WIDTH_ISO_CODE : *currencyDisplay == "name" ? UNUM_UNIT_WIDTH_FULL_NAME : *currencyDisplay == "symbol" ? UNUM_UNIT_WIDTH_SHORT : UNUM_UNIT_WIDTH_NARROW);
  } else if (*style == "unit") {
    n = n.unit(icu::MeasureUnit::forIdentifier(*unit, status)).unitWidth(*unitDisplay == "short" ? UNUM_UNIT_WIDTH_SHORT : *unitDisplay == "narrow" ? UNUM_UNIT_WIDTH_NARROW : UNUM_UNIT_WIDTH_FULL_NAME);
  }
  if (*notation == "scientific") n = n.notation(icu::number::Notation::scientific());
  if (*notation == "engineering") n = n.notation(icu::number::Notation::engineering());
  if (*notation == "compact") n = n.notation(*compactDisplay == "short" ? icu::number::Notation::compactShort() : icu::number::Notation::compactLong());
  const bool isAccounting = *style == "currency" && *currencySign == "accounting";
  n = n.sign(*sign == "never"        ? UNUM_SIGN_NEVER
             : *sign == "always"     ? (isAccounting ? UNUM_SIGN_ACCOUNTING_ALWAYS : UNUM_SIGN_ALWAYS)
             : *sign == "exceptZero" ? (isAccounting ? UNUM_SIGN_ACCOUNTING_EXCEPT_ZERO : UNUM_SIGN_EXCEPT_ZERO)
             : *sign == "negative"   ? (isAccounting ? UNUM_SIGN_ACCOUNTING_NEGATIVE : UNUM_SIGN_NEGATIVE)
                                     : (isAccounting ? UNUM_SIGN_ACCOUNTING : UNUM_SIGN_AUTO));
  icu::Locale l = toIcu(r.data);
  l.setUnicodeKeywordValue("nu", f->numbering, status);
  f->formatter = n.locale(l);
  return U_FAILURE(status) ? static_cast<NumberFormat*>(failed(vm)) : f;
}

std::vector<Part> partsIn(const icu::FormattedValue& v, const Number& a, const Number& b, bool isUnit, int32_t length, std::optional<Part>* start, std::optional<Part>* end) {
  std::vector<std::pair<int32_t, Part>> fields;
  std::vector<Part> parts;
  UErrorCode status = U_ZERO_ERROR;
  icu::ConstrainedFieldPosition at;
  while (v.nextPosition(at, status)) {
    if (at.getCategory() == UFIELD_CATEGORY_NUMBER) fields.push_back({at.getField(), {"", at.getStart(), at.getLimit()}});
    if (at.getCategory() == UFIELD_CATEGORY_NUMBER_RANGE_SPAN && start) (at.getField() == 0 ? *start : *end) = Part{"", at.getStart(), at.getLimit()};
  }
  for (auto& [field, part] : fields) {
    const bool isSecond = end && *end && part.start >= (*end)->start && part.end <= (*end)->end;
    part.type = typeOf(field, isSecond ? b : a, isUnit);
    parts.push_back(part);
  }
  return flatten(std::move(parts), length);
}

Value formatWith(VM& vm, const NumberFormat& f, Value number, bool asParts) {
  TRY(const Number n, numberOf(vm, number));
  UErrorCode status = U_ZERO_ERROR;
  const icu::number::FormattedNumber made = format(f.formatter, n, status);
  const icu::UnicodeString text = made.toString(status);
  if (U_FAILURE(status)) return failed(vm);
  if (!asParts) return textOf(vm, text);
  return partsToJs(vm, text, partsIn(made, n, n, f.style == "unit", text.length(), nullptr, nullptr));
}

template <bool AsParts>
Value formatRange(VM& vm, Args& args) {
  TRY(auto* f, thisAsIntl<NumberFormat>(vm, args));
  if (args[0].isUndefined() || args[1].isUndefined()) return vm.throwTypeError("a range needs two numbers");
  TRY(const Number a, numberOf(vm, args[0]));
  TRY(const Number b, numberOf(vm, args[1]));
  if ((a.digits.empty() && a.value != a.value) || (b.digits.empty() && b.value != b.value)) return vm.throwRangeError("a range needs two numbers");
  UErrorCode status = U_ZERO_ERROR;
  if (!f->range) {
    icu::Locale l = toIcu(withoutExtension(f->locale));
    l.setUnicodeKeywordValue("nu", f->numbering, status);
    f->range = std::make_unique<LocalizedNumberRangeFormatter>(
        icu::number::NumberRangeFormatter::with().numberFormatterBoth(f->formatter.withoutLocale()).identityFallback(UNUM_IDENTITY_FALLBACK_APPROXIMATELY).locale(l));
  }
  const icu::number::FormattedNumberRange made = f->range->formatFormattableRange(a.formattable(), b.formattable(), status);
  const icu::UnicodeString text = made.toString(status);
  if (U_FAILURE(status)) return failed(vm);
  if (!AsParts) return textOf(vm, text);
  std::optional<Part> start, end;
  std::vector<Part> parts = partsIn(made, a, b, f->style == "unit", text.length(), &start, &end);
  setSources(parts, start, end);
  return partsToJs(vm, text, parts);
}

Shape* plain(VM& vm, Intrinsic i) { return vm.rootShape(vm.intrinsic(i)); }

void setupFormat(VM& v, Object* intl) {
  defineClass(v, intl, "NumberFormat", [](VM& vm, Args& args) -> Value {
    Shape* shape = plain(vm, Intrinsic::IntlNumberFormatPrototype);
    if (args.isConstruct()) {
      TRY(shape, shapeForNew(vm, args, Intrinsic::IntlNumberFormatPrototype));
    }
    TRY(NumberFormat* f, makeNumberFormat(vm, shape, args[0], args[1]));
    return finishLegacy(vm, args, Intrinsic::IntlNumberFormatPrototype, f);
  }, Intrinsic::IntlNumberFormatPrototype);
  Object* const p = v.intrinsic(Intrinsic::IntlNumberFormatPrototype);
  defineGetter(v, p, "format", [](VM& vm, Args& args) -> Value {
    TRY(const Value self, unwrapLegacy(vm, args.thisValue, Intrinsic::IntlNumberFormatPrototype, Kind::NumberFormat));
    auto* const f = asIntl<NumberFormat>(self);
    if (!f->bound) f->bound = makeClosure(vm, [](VM& m, Args& a) -> Value { return formatWith(m, *asIntl<NumberFormat>(captured(a, 0)), a[0], false); }, 1, {f});
    return f->bound;
  });
  defineFunctions(v, p, {
      {"formatRange", formatRange<false>, 2},
      {"formatRangeToParts", formatRange<true>, 2},
      {"formatToParts", [](VM& vm, Args& args) -> Value {
         TRY(const auto* f, thisAsIntl<NumberFormat>(vm, args));
         return formatWith(vm, *f, args[0], true);
       }, 1},
      {"resolvedOptions", [](VM& vm, Args& args) -> Value {
         TRY(const Value self, unwrapLegacy(vm, args.thisValue, Intrinsic::IntlNumberFormatPrototype, Kind::NumberFormat));
         const auto* const f = asIntl<NumberFormat>(self);
         Object* const o = vm.object();
         put(vm, o, "locale", f->locale);
         put(vm, o, "numberingSystem", f->numbering);
         put(vm, o, "style", f->style);
         if (f->style == "currency") {
           put(vm, o, "currency", f->currency);
           put(vm, o, "currencyDisplay", f->currencyDisplay);
           put(vm, o, "currencySign", f->currencySign);
         }
         if (f->style == "unit") {
           put(vm, o, "unit", f->unit);
           put(vm, o, "unitDisplay", f->unitDisplay);
         }
         putDigits(vm, o, f->digits);
         put(vm, o, "useGrouping", f->grouping.empty() ? Value(false) : Value(vm.string(f->grouping)));
         put(vm, o, "notation", f->notation);
         if (f->notation == "compact") put(vm, o, "compactDisplay", f->compactDisplay);
         put(vm, o, "signDisplay", f->sign);
         putRounding(vm, o, f->digits);
         return o;
       }, 0},
  });
}

// ---- PluralRules ----

class PluralRules final : public IntlObject {
 public:
  static constexpr Kind kKind = Kind::PluralRules;
  static constexpr const char* kName = "PluralRules";
  explicit PluralRules(Shape* shape) : IntlObject(shape, kKind) {}
  std::string locale, type, notation, compactDisplay;
  Digits digits;
  LocalizedNumberFormatter formatter;
  std::unique_ptr<LocalizedNumberRangeFormatter> range;
  std::unique_ptr<icu::PluralRules> rules;
};

void setupPluralRules(VM& v, Object* intl) {
  defineClass(v, intl, "PluralRules", [](VM& vm, Args& args) -> Value {
    if (!args.isConstruct()) return vm.throwTypeError("Intl.PluralRules has to be called with 'new'");
    TRY(Shape* shape, shapeForNew(vm, args, Intrinsic::IntlPluralRulesPrototype));
    std::vector<std::string> requested;
    TRY_VOID(readLocales(vm, args[0], requested));
    TRY(Object* o, optionsFrom(vm, args[1], true));
    TRY_VOID(readMatcher(vm, o));
    std::vector<Extension> none;
    const Resolved r = resolveLocale(requested, none);
    TRY(const auto type, textOption(vm, o, "type", {"cardinal", "ordinal"}, "cardinal"));
    TRY(const auto notation, textOption(vm, o, "notation", {"standard", "scientific", "engineering", "compact"}, "standard"));
    TRY(const auto compact, textOption(vm, o, "compactDisplay", {"short", "long"}, "short"));
    auto* const p = vm.heap().make<PluralRules>(shape);
    const Handle<PluralRules> kept(vm, p);
    TRY_VOID(readDigits(vm, o, 0, 3, *notation == "compact", p->digits));
    p->locale = r.locale;
    p->type = *type;
    p->notation = *notation;
    p->compactDisplay = *compact;
    UErrorCode status = U_ZERO_ERROR;
    const icu::Locale l = toIcu(r.data);
    UnlocalizedNumberFormatter n = icu::number::NumberFormatter::with().precision(precisionOf(p->digits)).roundingMode(modeOf(p->digits.mode)).integerWidth(icu::number::IntegerWidth::zeroFillTo(p->digits.minInteger));
    if (*notation == "scientific") n = n.notation(icu::number::Notation::scientific());
    if (*notation == "engineering") n = n.notation(icu::number::Notation::engineering());
    if (*notation == "compact") n = n.notation(*compact == "short" ? icu::number::Notation::compactShort() : icu::number::Notation::compactLong());
    p->formatter = n.locale(l);
    p->rules.reset(icu::PluralRules::forLocale(l, *type == "cardinal" ? UPLURAL_TYPE_CARDINAL : UPLURAL_TYPE_ORDINAL, status));
    return U_FAILURE(status) ? Value(failed(vm)) : Value(p);
  }, Intrinsic::IntlPluralRulesPrototype);
  defineFunctions(v, v.intrinsic(Intrinsic::IntlPluralRulesPrototype), {
      {"resolvedOptions", [](VM& vm, Args& args) -> Value {
         TRY(const auto* p, thisAsIntl<PluralRules>(vm, args));
         Object* const o = vm.object();
         put(vm, o, "locale", p->locale);
         put(vm, o, "type", p->type);
         put(vm, o, "notation", p->notation);
         if (p->notation == "compact") put(vm, o, "compactDisplay", p->compactDisplay);
         putDigits(vm, o, p->digits);
         UErrorCode status = U_ZERO_ERROR;
         const icu::LocalPointer<icu::StringEnumeration> all(p->rules->getKeywords(status));
         std::set<std::string> known;
         while (const char* s = U_SUCCESS(status) ? all->next(nullptr, status) : nullptr) known.insert(s);
         ValueList list(vm);
         for (const char* s : {"zero", "one", "two", "few", "many", "other"}) {
           if (known.contains(s)) list.push(vm.string(std::string(s)));
         }
         put(vm, o, "pluralCategories", vm.arrayFrom(list));
         putRounding(vm, o, p->digits);
         return o;
       }, 0},
      {"select", [](VM& vm, Args& args) -> Value {
         TRY(const auto* p, thisAsIntl<PluralRules>(vm, args));
         TRY(const Number n, numberOf(vm, args[0]));
         if (!std::isfinite(n.value)) return vm.string(std::string("other"));
         UErrorCode status = U_ZERO_ERROR;
         const icu::number::FormattedNumber made = format(p->formatter, n, status);
         const icu::UnicodeString s = p->rules->select(made, status);
         return U_FAILURE(status) ? Value(failed(vm)) : textOf(vm, s);
       }, 1},
      {"selectRange", [](VM& vm, Args& args) -> Value {
         TRY(auto* p, thisAsIntl<PluralRules>(vm, args));
         if (args[0].isUndefined() || args[1].isUndefined()) return vm.throwTypeError("a range needs two numbers");
         TRY(const Number a, numberOf(vm, args[0]));
         TRY(const Number b, numberOf(vm, args[1]));
         if (a.value != a.value || b.value != b.value) return vm.throwRangeError("a range needs two numbers");
         UErrorCode status = U_ZERO_ERROR;
         if (!p->range) {
           p->range = std::make_unique<LocalizedNumberRangeFormatter>(icu::number::NumberRangeFormatter::with().numberFormatterBoth(p->formatter.withoutLocale()).locale(toIcu(p->locale)));
         }
         const icu::number::FormattedNumberRange made = p->range->formatFormattableRange(a.formattable(), b.formattable(), status);
         const icu::UnicodeString s = p->rules->select(made, status);
         return U_FAILURE(status) ? Value(failed(vm)) : textOf(vm, s);
       }, 2},
  });
}

// ---- RelativeTimeFormat ----

class RelativeTimeFormat final : public IntlObject {
 public:
  static constexpr Kind kKind = Kind::RelativeTimeFormat;
  static constexpr const char* kName = "RelativeTimeFormat";
  explicit RelativeTimeFormat(Shape* shape) : IntlObject(shape, kKind) {}
  std::string locale, style, numeric, numbering;
  std::unique_ptr<icu::RelativeDateTimeFormatter> formatter;
};

template <bool AsParts>
Value formatRelative(VM& vm, Args& args) {
  TRY(const auto* f, thisAsIntl<RelativeTimeFormat>(vm, args));
  TRY(const double value, toNumber(vm, args[0]));
  TRY(const String* s, toString(vm, args[1]));
  std::string unit = s->toUtf8();
  if (unit.ends_with("s")) unit.pop_back();
  constexpr std::pair<const char*, URelativeDateTimeUnit> kTimeUnits[] = {
      {"second", UDAT_REL_UNIT_SECOND}, {"minute", UDAT_REL_UNIT_MINUTE}, {"hour", UDAT_REL_UNIT_HOUR}, {"day", UDAT_REL_UNIT_DAY},
      {"week", UDAT_REL_UNIT_WEEK}, {"month", UDAT_REL_UNIT_MONTH}, {"quarter", UDAT_REL_UNIT_QUARTER}, {"year", UDAT_REL_UNIT_YEAR}};
  const auto* const found = std::find_if(std::begin(kTimeUnits), std::end(kTimeUnits), [&](const auto& u) { return unit == u.first; });
  if (found == std::end(kTimeUnits)) return vm.throwRangeError("'" + s->toUtf8() + "' is no unit of time");
  if (!std::isfinite(value)) return vm.throwRangeError("the time is not finite");
  UErrorCode status = U_ZERO_ERROR;
  const icu::FormattedRelativeDateTime made = f->numeric == "always" ? f->formatter->formatNumericToValue(value, found->second, status) : f->formatter->formatToValue(value, found->second, status);
  const icu::UnicodeString text = made.toString(status);
  if (U_FAILURE(status)) return failed(vm);
  if (!AsParts) return textOf(vm, text);
  return partsToJs(vm, text, partsIn(made, {std::abs(value), {}}, {}, false, text.length(), nullptr, nullptr), found->first);
}

void setupRelative(VM& v, Object* intl) {
  defineClass(v, intl, "RelativeTimeFormat", [](VM& vm, Args& args) -> Value {
    if (!args.isConstruct()) return vm.throwTypeError("Intl.RelativeTimeFormat has to be called with 'new'");
    TRY(Shape* shape, shapeForNew(vm, args, Intrinsic::IntlRelativeTimeFormatPrototype));
    std::vector<std::string> requested;
    TRY_VOID(readLocales(vm, args[0], requested));
    TRY(Object* o, optionsFrom(vm, args[1], true));
    TRY_VOID(readMatcher(vm, o));
    TRY(const auto numbering, typeOption(vm, o, "numberingSystem"));
    std::vector<Extension> extensions = {{"nu", numbering, numberingSystems}};
    const Resolved r = resolveLocale(requested, extensions);
    TRY(const auto style, textOption(vm, o, "style", {"long", "short", "narrow"}, "long"));
    TRY(const auto numeric, textOption(vm, o, "numeric", {"always", "auto"}, "always"));
    auto* const f = vm.heap().make<RelativeTimeFormat>(shape);
    f->locale = r.locale;
    f->style = *style;
    f->numeric = *numeric;
    f->numbering = extensions[0].value;
    UErrorCode status = U_ZERO_ERROR;
    icu::Locale l = toIcu(r.data);
    l.setUnicodeKeywordValue("nu", f->numbering, status);
    icu::LocalPointer<icu::NumberFormat> number(icu::NumberFormat::createInstance(l, UNUM_DECIMAL, status));
    if (U_FAILURE(status)) return failed(vm);
    // Whether "1000" is short enough to need no dot depends on the language.
    static_cast<icu::DecimalFormat&>(*number).setMinimumGroupingDigits(UNUM_MINIMUM_GROUPING_DIGITS_AUTO);
    f->formatter = std::make_unique<icu::RelativeDateTimeFormatter>(
        l, number.orphan(), *style == "long" ? UDAT_STYLE_LONG : *style == "short" ? UDAT_STYLE_SHORT : UDAT_STYLE_NARROW, UDISPCTX_CAPITALIZATION_NONE, status);
    return U_FAILURE(status) ? Value(failed(vm)) : Value(f);
  }, Intrinsic::IntlRelativeTimeFormatPrototype);
  defineFunctions(v, v.intrinsic(Intrinsic::IntlRelativeTimeFormatPrototype), {
      {"format", formatRelative<false>, 2},
      {"formatToParts", formatRelative<true>, 2},
      {"resolvedOptions", [](VM& vm, Args& args) -> Value {
         TRY(const auto* f, thisAsIntl<RelativeTimeFormat>(vm, args));
         Object* const o = vm.object();
         put(vm, o, "locale", f->locale);
         put(vm, o, "style", f->style);
         put(vm, o, "numeric", f->numeric);
         put(vm, o, "numberingSystem", f->numbering);
         return o;
       }, 0},
  });
}

}  // namespace

Value formatNumber(VM& vm, Value number, Value locales, Value options) {
  // A page may do this thousands of times.
  Object* const cache = vm.intrinsic(Intrinsic::IntlLegacy);
  const bool isUsual = locales.isUndefined() && options.isUndefined();
  if (isUsual) {
    TRY(const Value known, cache->get(vm, vm.key("number")));
    if (const auto* const f = asIntl<NumberFormat>(known)) return formatWith(vm, *f, number, false);
  }
  TRY(NumberFormat* f, makeNumberFormat(vm, plain(vm, Intrinsic::IntlNumberFormatPrototype), locales, options));
  if (isUsual) cache->setDirect(vm, vm.key("number"), f);
  return formatWith(vm, *f, number, false);
}

void setupNumberFormat(VM& vm, Object* intl) {
  setupFormat(vm, intl);
  setupPluralRules(vm, intl);
  setupRelative(vm, intl);
}

}  // namespace twb::js::intl
