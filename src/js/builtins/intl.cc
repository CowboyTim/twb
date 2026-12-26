#include "js/builtins/intl.h"

#include <unicode/calendar.h>
#include <unicode/localpointer.h>
#include <unicode/numsys.h>
#include <unicode/strenum.h>
#include <unicode/ucal.h>
#include <unicode/ucol.h>
#include <unicode/ucurr.h>
#include <unicode/uenum.h>
#include <unicode/uloc.h>

#include <algorithm>
#include <cmath>

namespace twb::js {
namespace intl {

std::string lower(std::string s) {
  for (char& c : s) c = c >= 'A' && c <= 'Z' ? static_cast<char>(c + 32) : c;
  return s;
}
std::string upper(std::string s) {
  for (char& c : s) c = c >= 'a' && c <= 'z' ? static_cast<char>(c - 32) : c;
  return s;
}

// ---- Language tags ----

namespace {

bool isAlpha(char c) { return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z'); }
bool isDigit(char c) { return c >= '0' && c <= '9'; }
bool isAlnum(char c) { return isAlpha(c) || isDigit(c); }
bool allOf(const std::string& s, bool (*f)(char)) { return std::all_of(s.begin(), s.end(), f); }

std::vector<std::string> split(const std::string& s) {
  std::vector<std::string> out(1);
  for (const char c : s) {
    if (c == '-') {
      out.emplace_back();
    } else {
      out.back() += c;
    }
  }
  return out;
}

bool isVariant(const std::string& s) { return (s.size() >= 5 && s.size() <= 8) || (s.size() == 4 && isDigit(s[0])); }

// language, script, region and variants. Moves `i` behind them.
bool readLanguage(const std::vector<std::string>& s, size_t& i) {
  if (i >= s.size() || !allOf(s[i], isAlpha) || s[i].size() < 2 || s[i].size() == 4 || s[i].size() > 8) return false;
  ++i;
  if (i < s.size() && s[i].size() == 4 && allOf(s[i], isAlpha)) ++i;
  if (i < s.size() && ((s[i].size() == 2 && allOf(s[i], isAlpha)) || (s[i].size() == 3 && allOf(s[i], isDigit)))) ++i;
  std::set<std::string> seen;
  for (; i < s.size() && isVariant(s[i]); ++i) {
    if (!seen.insert(lower(s[i])).second) return false;
  }
  return true;
}

}  // namespace

bool isLanguageTag(const std::string& tag) {
  const std::vector<std::string> s = split(tag);
  for (const std::string& part : s) {
    if (part.empty() || part.size() > 8 || !allOf(part, isAlnum)) return false;
  }
  size_t i = 0;
  if (!readLanguage(s, i)) return false;
  std::set<char> seen;
  while (i < s.size()) {
    if (s[i].size() != 1) return false;
    const char kind = lower(s[i])[0];
    ++i;
    if (kind == 'x') return i < s.size();
    if (!seen.insert(kind).second) return false;
    const size_t start = i;
    if (kind == 'u') {
      while (i < s.size() && s[i].size() >= 3) ++i;
      while (i < s.size() && s[i].size() == 2) {
        if (!isAlpha(s[i][1])) return false;
        ++i;
        while (i < s.size() && s[i].size() >= 3) ++i;
      }
    } else if (kind == 't') {
      if (i < s.size() && s[i].size() > 1 && allOf(s[i], isAlpha) && !readLanguage(s, i)) return false;
      while (i < s.size() && s[i].size() == 2) {
        if (!isAlpha(s[i][0]) || !isDigit(s[i][1])) return false;
        const size_t value = ++i;
        while (i < s.size() && s[i].size() >= 3) ++i;
        if (i == value) return false;
      }
    } else {
      while (i < s.size() && s[i].size() >= 2) ++i;
    }
    if (i == start) return false;
  }
  return true;
}

icu::Locale toIcu(const std::string& tag) {
  UErrorCode status = U_ZERO_ERROR;
  icu::Locale l = icu::Locale::forLanguageTag(tag, status);
  return U_FAILURE(status) ? icu::Locale::getEnglish() : l;
}
std::string fromIcu(const icu::Locale& l) {
  UErrorCode status = U_ZERO_ERROR;
  auto s = l.toLanguageTag<std::string>(status);
  return U_FAILURE(status) ? "und" : s;
}

std::string canonicalTag(VM& vm, const std::string& tag) {
  const auto fail = [&] { return vm.throwRangeError("'" + tag + "' is no valid name of a language"); };
  if (tag.size() > 1000 || !isLanguageTag(tag)) return fail();
  // Small letters, as ICU takes the first of several values and compares them.
  UErrorCode status = U_ZERO_ERROR;
  icu::Locale l = icu::Locale::forLanguageTag(lower(tag), status);
  l.canonicalize(status);
  if (U_FAILURE(status) || l.isBogus()) return fail();
  auto out = l.toLanguageTag<std::string>(status);
  if (U_FAILURE(status)) return fail();
  return out;
}

bool readLocales(VM& vm, Value locales, std::vector<std::string>& out) {
  if (locales.isUndefined()) return true;
  const auto add = [&](Value v) -> bool {
    std::string tag;
    if (const auto* const l = asIntl<LocaleObject>(v)) {
      tag = l->tag;
    } else {
      TRY(const String* s, toString(vm, v));
      tag = s->toUtf8();
    }
    TRY(const std::string canonical, canonicalTag(vm, tag));
    if (std::find(out.begin(), out.end(), canonical) == out.end()) out.push_back(canonical);
    return true;
  };
  if (locales.isString() || asIntl<LocaleObject>(locales)) return add(locales);
  TRY(Object* o, toObject(vm, locales));
  TRY(const double length, lengthOf(vm, o));
  for (double i = 0; i < length; ++i) {
    if (!vm.checkLimits()) return false;
    TRY(const PropertyKey key, keyFromNumber(vm, i));
    TRY(const bool isThere, o->hasProperty(vm, key));
    if (!isThere) continue;
    TRY(const Value v, o->get(vm, key));
    if (!v.isString() && !v.isObject()) return vm.throwTypeError("the name of a language has to be a text");
    if (!add(v)) return false;
  }
  return true;
}

namespace {

// All languages that ICU knows something about.
const std::set<std::string>& available() {
  static const std::set<std::string>* const all = [] {
    auto* const out = new std::set<std::string>;
    UErrorCode status = U_ZERO_ERROR;
    UEnumeration* const list = uloc_openAvailableByType(ULOC_AVAILABLE_WITH_LEGACY_ALIASES, &status);
    while (const char* name = uenum_next(list, nullptr, &status)) {
      const icu::Locale l(name);
      const std::string tag = fromIcu(l);
      out->insert(tag);
      if (l.getScript()[0] && l.getCountry()[0]) out->insert(std::string(l.getLanguage()) + "-" + l.getCountry());
    }
    uenum_close(list);
    out->erase("und");
    out->erase("en-US-POSIX");
    out->erase("en-US-u-va-posix");
    return out;
  }();
  return *all;
}

// Where the "u" extension of a tag starts and ends.
std::pair<size_t, size_t> extensionOf(const std::string& tag) {
  const std::vector<std::string> s = split(tag);
  size_t at = 0, start = std::string::npos;
  for (const std::string& part : s) {
    if (part.size() == 1 && start != std::string::npos) return {start, at - 1};
    if (part == "x") break;
    if (part == "u") start = at - 1;
    at += part.size() + 1;
  }
  return start == std::string::npos ? std::pair(tag.size(), tag.size()) : std::pair(start, tag.size());
}

// The values of the keys in it.
std::map<std::string, std::string> keywordsOf(const std::string& tag) {
  const auto [from, to] = extensionOf(tag);
  std::map<std::string, std::string> out;
  std::string* value = nullptr;
  if (from == to) return out;
  for (const std::string& part : split(tag.substr(from + 1, to - from - 1))) {
    if (part.size() == 2) {
      value = &out[part];
    } else if (value && part.size() > 2) {
      *value += (value->empty() ? "" : "-") + part;
    }
  }
  return out;
}

std::string bestAvailable(std::string tag) {
  while (!available().contains(tag)) {
    size_t cut = tag.rfind('-');
    if (cut == std::string::npos) return "";
    if (cut >= 2 && tag[cut - 2] == '-') cut -= 2;
    tag.resize(cut);
  }
  return tag;
}

constexpr const char* kDefaultLocale = "en-US";

}  // namespace

std::string withoutExtension(const std::string& tag) {
  const auto [from, to] = extensionOf(tag);
  return tag.substr(0, from) + tag.substr(to);
}

Resolved resolveLocale(const std::vector<std::string>& requested, std::vector<Extension>& extensions) {
  Resolved r;
  std::map<std::string, std::string> keywords;
  for (const std::string& tag : requested) {
    r.data = bestAvailable(withoutExtension(tag));
    if (r.data.empty()) continue;
    keywords = keywordsOf(tag);
    break;
  }
  if (r.data.empty()) r.data = kDefaultLocale;
  std::string shown;
  for (Extension& e : extensions) {
    const std::vector<std::string> choices = e.choices(r.data);
    const auto has = [&](const std::string& s) { return std::find(choices.begin(), choices.end(), s) != choices.end(); };
    e.value = choices.empty() ? "" : choices[0];
    std::string text;
    if (const auto it = keywords.find(e.key); it != keywords.end()) {
      const std::string wanted = it->second.empty() ? "true" : it->second;
      if (has(wanted)) {
        e.value = wanted;
        text = std::string("-") + e.key + (wanted == "true" ? "" : "-" + wanted);
      }
    }
    if (e.option) {
      std::string wanted = lower(*e.option);
      if (const char* const other = uloc_toUnicodeLocaleType(e.key, wanted.c_str())) wanted = other;
      if (wanted != e.value && has(wanted)) {
        e.value = wanted;
        text.clear();
      }
    }
    shown += text;
  }
  r.locale = r.data;
  if (!shown.empty()) r.locale += "-u" + shown;
  return r;
}

Value supportedLocalesOf(VM& vm, Args& args) {
  std::vector<std::string> list;
  TRY_VOID(readLocales(vm, args[0], list));
  TRY(Object* options, optionsFrom(vm, args[1], true));
  TRY_VOID(readMatcher(vm, options));
  ValueList out(vm);
  for (const std::string& tag : list) {
    if (!bestAvailable(withoutExtension(tag)).empty()) out.push(vm.string(tag));
  }
  return vm.arrayFrom(out);
}

namespace {

std::vector<std::string> namesIn(icu::StringEnumeration* list) {
  const icu::LocalPointer<icu::StringEnumeration> owner(list);
  std::vector<std::string> out;
  UErrorCode status = U_ZERO_ERROR;
  while (const char* s = list ? list->next(nullptr, status) : nullptr) out.emplace_back(s);
  return out;
}

void sortUnique(std::vector<std::string>& v) {
  std::sort(v.begin(), v.end());
  v.erase(std::unique(v.begin(), v.end()), v.end());
}

const std::vector<std::string>& allNumberingSystems() {
  static const auto* const all = [] {
    UErrorCode status = U_ZERO_ERROR;
    auto* const out = new std::vector<std::string>;
    for (std::string& s : namesIn(icu::NumberingSystem::getAvailableNames(status))) {
      UErrorCode own = U_ZERO_ERROR;
      const icu::LocalPointer<icu::NumberingSystem> system(icu::NumberingSystem::createInstanceByName(s.c_str(), own));
      if (U_SUCCESS(own) && system.isValid() && !system->isAlgorithmic()) out->push_back(std::move(s));
    }
    sortUnique(*out);
    return out;
  }();
  return *all;
}

std::string calendarName(const std::string& s) {
  const char* const name = uloc_toUnicodeLocaleType("ca", s.c_str());
  return name ? name : s;
}

}  // namespace

std::vector<std::string> numberingSystems(const std::string& locale) {
  UErrorCode status = U_ZERO_ERROR;
  const icu::LocalPointer<icu::NumberingSystem> own(icu::NumberingSystem::createInstance(toIcu(locale), status));
  std::vector<std::string> out = {U_SUCCESS(status) && own.isValid() && !own->isAlgorithmic() ? own->getName() : "latn"};
  out.insert(out.end(), allNumberingSystems().begin(), allNumberingSystems().end());
  return out;
}

std::vector<std::string> allCalendars() {
  static const auto* const all = [] {
    UErrorCode status = U_ZERO_ERROR;
    auto* const out = new std::vector<std::string>;
    for (const std::string& s : namesIn(icu::Calendar::getKeywordValuesForLocale("calendar", icu::Locale::getRoot(), false, status))) {
      // These two depend on what somebody has seen in the sky.
      if (const std::string name = calendarName(s); name != "islamic" && name != "islamic-rgsa") out->push_back(name);
    }
    sortUnique(*out);
    return out;
  }();
  return *all;
}

std::vector<std::string> calendars(const std::string& locale) {
  UErrorCode status = U_ZERO_ERROR;
  std::vector<std::string> out;
  for (const std::string& s : namesIn(icu::Calendar::getKeywordValuesForLocale("calendar", toIcu(locale), true, status))) out.push_back(calendarName(s));
  std::erase_if(out, [](const std::string& s) { return s == "islamic" || s == "islamic-rgsa"; });
  if (out.empty()) out.emplace_back("gregory");
  for (const std::string& s : allCalendars()) {
    if (std::find(out.begin(), out.end(), s) == out.end()) out.push_back(s);
  }
  return out;
}

// ---- Options ----

Object* optionsFrom(VM& vm, Value v, bool converts) {
  if (v.isUndefined()) return vm.objectWith(nullptr);
  if (v.isObject()) return v.asObject();
  if (converts) return toObject(vm, v);
  return vm.throwTypeError("the options are no object");
}

std::optional<std::string> textOption(VM& vm, Object* o, const char* name, std::initializer_list<const char*> allowed, std::optional<std::string> fallback) {
  TRY(const Value v, o->get(vm, vm.key(name)));
  if (v.isUndefined()) return fallback;
  TRY(const String* s, toString(vm, v));
  std::string text = s->toUtf8();
  if (allowed.size() > 0 && std::none_of(allowed.begin(), allowed.end(), [&](const char* a) { return text == a; })) {
    return vm.throwRangeError("'" + text + "' is no valid value of '" + name + "'");
  }
  return text;
}

std::optional<bool> flagOption(VM& vm, Object* o, const char* name) {
  TRY(const Value v, o->get(vm, vm.key(name)));
  return v.isUndefined() ? std::nullopt : std::optional(toBoolean(v));
}

std::optional<int> numberFrom(VM& vm, Value v, const char* name, int min, int max, std::optional<int> fallback) {
  if (v.isUndefined()) return fallback;
  TRY(const double d, toNumber(vm, v));
  if (!(d >= min && d <= max)) return vm.throwRangeError(std::string("the value of '") + name + "' is out of range");
  return static_cast<int>(std::floor(d));
}
std::optional<int> numberOption(VM& vm, Object* o, const char* name, int min, int max, std::optional<int> fallback) {
  TRY(const Value v, o->get(vm, vm.key(name)));
  return numberFrom(vm, v, name, min, max, fallback);
}

bool readMatcher(VM& vm, Object* o) {
  textOption(vm, o, "localeMatcher", {"lookup", "best fit"});
  return !vm.hasException();
}

std::optional<std::string> typeOption(VM& vm, Object* o, const char* name) {
  TRY(const auto s, textOption(vm, o, name, {}));
  if (!s) return s;
  for (const std::string& part : split(*s)) {
    if (part.size() < 3 || part.size() > 8 || !allOf(part, isAlnum)) return vm.throwRangeError("'" + *s + "' is no valid value of '" + name + "'");
  }
  return lower(*s);
}

void put(VM& vm, Object* o, const char* name, Value v) { o->createData(vm, vm.key(name), v); }
void put(VM& vm, Object* o, const char* name, const std::string& s) { put(vm, o, name, Value(vm.string(s))); }

// ---- Parts ----

std::vector<Part> flatten(std::vector<Part> parts, int32_t length) {
  std::stable_sort(parts.begin(), parts.end(), [](const Part& a, const Part& b) { return a.end - a.start > b.end - b.start; });
  std::vector<size_t> owner(static_cast<size_t>(length), SIZE_MAX);
  for (size_t i = 0; i < parts.size(); ++i) {
    for (int32_t at = parts[i].start; at < parts[i].end; ++at) owner[static_cast<size_t>(at)] = i;
  }
  std::vector<Part> out;
  for (size_t at = 0; at < owner.size(); ++at) {
    const auto here = static_cast<int32_t>(at);
    if (at > 0 && owner[at] == owner[at - 1]) {
      ++out.back().end;
    } else {
      out.push_back({owner[at] == SIZE_MAX ? "literal" : parts[owner[at]].type, here, here + 1});
    }
  }
  return out;
}

void setSources(std::vector<Part>& parts, const std::optional<Part>& start, const std::optional<Part>& end) {
  // Text that is between two kinds gets divided.
  std::vector<Part> out;
  for (const Part& p : parts) {
    for (int32_t at = p.start; at < p.end; ++at) {
      const auto isIn = [&](const std::optional<Part>& span) { return span && at >= span->start && at < span->end; };
      const char* const source = isIn(start) ? "startRange" : isIn(end) ? "endRange" : "shared";
      if (at > p.start && out.back().source == source) {
        ++out.back().end;
      } else {
        out.push_back({p.type, at, at + 1, source});
      }
    }
  }
  parts = std::move(out);
}

Value partsToJs(VM& vm, const icu::UnicodeString& text, const std::vector<Part>& parts, const char* unit) {
  ValueList list(vm);
  for (const Part& p : parts) {
    Object* const o = vm.object();
    list.push(o);
    put(vm, o, "type", std::string(p.type));
    put(vm, o, "value", textOf(vm, icu::UnicodeString(text, p.start, p.end - p.start)));
    if (unit && std::string_view(p.type) != "literal") put(vm, o, "unit", std::string(unit));
    if (p.source) put(vm, o, "source", std::string(p.source));
  }
  return vm.arrayFrom(list);
}

// ---- Setting it up ----

NativeFunction* defineClass(VM& vm, Object* intl, const char* name, NativeCode code, Intrinsic i) {
  Object* const p = makeIntrinsic(vm, i);
  NativeFunction* const c = makeNative(vm, code, vm.key(name), 0, true);
  c->setDirect(vm, vm.names.prototype, p, 0);
  p->setDirect(vm, vm.names.constructor, c, kHidden);
  intl->setDirect(vm, vm.key(name), c, kHidden);
  defineTag(vm, p, (std::string("Intl.") + name).c_str());
  if (i != Intrinsic::IntlLocalePrototype) defineFunctions(vm, c, {{"supportedLocalesOf", supportedLocalesOf, 1}});
  return c;
}

namespace {
// The symbol under which such an object keeps the real one.
PropertyKey legacyKey(VM& vm) {
  const Value v = vm.intrinsic(Intrinsic::IntlLegacy)->get(vm, vm.key("symbol"));
  return v.asSymbol();
}
}  // namespace

Value finishLegacy(VM& vm, Args& args, Intrinsic prototype, Object* made) {
  if (args.isConstruct() || !args.thisValue.isObject()) return made;
  TRY(const bool isOne, ordinaryHasInstance(vm, vm.intrinsic(prototype)->get(vm, vm.names.constructor), args.thisValue));
  if (!isOne) return made;
  PropertyDescriptor d = PropertyDescriptor::data(made, 0);
  TRY(const bool isDone, args.thisValue.asObject()->defineOwnProperty(vm, legacyKey(vm), d));
  if (!isDone) return vm.throwTypeError("the object cannot be changed");
  return args.thisValue;
}

Value unwrapLegacy(VM& vm, Value v, Intrinsic prototype, Kind kind) {
  if (!v.isObject()) return vm.throwTypeError("'this' is not an object");
  const auto isRight = [&](Value o) {
    const auto* const i = as<IntlObject>(o);
    return i && i->kind == kind;
  };
  if (!isRight(v)) {
    TRY(const bool isOne, ordinaryHasInstance(vm, vm.intrinsic(prototype)->get(vm, vm.names.constructor), v));
    if (isOne) {
      TRY(v, v.asObject()->get(vm, legacyKey(vm)));
    }
  }
  return isRight(v) ? v : Value(vm.throwTypeError("'this' has no such format"));
}

namespace {

Value getCanonicalLocales(VM& vm, Args& args) {
  std::vector<std::string> list;
  TRY_VOID(readLocales(vm, args[0], list));
  ValueList out(vm);
  for (const std::string& s : list) out.push(vm.string(s));
  return vm.arrayFrom(out);
}

std::vector<std::string> collations() {
  UErrorCode status = U_ZERO_ERROR;
  UEnumeration* const list = ucol_getKeywordValues("collation", &status);
  std::vector<std::string> out;
  while (const char* s = U_SUCCESS(status) ? uenum_next(list, nullptr, &status) : nullptr) {
    const char* const name = uloc_toUnicodeLocaleType("co", s);
    if (const std::string known = name ? name : s; known != "standard" && known != "search") out.push_back(known);
  }
  uenum_close(list);
  return out;
}

std::vector<std::string> currencies() {
  UErrorCode status = U_ZERO_ERROR;
  UEnumeration* const list = ucurr_openISOCurrencies(UCURR_ALL, &status);
  std::vector<std::string> out;
  while (const char* s = U_SUCCESS(status) ? uenum_next(list, nullptr, &status) : nullptr) {
    // Some have never been used, and have no name either.
    icu::UnicodeString code(s, -1, US_INV);
    int32_t length = 0;
    UErrorCode own = U_ZERO_ERROR;
    ucurr_getName(code.getTerminatedBuffer(), "en", UCURR_LONG_NAME, nullptr, &length, &own);
    if (own != U_USING_DEFAULT_WARNING && U_SUCCESS(own)) out.emplace_back(s);
  }
  uenum_close(list);
  return out;
}

std::vector<std::string> timeZones() {
  UErrorCode status = U_ZERO_ERROR;
  UEnumeration* const list = ucal_openTimeZoneIDEnumeration(UCAL_ZONE_TYPE_CANONICAL, nullptr, nullptr, &status);
  std::vector<std::string> out;
  while (const char* s = U_SUCCESS(status) ? uenum_next(list, nullptr, &status) : nullptr) {
    const std::string name = s;
    if (name == "Etc/Unknown" || name.starts_with("SystemV/") || (name.find('/') == std::string::npos && name != "UTC")) continue;
    out.push_back(name == "Etc/UTC" || name == "Etc/GMT" ? "UTC" : name);
  }
  uenum_close(list);
  return out;
}

Value supportedValuesOf(VM& vm, Args& args) {
  TRY(const String* s, toString(vm, args[0]));
  const std::string what = s->toUtf8();
  std::vector<std::string> list;
  if (what == "calendar") {
    list = allCalendars();
  } else if (what == "collation") {
    list = collations();
  } else if (what == "currency") {
    list = currencies();
  } else if (what == "numberingSystem") {
    list = allNumberingSystems();
  } else if (what == "timeZone") {
    list = timeZones();
  } else if (what == "unit") {
    for (const char* u : kUnits) list.emplace_back(u);
  } else {
    return vm.throwRangeError("'" + what + "' is nothing to have a list of");
  }
  sortUnique(list);
  ValueList out(vm);
  for (const std::string& item : list) out.push(vm.string(item));
  return vm.arrayFrom(out);
}

}  // namespace
}  // namespace intl

void setupIntl(VM& vm) {
  Object* const o = vm.object();
  vm.realm()->global->setDirect(vm, vm.key("Intl"), o, kHidden);
  defineTag(vm, o, "Intl");
  defineFunctions(vm, o, {{"getCanonicalLocales", intl::getCanonicalLocales, 1}, {"supportedValuesOf", intl::supportedValuesOf, 1}});
  Object* const legacy = makeIntrinsic(vm, Intrinsic::IntlLegacy);
  legacy->setDirect(vm, vm.key("symbol"), vm.symbol(vm.string(Chars("IntlLegacyConstructedSymbol"))), 0);
  intl::setupLocale(vm, o);
  intl::setupNumberFormat(vm, o);
  intl::setupDateTimeFormat(vm, o);
  intl::setupTexts(vm, o);
}

}  // namespace twb::js
