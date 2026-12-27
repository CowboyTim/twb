#pragma once

#include <unicode/fieldpos.h>
#include <unicode/formattedvalue.h>
#include <unicode/locid.h>
#include <unicode/unistr.h>

#include <initializer_list>
#include <map>
#include <optional>
#include <set>
#include <string>
#include <vector>

#include "js/builtins/builtins.h"

// What the classes of Intl have in common. ICU does the work; this is about which
// languages there are, and what scripts may ask for.
namespace twb::js::intl {

enum class Kind : uint8_t { Locale, Collator, NumberFormat, DateTimeFormat, PluralRules, RelativeTimeFormat, ListFormat, DurationFormat, DisplayNames, Segmenter, Segments, SegmentIterator };

class IntlObject : public Object {
 public:
  static constexpr ObjectClass kClass = ObjectClass::Intl;
  IntlObject(Shape* shape, Kind k) : Object(shape, kClass), kind(k) {}
  const Kind kind;
};

template <typename T>
T* asIntl(Value v) {
  auto* const o = as<IntlObject>(v);
  return o && o->kind == T::kKind ? static_cast<T*>(o) : nullptr;
}
template <typename T>
T* thisAsIntl(VM& vm, Args& args) {
  if (T* o = asIntl<T>(args.thisValue)) return o;
  return vm.throwTypeError(std::string("'this' is no Intl.") + T::kName);
}

class LocaleObject final : public IntlObject {
 public:
  static constexpr Kind kKind = Kind::Locale;
  static constexpr const char* kName = "Locale";
  LocaleObject(Shape* shape, std::string t) : IntlObject(shape, kKind), tag(std::move(t)) {}
  const std::string tag;
};

// ---- Text ----

inline Value textOf(VM& vm, const icu::UnicodeString& s) {
  return vm.string(Chars(std::u16string_view(s.getBuffer(), static_cast<size_t>(s.length()))));
}
inline icu::UnicodeString fromJs(const String* s) {
  const std::u16string text = s->toU16();
  return {text.data(), static_cast<int32_t>(text.size())};
}
std::string lower(std::string s);
std::string upper(std::string s);

// ---- Languages ----

// "de-Latn-DE-u-nu-arab", in the way that it should be written. Throws a RangeError.
std::string canonicalTag(VM& vm, const std::string& tag);
bool isLanguageTag(const std::string& tag);
// The list that a script gives as `locales`.
bool readLocales(VM& vm, Value locales, std::vector<std::string>& out);
// Without a "u" extension.
std::string withoutExtension(const std::string& tag);
icu::Locale toIcu(const std::string& tag);
std::string fromIcu(const icu::Locale& l);

// One thing that can be part of a language tag, such as "nu", or be an option.
struct Extension {
  const char* key;
  std::optional<std::string> option = {};
  // What there is, in this language; the first is what is usual.
  std::vector<std::string> (*choices)(const std::string& locale) = nullptr;
  std::string value = {};  // the result; empty: nothing special
};
// The first of the languages that there is, with those extensions that apply.
struct Resolved {
  std::string locale;  // to show
  std::string data;    // without them
};
Resolved resolveLocale(const std::vector<std::string>& requested, std::vector<Extension>& extensions);
// The static function of all classes.
Value supportedLocalesOf(VM& vm, Args& args);

std::vector<std::string> numberingSystems(const std::string& locale);
std::vector<std::string> calendars(const std::string& locale);
std::vector<std::string> allCalendars();

// The units that numbers may have.
constexpr const char* kUnits[] = {
    "acre", "bit", "byte", "celsius", "centimeter", "day", "degree", "fahrenheit", "fluid-ounce", "foot", "gallon", "gigabit", "gigabyte", "gram", "hectare",
    "hour", "inch", "kilobit", "kilobyte", "kilogram", "kilometer", "liter", "megabit", "megabyte", "meter", "microsecond", "mile", "mile-scandinavian",
    "milliliter", "millimeter", "millisecond", "minute", "month", "nanosecond", "ounce", "percent", "petabyte", "pound", "second", "stone", "terabit",
    "terabyte", "week", "yard", "year"};

// ---- Options ----

// Undefined becomes an object without properties; what is no object is converted, or
// refused.
Object* optionsFrom(VM& vm, Value v, bool converts);
// One of the texts, or anything if there are none. `fallback` if it is undefined.
std::optional<std::string> textOption(VM& vm, Object* o, const char* name, std::initializer_list<const char*> allowed,
                                      std::optional<std::string> fallback = {});
std::optional<bool> flagOption(VM& vm, Object* o, const char* name);
std::optional<int> numberOption(VM& vm, Object* o, const char* name, int min, int max, std::optional<int> fallback);
std::optional<int> numberFrom(VM& vm, Value v, const char* name, int min, int max, std::optional<int> fallback);
bool readMatcher(VM& vm, Object* o);
// A name such as "arab" or "islamic-civil", in small letters.
std::optional<std::string> typeOption(VM& vm, Object* o, const char* name);

// Adds a property to the result of resolvedOptions(), or to a part.
void put(VM& vm, Object* o, const char* name, Value v);
void put(VM& vm, Object* o, const char* name, const std::string& s);

// ---- Parts ----

// What the parts of a text are, without gaps and in order.
struct Part {
  const char* type;
  int32_t start, end;
  const char* source = nullptr;  // of a range: where it comes from
};
// Where parts are within each other the inner ones count.
std::vector<Part> flatten(std::vector<Part> parts, int32_t length);
// "startRange", "endRange" and "shared", for parts that lie in the spans.
void setSources(std::vector<Part>& parts, const std::optional<Part>& start, const std::optional<Part>& end);
Value partsToJs(VM& vm, const icu::UnicodeString& text, const std::vector<Part>& parts, const char* unit = nullptr);

// ---- Setting it up ----

// Adds a class to Intl.
NativeFunction* defineClass(VM& vm, Object* intl, const char* name, NativeCode code, Intrinsic prototype);
// Old pages call NumberFormat and DateTimeFormat on objects that inherit from them.
Value finishLegacy(VM& vm, Args& args, Intrinsic prototype, Object* made);
Value unwrapLegacy(VM& vm, Value v, Intrinsic prototype, Kind kind);

// ---- For the methods of other classes ----

// Those that other classes use, where most calls have neither languages nor options.
Value formatNumber(VM& vm, Value number, Value locales, Value options);
enum class DateDefaults : uint8_t { All, Date, Time };
Value formatDate(VM& vm, double time, Value locales, Value options, DateDefaults defaults);
Value compareIn(VM& vm, Value a, Value b, Value locales, Value options);
Value changeCaseIn(VM& vm, String* s, Value locales, bool isUpper);

void setupLocale(VM& vm, Object* intl);
void setupNumberFormat(VM& vm, Object* intl);  // and PluralRules and RelativeTimeFormat
void setupDateTimeFormat(VM& vm, Object* intl);
void setupTexts(VM& vm, Object* intl);  // Collator, ListFormat, DisplayNames, Segmenter

}  // namespace twb::js::intl
