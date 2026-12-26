#include <unicode/calendar.h>
#include <unicode/dtptngen.h>
#include <unicode/localebuilder.h>
#include <unicode/localpointer.h>
#include <unicode/numsys.h>
#include <unicode/strenum.h>
#include <unicode/ucal.h>
#include <unicode/ucol.h>
#include <unicode/uenum.h>
#include <unicode/uchar.h>
#include <unicode/uloc.h>
#include <unicode/uscript.h>

#include <algorithm>

#include "js/builtins/intl.h"

namespace twb::js::intl {
namespace {

const std::string& tagOf(VM& vm, Args& args) {
  static const std::string kNone;
  const auto* const l = thisAsIntl<LocaleObject>(vm, args);
  return l ? l->tag : kNone;
}

// Without any extension.
std::string baseOf(const std::string& tag) {
  size_t end = tag.size();
  for (size_t i = 0; i + 2 < tag.size(); ++i) {
    if (tag[i] == '-' && tag[i + 2] == '-') {
      end = i;
      break;
    }
  }
  return tag.substr(0, end);
}

std::vector<std::string> partsOf(const std::string& tag) {
  std::vector<std::string> out(1);
  for (const char c : baseOf(tag)) {
    if (c == '-') {
      out.emplace_back();
    } else {
      out.back() += c;
    }
  }
  return out;
}
std::string languageOf(const std::string& tag) { return partsOf(tag)[0]; }
std::string scriptOf(const std::string& tag) {
  const auto p = partsOf(tag);
  return p.size() > 1 && p[1].size() == 4 && !(p[1][0] >= '0' && p[1][0] <= '9') ? p[1] : "";
}
std::string regionOf(const std::string& tag) {
  const auto p = partsOf(tag);
  const size_t i = scriptOf(tag).empty() ? 1 : 2;
  return p.size() > i && p[i].size() < 4 ? p[i] : "";
}
std::string variantsOf(const std::string& tag) {
  const auto p = partsOf(tag);
  std::string out;
  for (size_t i = 1 + (scriptOf(tag).empty() ? 0 : 1) + (regionOf(tag).empty() ? 0 : 1); i < p.size(); ++i) out += (out.empty() ? "" : "-") + p[i];
  return out;
}

// The value of a key of the "u" extension. Empty but there for "true".
std::optional<std::string> keyword(const std::string& tag, const char* key) {
  UErrorCode status = U_ZERO_ERROR;
  const auto value = toIcu(tag).getUnicodeKeywordValue<std::string>(key, status);
  if (U_FAILURE(status) || value.empty()) return std::nullopt;
  return value == "true" || value == "yes" ? "" : value;
}

std::string firstDay(const std::string& s) {
  constexpr const char* kDays[] = {"sun", "mon", "tue", "wed", "thu", "fri", "sat", "sun"};
  return s.size() == 1 && s[0] >= '0' && s[0] <= '7' ? kDays[s[0] - '0'] : s;
}

Value construct(VM& vm, Args& args) {
  if (!args.isConstruct()) return vm.throwTypeError("Intl.Locale has to be called with 'new'");
  TRY(Shape* shape, shapeForNew(vm, args, Intrinsic::IntlLocalePrototype));
  if (!args[0].isString() && !args[0].isObject()) return vm.throwTypeError("the name of a language has to be a text");
  std::string tag;
  if (const auto* const other = asIntl<LocaleObject>(args[0])) {
    tag = other->tag;
  } else {
    TRY(const String* s, toString(vm, args[0]));
    tag = s->toUtf8();
  }
  TRY(Object* o, optionsFrom(vm, args[1], true));
  TRY(tag, canonicalTag(vm, tag));

  const auto part = [&](const char* name, bool (*isValid)(const std::string&)) -> std::optional<std::string> {
    TRY(const auto s, textOption(vm, o, name, {}));
    if (s && !isValid(*s)) return vm.throwRangeError("'" + *s + "' is no valid value of '" + name + "'");
    return s;
  };
  const auto isPlain = [](const std::string& s) { return s.find('-') == std::string::npos; };
  static const auto kIsPlain = isPlain;
  TRY(const auto language, part("language", [](const std::string& s) { return kIsPlain(s) && isLanguageTag(s); }));
  TRY(const auto script, part("script", [](const std::string& s) { return s.size() == 4 && kIsPlain(s) && !scriptOf("en-" + s).empty() && isLanguageTag("en-" + s); }));
  TRY(const auto region, part("region", [](const std::string& s) { return s.size() < 4 && kIsPlain(s) && isLanguageTag("en-" + s) && s.size() > 1; }));
  TRY(const auto variants, part("variants", [](const std::string& s) { return !s.empty() && isLanguageTag("en-" + s) && variantsOf("en-" + s) == s; }));
  if (language || script || region || variants) {
    const std::string base = baseOf(tag);
    std::string made = language.value_or(languageOf(base));
    for (const std::string& s : {script.value_or(scriptOf(base)), region.value_or(regionOf(base)), variants.value_or(variantsOf(base))}) {
      if (!s.empty()) made += "-" + s;
    }
    tag = made + tag.substr(base.size());
  }
  TRY(tag, canonicalTag(vm, tag));

  std::vector<std::pair<const char*, std::string>> keys;
  const auto add = [&](const char* key, const std::optional<std::string>& value) {
    if (value) keys.emplace_back(key, lower(*value));
  };
  TRY(const auto calendar, typeOption(vm, o, "calendar"));
  add("ca", calendar);
  TRY(const auto collation, typeOption(vm, o, "collation"));
  add("co", collation);
  TRY(auto day, textOption(vm, o, "firstDayOfWeek", {}));
  if (day) {
    day = firstDay(*day);
    if (day->size() < 3 || day->size() > 8 || !isLanguageTag("en-u-fw-" + *day)) return vm.throwRangeError("'" + *day + "' is no valid day");
  }
  add("fw", day);
  TRY(const auto cycle, textOption(vm, o, "hourCycle", {"h11", "h12", "h23", "h24"}));
  add("hc", cycle);
  TRY(const auto caseFirst, textOption(vm, o, "caseFirst", {"upper", "lower", "false"}));
  add("kf", caseFirst);
  TRY(const auto isNumeric, flagOption(vm, o, "numeric"));
  if (isNumeric) keys.emplace_back("kn", *isNumeric ? "true" : "false");
  TRY(const auto numbering, typeOption(vm, o, "numberingSystem"));
  add("nu", numbering);
  if (!keys.empty()) {
    UErrorCode status = U_ZERO_ERROR;
    icu::LocaleBuilder b;
    b.setLocale(toIcu(tag));
    for (const auto& [key, value] : keys) b.setUnicodeLocaleKeyword(key, value);
    const icu::Locale l = b.build(status);
    if (U_FAILURE(status)) return vm.throwRangeError("these options are not valid");
    TRY(tag, canonicalTag(vm, fromIcu(l)));
  }
  return vm.heap().make<LocaleObject>(shape, tag);
}

Value optionalText(VM& vm, const std::string& s) { return s.empty() ? Value() : Value(vm.string(s)); }

template <std::string (*F)(const std::string&)>
Value textGetter(VM& vm, Args& args) {
  TRY(const std::string tag, tagOf(vm, args));
  return optionalText(vm, F(tag));
}

// Those of the keys, as "nu".
struct CalendarKey { static constexpr const char* key = "ca"; };
struct CollationKey { static constexpr const char* key = "co"; };
struct CaseKey { static constexpr const char* key = "kf"; };
struct HourKey { static constexpr const char* key = "hc"; };
struct NumberingKey { static constexpr const char* key = "nu"; };
struct DayKey { static constexpr const char* key = "fw"; };
template <typename K>
Value keyGetter(VM& vm, Args& args) {
  TRY(const std::string tag, tagOf(vm, args));
  const auto v = keyword(tag, K::key);
  return v ? Value(vm.string(*v)) : Value();
}

template <bool Adds>
Value withLikely(VM& vm, Args& args) {
  TRY(const std::string tag, tagOf(vm, args));
  UErrorCode status = U_ZERO_ERROR;
  icu::Locale l = toIcu(tag);
  if (Adds) {
    l.addLikelySubtags(status);
  } else {
    l.minimizeSubtags(status);
  }
  const std::string made = U_FAILURE(status) ? tag : fromIcu(l);
  return vm.heap().make<LocaleObject>(vm.rootShape(vm.intrinsic(Intrinsic::IntlLocalePrototype)), made);
}

Value listOf(VM& vm, const std::vector<std::string>& list) {
  ValueList out(vm);
  for (const std::string& s : list) out.push(vm.string(s));
  return vm.arrayFrom(out);
}

Value getCalendars(VM& vm, Args& args) {
  TRY(const std::string tag, tagOf(vm, args));
  if (const auto own = keyword(tag, "ca")) return listOf(vm, {*own});
  UErrorCode status = U_ZERO_ERROR;
  const icu::LocalPointer<icu::StringEnumeration> names(icu::Calendar::getKeywordValuesForLocale("calendar", toIcu(tag), true, status));
  std::vector<std::string> out;
  while (const char* s = U_SUCCESS(status) ? names->next(nullptr, status) : nullptr) out.emplace_back(uloc_toUnicodeLocaleType("ca", s));
  return listOf(vm, out);
}
Value getCollations(VM& vm, Args& args) {
  TRY(const std::string tag, tagOf(vm, args));
  if (const auto own = keyword(tag, "co")) return listOf(vm, {*own});
  UErrorCode status = U_ZERO_ERROR;
  UEnumeration* const names = ucol_getKeywordValuesForLocale("collation", toIcu(tag).getName(), true, &status);
  std::vector<std::string> out;
  while (const char* s = U_SUCCESS(status) ? uenum_next(names, nullptr, &status) : nullptr) {
    const char* const name = uloc_toUnicodeLocaleType("co", s);
    if (const std::string known = name ? name : s; known != "standard" && known != "search") out.push_back(known);
  }
  uenum_close(names);
  std::sort(out.begin(), out.end());
  return listOf(vm, out);
}
Value getHourCycles(VM& vm, Args& args) {
  TRY(const std::string tag, tagOf(vm, args));
  if (const auto own = keyword(tag, "hc")) return listOf(vm, {*own});
  UErrorCode status = U_ZERO_ERROR;
  // A part of a country will do if there is nothing else.
  const auto part = keyword(tag, "sd");
  const std::string base = regionOf(tag).empty() && part && part->size() > 2 && !keyword(tag, "rg") ? languageOf(tag) + "-" + upper(part->substr(0, 2)) : tag;
  const icu::LocalPointer<icu::DateTimePatternGenerator> g(icu::DateTimePatternGenerator::createInstance(toIcu(base), status));
  const UDateFormatHourCycle cycle = U_SUCCESS(status) ? g->getDefaultHourCycle(status) : UDAT_HOUR_CYCLE_23;
  const char* const names[] = {"h11", "h12", "h23", "h24"};
  return listOf(vm, {names[cycle]});
}
Value getNumberingSystems(VM& vm, Args& args) {
  TRY(const std::string tag, tagOf(vm, args));
  if (const auto own = keyword(tag, "nu")) return listOf(vm, {*own});
  std::vector<std::string> out = {numberingSystems(tag)[0]};
  UErrorCode status = U_ZERO_ERROR;
  icu::Locale l = toIcu(withoutExtension(tag));
  l.setKeywordValue("numbers", "native", status);
  const icu::LocalPointer<icu::NumberingSystem> own(icu::NumberingSystem::createInstance(l, status));
  if (U_SUCCESS(status) && own.isValid() && !own->isAlgorithmic() && own->getName() != out[0]) out.emplace_back(own->getName());
  return listOf(vm, out);
}
Value getTimeZones(VM& vm, Args& args) {
  TRY(const std::string tag, tagOf(vm, args));
  const std::string region = regionOf(tag);
  if (region.empty()) return {};
  UErrorCode status = U_ZERO_ERROR;
  UEnumeration* const names = ucal_openTimeZoneIDEnumeration(UCAL_ZONE_TYPE_CANONICAL, region.c_str(), nullptr, &status);
  std::vector<std::string> out;
  while (const char* s = U_SUCCESS(status) ? uenum_next(names, nullptr, &status) : nullptr) out.emplace_back(s);
  uenum_close(names);
  std::sort(out.begin(), out.end());
  return listOf(vm, out);
}
Value getTextInfo(VM& vm, Args& args) {
  TRY(const std::string tag, tagOf(vm, args));
  Object* const o = vm.object();
  UErrorCode status = U_ZERO_ERROR;
  icu::Locale l = toIcu(tag);
  l.addLikelySubtags(status);
  const auto script = static_cast<UScriptCode>(u_getPropertyValueEnum(UCHAR_SCRIPT, l.getScript()));
  // Nobody knows for scripts without characters of their own.
  const bool isKnown = *l.getScript() && uscript_getUsage(script) != USCRIPT_USAGE_NOT_ENCODED && script > USCRIPT_INHERITED && script != USCRIPT_UNKNOWN;
  put(vm, o, "direction", isKnown ? Value(vm.string(std::string(uscript_isRightToLeft(script) ? "rtl" : "ltr"))) : Value());
  return o;
}
Value getWeekInfo(VM& vm, Args& args) {
  TRY(const std::string tag, tagOf(vm, args));
  UErrorCode status = U_ZERO_ERROR;
  const icu::LocalPointer<icu::Calendar> c(icu::Calendar::createInstance(toIcu(tag), status));
  if (U_FAILURE(status)) return vm.throwRangeError("there is no calendar for this language");
  // Monday is the first here, but Sunday there.
  const auto day = [](int d) { return d == UCAL_SUNDAY ? 7 : d - 1; };
  Object* const o = vm.object();
  put(vm, o, "firstDay", day(c->getFirstDayOfWeek(status)));
  ValueList weekend(vm);
  for (const int d : {2, 3, 4, 5, 6, 7, 1}) {
    const UCalendarWeekdayType type = c->getDayOfWeekType(static_cast<UCalendarDaysOfWeek>(d), status);
    if (type == UCAL_WEEKEND || type == UCAL_WEEKEND_CEASE) weekend.push(day(d));
  }
  put(vm, o, "weekend", vm.arrayFrom(weekend));
  return o;
}

}  // namespace

void setupLocale(VM& v, Object* intl) {
  NativeFunction* const c = defineClass(v, intl, "Locale", construct, Intrinsic::IntlLocalePrototype);
  c->setDirect(v, v.names.length, 1, kConfigurable);
  Object* const p = v.intrinsic(Intrinsic::IntlLocalePrototype);
  defineFunctions(v, p, {
      {"getCalendars", getCalendars, 0},
      {"getCollations", getCollations, 0},
      {"getHourCycles", getHourCycles, 0},
      {"getNumberingSystems", getNumberingSystems, 0},
      {"getTextInfo", getTextInfo, 0},
      {"getTimeZones", getTimeZones, 0},
      {"getWeekInfo", getWeekInfo, 0},
      {"maximize", withLikely<true>, 0},
      {"minimize", withLikely<false>, 0},
      {"toString", [](VM& vm, Args& args) -> Value {
         TRY(const std::string tag, tagOf(vm, args));
         return vm.string(tag);
       }, 0},
  });
  defineGetter(v, p, "baseName", textGetter<baseOf>);
  defineGetter(v, p, "calendar", keyGetter<CalendarKey>);
  defineGetter(v, p, "caseFirst", keyGetter<CaseKey>);
  defineGetter(v, p, "collation", keyGetter<CollationKey>);
  defineGetter(v, p, "firstDayOfWeek", keyGetter<DayKey>);
  defineGetter(v, p, "hourCycle", keyGetter<HourKey>);
  defineGetter(v, p, "language", textGetter<languageOf>);
  defineGetter(v, p, "numberingSystem", keyGetter<NumberingKey>);
  defineGetter(v, p, "numeric", [](VM& vm, Args& args) -> Value {
    TRY(const std::string tag, tagOf(vm, args));
    const auto value = keyword(tag, "kn");
    return value && value->empty();
  });
  defineGetter(v, p, "region", textGetter<regionOf>);
  defineGetter(v, p, "script", textGetter<scriptOf>);
  defineGetter(v, p, "variants", textGetter<variantsOf>);
}

}  // namespace twb::js::intl
