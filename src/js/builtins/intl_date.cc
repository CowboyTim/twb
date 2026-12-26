#include <unicode/calendar.h>
#include <unicode/dtitvfmt.h>
#include <unicode/dtptngen.h>
#include <unicode/gregocal.h>
#include <unicode/localpointer.h>
#include <unicode/smpdtfmt.h>
#include <unicode/timezone.h>
#include <unicode/udateintervalformat.h>
#include <unicode/uloc.h>

#include <algorithm>
#include <cmath>

#include "js/builtins/intl.h"

namespace twb::js::intl {
namespace {

Thrown failed(VM& vm) { return vm.throwRangeError("this date cannot be written"); }

double now() {
  timespec t{};
  ::clock_gettime(CLOCK_REALTIME, &t);
  return std::floor(static_cast<double>(t.tv_sec) * 1e3 + static_cast<double>(t.tv_nsec) / 1e6);
}

// The parts that can be asked for, in the order in which they are read. The letters are
// those of the patterns that ICU uses.
struct Component {
  const char* name;
  std::initializer_list<std::pair<const char*, const char*>> values;
  const char* letters;  // that stand for it in a pattern
  bool isDate, isTime;  // whether nothing else has to be shown then
};
const Component kComponents[] = {
    {"weekday", {{"narrow", "EEEEE"}, {"short", "EEE"}, {"long", "EEEE"}}, "Eec", true, false},
    {"era", {{"narrow", "GGGGG"}, {"short", "GGG"}, {"long", "GGGG"}}, "G", false, false},
    {"year", {{"2-digit", "yy"}, {"numeric", "y"}}, "yYurU", true, false},
    {"month", {{"2-digit", "MM"}, {"numeric", "M"}, {"narrow", "MMMMM"}, {"short", "MMM"}, {"long", "MMMM"}}, "ML", true, false},
    {"day", {{"2-digit", "dd"}, {"numeric", "d"}}, "d", true, false},
    {"dayPeriod", {{"narrow", "BBBBB"}, {"short", "B"}, {"long", "BBBB"}}, "bB", false, true},
    {"hour", {{"2-digit", "jj"}, {"numeric", "j"}}, "hHkK", false, true},
    {"minute", {{"2-digit", "mm"}, {"numeric", "m"}}, "m", false, true},
    {"second", {{"2-digit", "ss"}, {"numeric", "s"}}, "s", false, true},
    {"fractionalSecondDigits", {}, "S", false, true},
    {"timeZoneName", {{"short", "z"}, {"long", "zzzz"}, {"shortOffset", "O"}, {"longOffset", "OOOO"}, {"shortGeneric", "v"}, {"longGeneric", "vvvv"}}, "zOv", false, false}};

class DateTimeFormat final : public IntlObject {
 public:
  static constexpr Kind kKind = Kind::DateTimeFormat;
  static constexpr const char* kName = "DateTimeFormat";
  explicit DateTimeFormat(Shape* shape) : IntlObject(shape, kKind) {}
  void trace(Tracer& t) override {
    Object::trace(t);
    t.visit(bound);
  }
  std::string locale, calendar, numbering, timeZone, hourCycle, dateStyle, timeStyle;
  icu::Locale icuLocale;
  icu::UnicodeString pattern;
  std::unique_ptr<icu::SimpleDateFormat> formatter;
  std::unique_ptr<icu::DateIntervalFormat> interval;  // made when it is needed
  NativeFunction* bound = nullptr;
};

// The letters of a pattern, without what is quoted.
std::u16string lettersOf(const icu::UnicodeString& pattern) {
  std::u16string out;
  bool isQuoted = false;
  for (int32_t i = 0; i < pattern.length(); ++i) {
    const char16_t c = pattern[i];
    if (c == '\'') {
      isQuoted = !isQuoted;
    } else if (!isQuoted && ((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z'))) {
      out += c;
    }
  }
  return out;
}

char16_t hourLetter(const std::string& cycle) { return cycle == "h11" ? 'K' : cycle == "h12" ? 'h' : cycle == "h23" ? 'H' : 'k'; }
bool isHour(char16_t c) { return c == 'h' || c == 'H' || c == 'k' || c == 'K'; }
std::string cycleOf(const icu::UnicodeString& pattern) {
  for (const char16_t c : lettersOf(pattern)) {
    if (c == 'K') return "h11";
    if (c == 'h') return "h12";
    if (c == 'H') return "h23";
    if (c == 'k') return "h24";
  }
  return "";
}
// The generator thinks in 12 or 24 hours. Which hour is the first is up to us.
void setHours(icu::UnicodeString& pattern, char16_t letter) {
  bool isQuoted = false;
  for (int32_t i = 0; i < pattern.length(); ++i) {
    if (pattern[i] == '\'') isQuoted = !isQuoted;
    if (!isQuoted && isHour(pattern[i])) pattern.setCharAt(i, letter);
  }
}

// "+01:30" and the like, or nothing. ICU calls it "GMT+01:30".
std::optional<std::string> offsetZone(const std::string& s) {
  const auto digit = [&](size_t i) { return i < s.size() && s[i] >= '0' && s[i] <= '9'; };
  if (s.empty() || (s[0] != '+' && s[0] != '-') || !digit(1) || !digit(2)) return std::nullopt;
  const std::string hours = s.substr(1, 2);
  std::string minutes = "00";
  if (s.size() == 5 && digit(3) && digit(4)) {
    minutes = s.substr(3, 2);
  } else if (s.size() == 6 && s[3] == ':' && digit(4) && digit(5)) {
    minutes = s.substr(4, 2);
  } else if (s.size() != 3) {
    return std::nullopt;
  }
  if (hours > "23" || minutes > "59") return std::nullopt;
  return (hours == "00" && minutes == "00" ? '+' : s[0]) + hours + ":" + minutes;
}

// All names of time zones, by what they are in small letters.
const std::map<std::string, std::string>& zones() {
  static const auto* const all = [] {
    auto* const out = new std::map<std::string, std::string>;
    UErrorCode status = U_ZERO_ERROR;
    const icu::LocalPointer<icu::StringEnumeration> list(icu::TimeZone::createEnumeration(status));
    while (const char* s = U_SUCCESS(status) ? list->next(nullptr, status) : nullptr) {
      const std::string name = s;
      // Some names are only known to ICU.
      if (name.starts_with("SystemV/") || name == "Etc/Unknown" || (name.size() == 3 && name != "UTC" && name != "GMT" && name != "UCT" && name != "PRC" && name != "ROC" && name != "ROK" && name != "EST" && name != "MST" && name != "HST" && name != "CET" && name != "EET" && name != "MET" && name != "WET")) continue;
      out->emplace(lower(name), name);
    }
    return out;
  }();
  return *all;
}

std::string systemZone() {
  const icu::LocalPointer<icu::TimeZone> zone(icu::TimeZone::createDefault());
  icu::UnicodeString id;
  zone->getID(id);
  std::string s;
  id.toUTF8String(s);
  if (const auto it = zones().find(lower(s)); it != zones().end()) return it->second;
  return "UTC";
}

// Turns the default into what the options say, with the letters of a skeleton.
bool readComponents(VM& vm, Object* o, std::string& skeleton, std::set<std::string>& given) {
  for (const Component& p : kComponents) {
    if (p.values.size() == 0) {
      TRY(const auto digits, numberOption(vm, o, p.name, 1, 3, {}));
      if (!digits) continue;
      skeleton += std::string(static_cast<size_t>(*digits), 'S');
      given.insert(p.name);
      continue;
    }
    TRY(const auto text, textOption(vm, o, p.name, {}));
    if (!text) continue;
    const auto* const found = std::find_if(p.values.begin(), p.values.end(), [&](const auto& v) { return *text == v.first; });
    if (found == p.values.end()) return vm.throwRangeError("'" + *text + "' is no valid value of '" + p.name + "'");
    skeleton += found->second;
    given.insert(p.name);
  }
  return true;
}

enum class Required : uint8_t { Any, Date, Time };

DateTimeFormat* makeDateFormat(VM& vm, Shape* shape, Value locales, Value options, Required required, DateDefaults defaults) {
  std::vector<std::string> requested;
  TRY_VOID(readLocales(vm, locales, requested));
  TRY(Object* o, optionsFrom(vm, options, true));
  TRY_VOID(readMatcher(vm, o));
  TRY(const auto calendar, typeOption(vm, o, "calendar"));
  TRY(const auto numbering, typeOption(vm, o, "numberingSystem"));
  TRY(const auto hour12, flagOption(vm, o, "hour12"));
  TRY(const auto hourCycle, textOption(vm, o, "hourCycle", {"h11", "h12", "h23", "h24"}));
  std::vector<Extension> extensions = {
      {"ca", calendar, calendars},
      {"hc", hour12 ? std::nullopt : hourCycle, [](const std::string&) { return std::vector<std::string>{"", "h11", "h12", "h23", "h24"}; }},
      {"nu", numbering, numberingSystems}};
  Resolved r = resolveLocale(requested, extensions);
  if (hour12) {
    // Then the language has nothing to say about it.
    if (const size_t at = r.locale.find("-hc-h"); at != std::string::npos) r.locale.erase(at, 7);
    if (r.locale.ends_with("-u")) r.locale.resize(r.locale.size() - 2);
    extensions[1].value = "";
  }

  TRY(const Value zone, o->get(vm, vm.key("timeZone")));
  std::string zoneName, zoneId;
  if (zone.isUndefined()) {
    zoneName = zoneId = systemZone();
  } else {
    TRY(const String* s, toString(vm, zone));
    const std::string text = s->toUtf8();
    if (const auto offset = offsetZone(text)) {
      zoneName = *offset;
      zoneId = "GMT" + *offset;
    } else if (const auto it = zones().find(lower(text)); it != zones().end()) {
      zoneName = zoneId = it->second;
    } else {
      return vm.throwRangeError("'" + text + "' is no time zone");
    }
  }

  std::string skeleton;
  std::set<std::string> given;
  TRY_VOID(readComponents(vm, o, skeleton, given));
  textOption(vm, o, "formatMatcher", {"basic", "best fit"}, "best fit");
  if (vm.hasException()) return {};
  TRY(const auto dateStyle, textOption(vm, o, "dateStyle", {"full", "long", "medium", "short"}));
  TRY(const auto timeStyle, textOption(vm, o, "timeStyle", {"full", "long", "medium", "short"}));

  UErrorCode status = U_ZERO_ERROR;
  icu::Locale l = toIcu(r.data);
  l.setUnicodeKeywordValue("ca", extensions[0].value, status);
  l.setUnicodeKeywordValue("nu", extensions[2].value, status);
  const icu::LocalPointer<icu::DateTimePatternGenerator> generator(icu::DateTimePatternGenerator::createInstance(l, status));
  if (U_FAILURE(status)) return failed(vm);
  // Which hours are wanted. Those of the language if nobody says anything.
  std::string cycle = extensions[1].value;
  if (hour12) {
    UErrorCode own = U_ZERO_ERROR;
    const UDateFormatHourCycle usual = generator->getDefaultHourCycle(own);
    if (*hour12) {
      const bool startsAtZero = usual == UDAT_HOUR_CYCLE_11 || r.data == "ja" || r.data.starts_with("ja-");
      cycle = startsAtZero ? "h11" : "h12";
    } else {
      cycle = "h23";
    }
  }

  icu::UnicodeString pattern;
  if (dateStyle || timeStyle) {
    if (!given.empty()) return vm.throwTypeError("'" + *given.begin() + "' can't be used together with 'dateStyle' or 'timeStyle'");
    if (required == Required::Date && timeStyle) return vm.throwTypeError("there is no time in a date");
    if (required == Required::Time && dateStyle) return vm.throwTypeError("there is no date in a time");
    const auto style = [](const std::optional<std::string>& s) {
      return !s ? icu::DateFormat::kNone : *s == "full" ? icu::DateFormat::kFull : *s == "long" ? icu::DateFormat::kLong : *s == "medium" ? icu::DateFormat::kMedium : icu::DateFormat::kShort;
    };
    const std::unique_ptr<icu::DateFormat> f(icu::DateFormat::createDateTimeInstance(style(dateStyle), style(timeStyle), l));
    if (!f) return failed(vm);
    static_cast<icu::SimpleDateFormat&>(*f).toPattern(pattern);
    const std::string own = cycleOf(pattern);
    if (!cycle.empty() && !own.empty() && cycle != own) {
      const auto isShort = [](const std::string& c) { return c == "h11" || c == "h12"; };
      if (isShort(cycle) != isShort(own)) {
        // There is something like "PM" more or less.
        icu::UnicodeString letters;
        for (const char16_t c : lettersOf(pattern)) {
          if (c == 'a' || c == 'b' || c == 'B') continue;
          letters.append(isHour(c) ? hourLetter(cycle) : c);
        }
        pattern = generator->getBestPattern(icu::DateTimePatternGenerator::staticGetSkeleton(letters, status), UDATPG_MATCH_HOUR_FIELD_LENGTH, status);
      }
      setHours(pattern, hourLetter(cycle));
    }
  } else {
    const auto isGiven = [&](bool Component::*of) {
      return std::any_of(std::begin(kComponents), std::end(kComponents), [&](const Component& c) { return c.*of && given.contains(c.name); });
    };
    const bool needsDefaults = !((required != Required::Time && isGiven(&Component::isDate)) || (required != Required::Date && isGiven(&Component::isTime)));
    if (needsDefaults && defaults != DateDefaults::Time) skeleton += "yMd";
    if (needsDefaults && defaults != DateDefaults::Date) skeleton += "jms";
    if (cycle.empty() && given.contains("dayPeriod")) {
      // Otherwise the generator adds "AM" to it.
      constexpr const char* kCycles[] = {"h11", "h12", "h23", "h24"};
      cycle = kCycles[generator->getDefaultHourCycle(status)];
    }
    if (!cycle.empty()) std::replace(skeleton.begin(), skeleton.end(), 'j', static_cast<char>(hourLetter(cycle)));
    pattern = generator->getBestPattern(icu::UnicodeString::fromUTF8(skeleton), UDATPG_MATCH_HOUR_FIELD_LENGTH, status);
    if (!cycle.empty()) setHours(pattern, hourLetter(cycle));
  }

  // Pages rely on "1:00 PM" having an ordinary space.
  pattern.findAndReplace(icu::UnicodeString(u'\u202F'), icu::UnicodeString(u' '));
  auto* const f = vm.heap().make<DateTimeFormat>(shape);
  f->locale = r.locale;
  f->calendar = extensions[0].value;
  f->numbering = extensions[2].value;
  f->timeZone = zoneName;
  f->hourCycle = cycleOf(pattern);
  f->dateStyle = dateStyle.value_or("");
  f->timeStyle = timeStyle.value_or("");
  f->icuLocale = l;
  f->pattern = pattern;
  f->formatter = std::make_unique<icu::SimpleDateFormat>(pattern, l, status);
  if (U_FAILURE(status)) return failed(vm);
  f->formatter->adoptTimeZone(icu::TimeZone::createTimeZone(icu::UnicodeString::fromUTF8(zoneId)));
  if (f->calendar == "gregory" || f->calendar == "iso8601") {
    // The calendar of JavaScript never was another one.
    auto gregorian = std::make_unique<icu::GregorianCalendar>(f->formatter->getTimeZone(), l, status);
    gregorian->setGregorianChange(-8.64e15, status);
    if (U_SUCCESS(status)) f->formatter->adoptCalendar(gregorian.release());
  }
  return U_FAILURE(status) ? static_cast<DateTimeFormat*>(failed(vm)) : f;
}

const char* typeOf(int32_t field) {
  switch (field) {
    case UDAT_ERA_FIELD: return "era";
    case UDAT_YEAR_FIELD:
    case UDAT_EXTENDED_YEAR_FIELD: return "year";
    case UDAT_RELATED_YEAR_FIELD: return "relatedYear";
    case UDAT_YEAR_NAME_FIELD: return "yearName";
    case UDAT_MONTH_FIELD:
    case UDAT_STANDALONE_MONTH_FIELD: return "month";
    case UDAT_DATE_FIELD: return "day";
    case UDAT_HOUR_OF_DAY1_FIELD:
    case UDAT_HOUR_OF_DAY0_FIELD:
    case UDAT_HOUR1_FIELD:
    case UDAT_HOUR0_FIELD: return "hour";
    case UDAT_MINUTE_FIELD: return "minute";
    case UDAT_SECOND_FIELD: return "second";
    case UDAT_FRACTIONAL_SECOND_FIELD: return "fractionalSecond";
    case UDAT_DAY_OF_WEEK_FIELD:
    case UDAT_DOW_LOCAL_FIELD:
    case UDAT_STANDALONE_DAY_FIELD: return "weekday";
    case UDAT_AM_PM_FIELD:
    case UDAT_AM_PM_MIDNIGHT_NOON_FIELD:
    case UDAT_FLEXIBLE_DAY_PERIOD_FIELD: return "dayPeriod";
    case UDAT_TIMEZONE_FIELD:
    case UDAT_TIMEZONE_RFC_FIELD:
    case UDAT_TIMEZONE_GENERIC_FIELD:
    case UDAT_TIMEZONE_SPECIAL_FIELD:
    case UDAT_TIMEZONE_LOCALIZED_GMT_OFFSET_FIELD:
    case UDAT_TIMEZONE_ISO_FIELD:
    case UDAT_TIMEZONE_ISO_LOCAL_FIELD: return "timeZoneName";
    default: return "literal";
  }
}

double timeFrom(VM& vm, Value v) {
  if (v.isUndefined()) return now();
  TRY(const double d, toNumber(vm, v));
  if (!(std::abs(d) <= 8.64e15)) return vm.throwRangeError("the date is not valid");
  return std::trunc(d) + 0.0;
}

Value formatWith(VM& vm, const DateTimeFormat& f, double time, bool asParts) {
  icu::UnicodeString text;
  UErrorCode status = U_ZERO_ERROR;
  if (!asParts) return textOf(vm, f.formatter->format(time, text));
  icu::FieldPositionIterator fields;
  f.formatter->format(time, text, &fields, status);
  if (U_FAILURE(status)) return failed(vm);
  std::vector<Part> parts;
  icu::FieldPosition at;
  while (fields.next(at)) parts.push_back({typeOf(at.getField()), at.getBeginIndex(), at.getEndIndex()});
  return partsToJs(vm, text, flatten(std::move(parts), text.length()));
}

template <bool AsParts>
Value formatRange(VM& vm, Args& args) {
  TRY(auto* f, thisAsIntl<DateTimeFormat>(vm, args));
  if (args[0].isUndefined() || args[1].isUndefined()) return vm.throwTypeError("a range needs two dates");
  TRY(const double a, toNumber(vm, args[0]));
  TRY(const double b, toNumber(vm, args[1]));
  if (!(std::abs(a) <= 8.64e15) || !(std::abs(b) <= 8.64e15)) return vm.throwRangeError("the date is not valid");
  UErrorCode status = U_ZERO_ERROR;
  if (!f->interval) {
    icu::Locale l = f->icuLocale;
    if (!f->hourCycle.empty()) l.setUnicodeKeywordValue("hc", f->hourCycle, status);
    f->interval.reset(icu::DateIntervalFormat::createInstance(icu::DateTimePatternGenerator::staticGetSkeleton(f->pattern, status), l, status));
    if (U_FAILURE(status)) {
      f->interval = nullptr;
      return failed(vm);
    }
    f->interval->setTimeZone(f->formatter->getTimeZone());
  }
  std::unique_ptr<icu::Calendar> from(f->formatter->getCalendar()->clone()), to(f->formatter->getCalendar()->clone());
  from->setTime(std::trunc(a), status);
  to->setTime(std::trunc(b), status);
  const icu::FormattedDateInterval made = f->interval->formatToValue(*from, *to, status);
  icu::UnicodeString text = made.toString(status);
  if (U_FAILURE(status)) return failed(vm);
  text.findAndReplace(icu::UnicodeString(u'\u202F'), icu::UnicodeString(u' '));
  std::vector<Part> parts;
  std::optional<Part> start, end;
  icu::ConstrainedFieldPosition at;
  while (made.nextPosition(at, status)) {
    if (at.getCategory() == UFIELD_CATEGORY_DATE_INTERVAL_SPAN) {
      (at.getField() == 0 ? start : end) = Part{"", at.getStart(), at.getLimit()};
    } else if (at.getCategory() == UFIELD_CATEGORY_DATE) {
      parts.push_back({typeOf(at.getField()), at.getStart(), at.getLimit()});
    }
  }
  if (!start && !end) {
    // No difference can be seen, so that it is only one date.
    icu::UnicodeString one;
    parts.clear();
    icu::FieldPositionIterator fields;
    f->formatter->format(std::trunc(a), one, &fields, status);
    icu::FieldPosition p;
    while (fields.next(p)) parts.push_back({typeOf(p.getField()), p.getBeginIndex(), p.getEndIndex()});
    if (!AsParts) return textOf(vm, one);
    parts = flatten(std::move(parts), one.length());
    setSources(parts, start, end);
    return partsToJs(vm, one, parts);
  }
  if (!AsParts) return textOf(vm, text);
  parts = flatten(std::move(parts), text.length());
  setSources(parts, start, end);
  return partsToJs(vm, text, parts);
}

Value resolvedOptions(VM& vm, Args& args) {
  TRY(const Value self, unwrapLegacy(vm, args.thisValue, Intrinsic::IntlDateTimeFormatPrototype, Kind::DateTimeFormat));
  const auto* const f = asIntl<DateTimeFormat>(self);
  Object* const o = vm.object();
  put(vm, o, "locale", f->locale);
  put(vm, o, "calendar", f->calendar);
  put(vm, o, "numberingSystem", f->numbering);
  put(vm, o, "timeZone", f->timeZone);
  if (!f->hourCycle.empty()) {
    put(vm, o, "hourCycle", f->hourCycle);
    put(vm, o, "hour12", f->hourCycle == "h11" || f->hourCycle == "h12");
  }
  if (f->dateStyle.empty() && f->timeStyle.empty()) {
    const std::u16string letters = lettersOf(f->pattern);
    for (const Component& c : kComponents) {
      const size_t at = letters.find_first_of(fromUtf8(c.letters));
      if (at == std::u16string::npos) continue;
      size_t count = 1;
      while (at + count < letters.size() && letters[at + count] == letters[at]) ++count;
      if (c.values.size() == 0) {
        put(vm, o, c.name, static_cast<int32_t>(count));
        continue;
      }
      if (std::string_view(c.name) == "timeZoneName") {
        const auto* const v = std::find_if(c.values.begin(), c.values.end(), [&](const auto& x) { return static_cast<char16_t>(x.second[0]) == letters[at] && std::string_view(x.second).size() == count; });
        if (v != c.values.end()) put(vm, o, c.name, std::string(v->first));
        continue;
      }
      const bool isText = std::any_of(c.values.begin(), c.values.end(), [](const auto& x) { return std::string_view(x.first) == "long"; });
      const bool isNumber = std::any_of(c.values.begin(), c.values.end(), [](const auto& x) { return std::string_view(x.first) == "numeric"; });
      put(vm, o, c.name, std::string(isNumber && count <= 2 ? (count == 2 ? "2-digit" : "numeric") : !isText ? "numeric" : count == 5 ? "narrow" : count == 4 ? "long" : "short"));
    }
  }
  if (!f->dateStyle.empty()) put(vm, o, "dateStyle", f->dateStyle);
  if (!f->timeStyle.empty()) put(vm, o, "timeStyle", f->timeStyle);
  return o;
}

}  // namespace

Value formatDate(VM& vm, double time, Value locales, Value options, DateDefaults defaults) {
  if (time != time) return vm.string(std::string("Invalid Date"));
  Object* const cache = vm.intrinsic(Intrinsic::IntlLegacy);
  const bool isUsual = locales.isUndefined() && options.isUndefined();
  const char* const name = defaults == DateDefaults::All ? "all" : defaults == DateDefaults::Date ? "date" : "time";
  if (isUsual) {
    TRY(const Value known, cache->get(vm, vm.key(name)));
    if (const auto* const f = asIntl<DateTimeFormat>(known)) return formatWith(vm, *f, time, false);
  }
  const Required required = defaults == DateDefaults::All ? Required::Any : defaults == DateDefaults::Date ? Required::Date : Required::Time;
  TRY(auto* f, makeDateFormat(vm, vm.rootShape(vm.intrinsic(Intrinsic::IntlDateTimeFormatPrototype)), locales, options, required, defaults));
  if (isUsual) cache->setDirect(vm, vm.key(name), f);
  return formatWith(vm, *f, time, false);
}

void setupDateTimeFormat(VM& v, Object* intl) {
  defineClass(v, intl, "DateTimeFormat", [](VM& vm, Args& args) -> Value {
    Shape* shape = vm.rootShape(vm.intrinsic(Intrinsic::IntlDateTimeFormatPrototype));
    if (args.isConstruct()) {
      TRY(shape, shapeForNew(vm, args, Intrinsic::IntlDateTimeFormatPrototype));
    }
    TRY(auto* f, makeDateFormat(vm, shape, args[0], args[1], Required::Any, DateDefaults::Date));
    return finishLegacy(vm, args, Intrinsic::IntlDateTimeFormatPrototype, f);
  }, Intrinsic::IntlDateTimeFormatPrototype);
  Object* const p = v.intrinsic(Intrinsic::IntlDateTimeFormatPrototype);
  defineGetter(v, p, "format", [](VM& vm, Args& args) -> Value {
    TRY(const Value self, unwrapLegacy(vm, args.thisValue, Intrinsic::IntlDateTimeFormatPrototype, Kind::DateTimeFormat));
    auto* const f = asIntl<DateTimeFormat>(self);
    if (!f->bound) {
      f->bound = makeClosure(vm, [](VM& m, Args& a) -> Value {
        const double t = timeFrom(m, a[0]);
        if (m.hasException()) return {};
        return formatWith(m, *asIntl<DateTimeFormat>(captured(a, 0)), t, false);
      }, 1, {f});
    }
    return f->bound;
  });
  defineFunctions(v, p, {
      {"formatRange", formatRange<false>, 2},
      {"formatRangeToParts", formatRange<true>, 2},
      {"formatToParts", [](VM& vm, Args& args) -> Value {
         TRY(const auto* f, thisAsIntl<DateTimeFormat>(vm, args));
         TRY(const double t, timeFrom(vm, args[0]));
         return formatWith(vm, *f, t, true);
       }, 1},
      {"resolvedOptions", resolvedOptions, 0},
  });
}

}  // namespace twb::js::intl
