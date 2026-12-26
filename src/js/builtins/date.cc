#include <cmath>
#include <ctime>

#include "js/builtins/builtins.h"
#include "js/builtins/intl.h"
#include "js/numbers.h"

namespace twb::js {
namespace {

constexpr double kDay = 86400000;

class DateObject final : public Object {
 public:
  static constexpr ObjectClass kClass = ObjectClass::Date;
  DateObject(Shape* shape, double t) : Object(shape, kClass), time(t) {}
  double time;  // milliseconds since 1970 in UTC, or NaN
};

// ---- Calendar ----

double dayOf(double t) { return std::floor(t / kDay); }
double timeInDay(double t) { return t - dayOf(t) * kDay; }

// Days since 1970 of a date. The month may be anything.
double daysFrom(double year, double month, double day) {
  year += std::floor(month / 12);
  month -= std::floor(month / 12) * 12;
  if (std::abs(year) > 400000) return NAN;
  // Years start in March, so that the odd day is at the end.
  const double y = year - (month < 2 ? 1 : 0), era = std::floor(y / 400), yearOfEra = y - era * 400;
  const double shifted = month < 2 ? month + 10 : month - 2;
  const double dayOfYear = std::floor((153 * shifted + 2) / 5);
  return era * 146097 + yearOfEra * 365 + std::floor(yearOfEra / 4) - std::floor(yearOfEra / 100) + dayOfYear - 719468 + day - 1;
}

struct Parts {
  double year = 0, month = 0, day = 0, hour = 0, minute = 0, second = 0, ms = 0;
  int weekday = 0;
};

Parts partsOf(double t) {
  Parts p;
  const double days = dayOf(t), z = days + 719468, era = std::floor(z / 146097), dayOfEra = z - era * 146097;
  const double yearOfEra = std::floor((dayOfEra - std::floor(dayOfEra / 1460) + std::floor(dayOfEra / 36524) - std::floor(dayOfEra / 146096)) / 365);
  const double dayOfYear = dayOfEra - (365 * yearOfEra + std::floor(yearOfEra / 4) - std::floor(yearOfEra / 100));
  const double shifted = std::floor((5 * dayOfYear + 2) / 153);
  p.day = dayOfYear - std::floor((153 * shifted + 2) / 5) + 1;
  p.month = shifted < 10 ? shifted + 2 : shifted - 10;
  p.year = yearOfEra + era * 400 + (p.month < 2 ? 1 : 0);
  double rest = timeInDay(t);
  p.ms = std::fmod(rest, 1000);
  rest = std::floor(rest / 1000);
  p.second = std::fmod(rest, 60);
  rest = std::floor(rest / 60);
  p.minute = std::fmod(rest, 60);
  p.hour = std::floor(rest / 60);
  p.weekday = static_cast<int>(days + 4 - std::floor((days + 4) / 7) * 7);
  return p;
}

double makeTime(double hour, double minute, double second, double ms) {
  if (!std::isfinite(hour + minute + second + ms)) return NAN;
  return std::trunc(hour) * 3600000 + std::trunc(minute) * 60000 + std::trunc(second) * 1000 + std::trunc(ms);
}
double makeDate(const Parts& p) {
  if (!std::isfinite(p.year + p.month + p.day)) return NAN;
  const double day = daysFrom(std::trunc(p.year), std::trunc(p.month), 1) + std::trunc(p.day) - 1;
  const double t = day * kDay + makeTime(p.hour, p.minute, p.second, p.ms);
  return std::isfinite(t) ? t : NAN;
}
double clip(double t) { return std::abs(t) <= 8.64e15 ? std::trunc(t) + 0.0 : NAN; }

// ---- Time zone ----

double offsetAt(double utc, std::string* name = nullptr) {
  const auto seconds = static_cast<time_t>(std::floor(utc / 1000));
  tm out{};
  if (!localtime_r(&seconds, &out)) return 0;
  if (name) *name = out.tm_zone ? out.tm_zone : "";
  return static_cast<double>(out.tm_gmtoff) * 1000;
}
double toLocal(double utc) { return utc + offsetAt(utc); }
// Times that exist twice are the earlier one; those that do not exist are taken
// with the offset from before.
double toUtc(double local) {
  if (!std::isfinite(local) || std::abs(local) > 8.64e15 + kDay) return NAN;
  const double before = offsetAt(local - kDay), after = offsetAt(local + kDay);
  if (before == after || offsetAt(local - before) == before) return local - before;
  if (offsetAt(local - after) == after) return local - after;
  return local - before;
}

double now() {
  timespec t{};
  clock_gettime(CLOCK_REALTIME, &t);
  return static_cast<double>(t.tv_sec) * 1000 + static_cast<double>(t.tv_nsec / 1000000);
}

// ---- Text ----

constexpr const char* kDays[] = {"Sun", "Mon", "Tue", "Wed", "Thu", "Fri", "Sat"};
constexpr const char* kMonths[] = {"Jan", "Feb", "Mar", "Apr", "May", "Jun", "Jul", "Aug", "Sep", "Oct", "Nov", "Dec"};

std::string padded(double n, size_t width) {
  std::string s = std::to_string(static_cast<int64_t>(std::abs(n)));
  if (s.size() < width) s.insert(0, width - s.size(), '0');
  return (n < 0 ? "-" : "") + s;
}
std::string clock(const Parts& p) { return padded(p.hour, 2) + ":" + padded(p.minute, 2) + ":" + padded(p.second, 2); }

std::string dateText(const Parts& p) {
  return std::string(kDays[p.weekday]) + " " + kMonths[static_cast<int>(p.month)] + " " + padded(p.day, 2) + " " + padded(p.year, 4);
}
std::string timeText(double t, const Parts& p) {
  std::string zone;
  const double minutes = offsetAt(t, &zone) / 60000, size = std::floor(std::abs(minutes));
  return clock(p) + " GMT" + (minutes < 0 ? "-" : "+") + padded(std::floor(size / 60), 2) + padded(std::fmod(size, 60), 2) + " (" + zone + ")";
}
std::string isoText(double t) {
  const Parts p = partsOf(t);
  const std::string year = p.year >= 0 && p.year <= 9999 ? padded(p.year, 4) : (p.year < 0 ? "-" : "+") + padded(std::abs(p.year), 6);
  return year + "-" + padded(p.month + 1, 2) + "-" + padded(p.day, 2) + "T" + clock(p) + "." + padded(p.ms, 3) + "Z";
}

enum class Format : uint8_t { All, Date, Time, Utc };

template <Format F>
Value format(VM& vm, Args& args) {
  TRY(const auto* d, thisAs<DateObject>(vm, args, "a date"));
  const double t = d->time;
  if (t != t) return vm.string(Chars("Invalid Date"));
  if (F == Format::Utc) {
    const Parts p = partsOf(t);
    return vm.string(std::string(kDays[p.weekday]) + ", " + padded(p.day, 2) + " " + kMonths[static_cast<int>(p.month)] + " " +
                     padded(p.year, 4) + " " + clock(p) + " GMT");
  }
  const Parts p = partsOf(toLocal(t));
  if (F == Format::Date) return vm.string(dateText(p));
  if (F == Format::Time) return vm.string(timeText(t, p));
  return vm.string(dateText(p) + " " + timeText(t, p));
}

// ---- Reading ----

class DateReader {
 public:
  explicit DateReader(std::string_view s) : s_(s) {}

  // The format of the standard: YYYY-MM-DDTHH:mm:ss.sssZ, or parts of it.
  bool iso(double& out) {
    Parts p;
    p.day = 1;
    bool isLocal = false;
    double offset = 0;
    const char sign = peek();
    if (sign == '+' || sign == '-') {
      ++at_;
      if (!number(6, p.year) || (sign == '-' && p.year == 0)) return false;
      if (sign == '-') p.year = -p.year;
    } else if (!number(4, p.year)) {
      return false;
    }
    if (take('-')) {
      if (!number(2, p.month) || p.month < 1 || p.month > 12) return false;
      --p.month;
      if (take('-') && (!number(2, p.day) || p.day < 1 || p.day > daysFrom(p.year, p.month + 1, 1) - daysFrom(p.year, p.month, 1))) return false;
    }
    if (take('T') || take('t') || (peek() == ' ' && at_ + 1 < s_.size() && isdigit(static_cast<unsigned char>(s_[at_ + 1])) && take(' '))) {
      isLocal = true;
      if (!number(2, p.hour) || !take(':') || !number(2, p.minute)) return false;
      if (take(':')) {
        if (!number(2, p.second)) return false;
        if (take('.') || take(',')) {
          double scale = 100;
          if (!isDigit()) return false;
          for (; isDigit(); ++at_, scale /= 10) p.ms += (peek() - '0') * scale;
          p.ms = std::floor(p.ms + 1e-9);
        }
      }
      if (p.hour > 24 || p.minute > 59 || p.second > 59 || (p.hour == 24 && p.minute + p.second + p.ms > 0)) return false;
      if (take('Z') || take('z')) {
        isLocal = false;
      } else if (peek() == '+' || peek() == '-') {
        const bool isNegative = s_[at_++] == '-';
        double h = 0, m = 0;
        if (!number(2, h)) return false;
        take(':');
        if (!number(2, m) || h > 23 || m > 59) return false;
        offset = (h * 60 + m) * (isNegative ? -60000 : 60000);
        isLocal = false;
      }
    }
    if (at_ != s_.size()) return false;
    const double t = makeDate(p);
    out = clip(isLocal ? toUtc(t) : t - offset);
    return true;
  }

  // Whatever else people write: words and numbers in about any order.
  double loose() {
    at_ = 0;
    if (s_.starts_with("-000000")) return NAN;  // there is no year minus zero
    double year = NAN, day = NAN, month = NAN;
    Parts p;
    bool hasTime = false, hasZone = false;
    double offset = 0;
    std::vector<double> numbers;
    while (at_ < s_.size()) {
      const char c = peek();
      if (c == '(') {
        int depth = 0;
        do {
          if (peek() == '(') ++depth;
          if (peek() == ')') --depth;
          ++at_;
        } while (at_ < s_.size() && depth > 0);
      } else if (isalpha(static_cast<unsigned char>(c))) {
        std::string word;
        while (at_ < s_.size() && isalpha(static_cast<unsigned char>(peek()))) word += static_cast<char>(tolower(s_[at_++]));
        if (!wordIn(word, month, p, hasZone, offset)) return NAN;
      } else if ((c == '+' || c == '-') && (hasTime || hasZone) && at_ + 1 < s_.size() && isdigit(static_cast<unsigned char>(s_[at_ + 1]))) {
        ++at_;
        double n = 0;
        const size_t digits = integer(n);
        double m = 0;
        if (take(':')) {
          integer(m);
        } else if (digits > 2) {
          m = std::fmod(n, 100);
          n = std::floor(n / 100);
        }
        offset = (n * 60 + m) * (c == '-' ? -60000 : 60000);
        hasZone = true;
      } else if (isDigit()) {
        double n = 0;
        const size_t digits = integer(n);
        if (peek() == ':' && !hasTime) {
          hasTime = true;
          p.hour = n;
          ++at_;
          if (!isDigit()) return NAN;
          integer(p.minute);
          if (take(':')) {
            if (!isDigit()) return NAN;
            integer(p.second);
            if (take('.')) {
              double scale = 100;
              for (; isDigit(); ++at_, scale /= 10) p.ms += (peek() - '0') * scale;
              p.ms = std::floor(p.ms + 1e-9);
            }
          }
          if (p.hour > 24 || p.minute > 59 || p.second > 59) return NAN;
        } else if (digits >= 3 && year != year) {
          year = n;
          if (at_ > digits && s_[at_ - digits - 1] == '-' && numbers.empty() && !std::isnan(month)) year = -year;
        } else {
          numbers.push_back(n);
        }
      } else {
        ++at_;
      }
    }
    size_t next = 0;
    if (month != month) {
      if (numbers.size() < 2) return NAN;
      month = numbers[next++] - 1;
    }
    if (next < numbers.size()) day = numbers[next++];
    if (year != year && next < numbers.size()) {
      year = numbers[next++];
      year += year < 50 ? 2000 : year < 100 ? 1900 : 0;
    }
    if (day != day) day = 1;
    if (year != year || month > 11 || month < 0 || day < 1 || day > 31 || next < numbers.size()) return NAN;
    p.year = year;
    p.month = month;
    p.day = day;
    const double t = makeDate(p);
    return clip(hasZone ? t - offset : toUtc(t));
  }

 private:
  char peek() const { return at_ < s_.size() ? s_[at_] : '\0'; }
  bool isDigit() const { return peek() >= '0' && peek() <= '9'; }
  bool take(char c) {
    if (peek() != c) return false;
    ++at_;
    return true;
  }
  bool number(int digits, double& out) {
    out = 0;
    for (int i = 0; i < digits; ++i, ++at_) {
      if (!isDigit()) return false;
      out = out * 10 + (peek() - '0');
    }
    return true;
  }
  size_t integer(double& out) {
    const size_t from = at_;
    out = 0;
    for (; isDigit(); ++at_) out = out * 10 + (peek() - '0');
    return at_ - from;
  }
  static bool wordIn(const std::string& word, double& month, Parts& p, bool& hasZone, double& offset) {
    if (word == "am" || word == "pm") {
      if (p.hour > 12) return false;
      if (p.hour == 12) p.hour = 0;
      if (word == "pm") p.hour += 12;
      return true;
    }
    if (word == "gmt" || word == "utc" || word == "ut" || word == "z") {
      hasZone = true;
      return true;
    }
    constexpr std::pair<const char*, int> kZones[] = {{"est", -5}, {"edt", -4}, {"cst", -6}, {"cdt", -5},
                                                      {"mst", -7}, {"mdt", -6}, {"pst", -8}, {"pdt", -7}};
    for (const auto& [name, hours] : kZones) {
      if (word != name) continue;
      hasZone = true;
      offset = hours * 3600000.0;
      return true;
    }
    if (word.size() >= 3) {
      for (int i = 0; i < 12; ++i) {
        std::string name = kMonths[i];
        name[0] = static_cast<char>(tolower(name[0]));
        if (word.starts_with(name)) {
          month = i;
          return true;
        }
      }
      for (const char* d : kDays) {
        std::string name = d;
        name[0] = static_cast<char>(tolower(name[0]));
        if (word.starts_with(name)) return true;
      }
    }
    return word == "t";
  }

  std::string_view s_;
  size_t at_ = 0;
};

double parse(const String* s) {
  const std::string text = trim(s->chars()).toUtf8();
  DateReader reader(text);
  double t = NAN;
  return reader.iso(t) ? t : reader.loose();
}

// ---- Parts by number ----

// From up to seven arguments: year, month, day, hours and so on.
bool partsFrom(VM& vm, const Args& args, Parts& p) {
  double v[7] = {NAN, 0, 1, 0, 0, 0, 0};
  for (uint32_t i = 0; i < std::min(args.count, 7u); ++i) {
    TRY(v[i], toNumber(vm, args[i]));
  }
  if (v[0] == v[0] && std::trunc(v[0]) >= 0 && std::trunc(v[0]) <= 99) v[0] = 1900 + std::trunc(v[0]);
  p = {v[0], v[1], v[2], v[3], v[4], v[5], v[6]};
  return true;
}

enum Part : uint8_t { Year, Month, Day, Hour, Minute, Second, Ms, Weekday };

double pick(const Parts& p, Part part) {
  switch (part) {
    case Year: return p.year;
    case Month: return p.month;
    case Day: return p.day;
    case Hour: return p.hour;
    case Minute: return p.minute;
    case Second: return p.second;
    case Ms: return p.ms;
    case Weekday: return p.weekday;
  }
  return 0;
}

template <Part P, bool IsUtc>
Value getter(VM& vm, Args& args) {
  TRY(const auto* d, thisAs<DateObject>(vm, args, "a date"));
  if (d->time != d->time) return Value::nan();
  return Value::number(pick(partsOf(IsUtc ? d->time : toLocal(d->time)), P));
}

// Changes `P` and up to `Count` - 1 smaller parts after it.
template <Part P, uint32_t Count, bool IsUtc>
Value setter(VM& vm, Args& args) {
  TRY(auto* d, thisAs<DateObject>(vm, args, "a date"));
  double t = d->time;
  double v[4] = {NAN};
  for (uint32_t i = 0; i < std::min(std::max(args.count, 1u), Count); ++i) {
    TRY(v[i], toNumber(vm, args[i]));
  }
  if (t != t) {
    if (P != Year) return Value::nan();
    t = 0;
  } else if (!IsUtc) {
    t = toLocal(t);
  }
  Parts p = partsOf(t);
  double* const fields[] = {&p.year, &p.month, &p.day, &p.hour, &p.minute, &p.second, &p.ms};
  for (uint32_t i = 0; i < std::min(std::max(args.count, 1u), Count); ++i) *fields[P + i] = v[i];
  const double made = makeDate(p);
  d->time = clip(IsUtc ? made : toUtc(made));
  return Value::number(d->time);
}

template <intl::DateDefaults D>
Value inLocale(VM& vm, Args& args) {
  TRY(const auto* d, thisAs<DateObject>(vm, args, "a date"));
  return intl::formatDate(vm, d->time, args[0], args[1], D);
}

Value timeValue(VM& vm, Args& args) {
  TRY(const auto* d, thisAs<DateObject>(vm, args, "a date"));
  return Value::number(d->time);
}

}  // namespace

void setupDate(VM& v) {
  Object* p = makeIntrinsic(v, Intrinsic::DatePrototype);
  NativeFunction* c = defineConstructor(v, "Date", [](VM& vm, Args& args) -> Value {
    if (!args.isConstruct()) {
      const double t = now();
      const Parts parts = partsOf(toLocal(t));
      return vm.string(dateText(parts) + " " + timeText(t, parts));
    }
    double t = NAN;
    if (args.count == 0) {
      t = now();
    } else if (args.count > 1) {
      Parts parts;
      TRY_VOID(partsFrom(vm, args, parts));
      t = clip(toUtc(makeDate(parts)));
    } else if (const auto* other = as<DateObject>(args[0])) {
      t = other->time;
    } else {
      TRY(const Value x, toPrimitive(vm, args[0]));
      if (x.isString()) {
        t = parse(x.asString());
      } else {
        TRY(t, toNumber(vm, x));
        t = clip(t);
      }
    }
    TRY(Shape* shape, shapeForNew(vm, args, Intrinsic::DatePrototype));
    return vm.heap().make<DateObject>(shape, t);
  }, 7, Intrinsic::DatePrototype);
  defineFunctions(v, c, {
      {"now", [](VM&, Args&) -> Value { return Value::number(now()); }, 0},
      {"parse", [](VM& vm, Args& args) -> Value {
         TRY(const String* s, toString(vm, args[0]));
         return Value::number(parse(s));
       }, 1},
      {"UTC", [](VM& vm, Args& args) -> Value {
         Parts parts;
         TRY_VOID(partsFrom(vm, args, parts));
         return Value::number(clip(makeDate(parts)));
       }, 7},
  });
  defineFunctions(v, p, {
      {"getDate", getter<Day, false>, 0},
      {"getDay", getter<Weekday, false>, 0},
      {"getFullYear", getter<Year, false>, 0},
      {"getHours", getter<Hour, false>, 0},
      {"getMilliseconds", getter<Ms, false>, 0},
      {"getMinutes", getter<Minute, false>, 0},
      {"getMonth", getter<Month, false>, 0},
      {"getSeconds", getter<Second, false>, 0},
      {"getTime", timeValue, 0},
      {"getTimezoneOffset", [](VM& vm, Args& args) -> Value {
         TRY(const auto* d, thisAs<DateObject>(vm, args, "a date"));
         return d->time != d->time ? Value::nan() : Value::number(-offsetAt(d->time) / 60000 + 0.0);
       }, 0},
      {"getUTCDate", getter<Day, true>, 0},
      {"getUTCDay", getter<Weekday, true>, 0},
      {"getUTCFullYear", getter<Year, true>, 0},
      {"getUTCHours", getter<Hour, true>, 0},
      {"getUTCMilliseconds", getter<Ms, true>, 0},
      {"getUTCMinutes", getter<Minute, true>, 0},
      {"getUTCMonth", getter<Month, true>, 0},
      {"getUTCSeconds", getter<Second, true>, 0},
      {"getYear", [](VM& vm, Args& args) -> Value {
         TRY(const auto* d, thisAs<DateObject>(vm, args, "a date"));
         return d->time != d->time ? Value::nan() : Value::number(partsOf(toLocal(d->time)).year - 1900);
       }, 0},
      {"setDate", setter<Day, 1, false>, 1},
      {"setFullYear", setter<Year, 3, false>, 3},
      {"setHours", setter<Hour, 4, false>, 4},
      {"setMilliseconds", setter<Ms, 1, false>, 1},
      {"setMinutes", setter<Minute, 3, false>, 3},
      {"setMonth", setter<Month, 2, false>, 2},
      {"setSeconds", setter<Second, 2, false>, 2},
      {"setTime", [](VM& vm, Args& args) -> Value {
         TRY(auto* d, thisAs<DateObject>(vm, args, "a date"));
         TRY(const double t, toNumber(vm, args[0]));
         d->time = clip(t);
         return Value::number(d->time);
       }, 1},
      {"setUTCDate", setter<Day, 1, true>, 1},
      {"setUTCFullYear", setter<Year, 3, true>, 3},
      {"setUTCHours", setter<Hour, 4, true>, 4},
      {"setUTCMilliseconds", setter<Ms, 1, true>, 1},
      {"setUTCMinutes", setter<Minute, 3, true>, 3},
      {"setUTCMonth", setter<Month, 2, true>, 2},
      {"setUTCSeconds", setter<Second, 2, true>, 2},
      {"setYear", [](VM& vm, Args& args) -> Value {
         TRY(auto* d, thisAs<DateObject>(vm, args, "a date"));
         const double before = d->time;
         TRY(const double year, toNumber(vm, args[0]));
         if (year != year) {
           d->time = NAN;
           return Value::nan();
         }
         Parts parts = partsOf(before != before ? 0 : toLocal(before));
         const double whole = std::trunc(year);
         parts.year = whole >= 0 && whole <= 99 ? whole + 1900 : whole;
         d->time = clip(toUtc(makeDate(parts)));
         return Value::number(d->time);
       }, 1},
      {"toDateString", format<Format::Date>, 0},
      {"toISOString", [](VM& vm, Args& args) -> Value {
         TRY(const auto* d, thisAs<DateObject>(vm, args, "a date"));
         return d->time != d->time ? Value(vm.throwRangeError("the date is not valid")) : Value(vm.string(isoText(d->time)));
       }, 0},
      {"toJSON", [](VM& vm, Args& args) -> Value {
         TRY(Object* o, toObject(vm, args.thisValue));
         TRY(const Value t, toPrimitive(vm, o, Hint::Number));
         if (t.isNumber() && !std::isfinite(t.asNumber())) return Value::null();
         return callMethod(vm, o, vm.key("toISOString"), {});
       }, 1},
      {"toLocaleDateString", inLocale<intl::DateDefaults::Date>, 0},
      {"toLocaleString", inLocale<intl::DateDefaults::All>, 0},
      {"toLocaleTimeString", inLocale<intl::DateDefaults::Time>, 0},
      {"toString", format<Format::All>, 0},
      {"toTimeString", format<Format::Time>, 0},
      {"toUTCString", format<Format::Utc>, 0},
      {"valueOf", timeValue, 0},
  });
  p->setDirect(v, v.key("toGMTString"), p->get(v, v.key("toUTCString")), kHidden);
  p->setDirect(v, v.symbols.toPrimitive, makeNative(v, [](VM& vm, Args& args) -> Value {
    if (!args.thisValue.isObject()) return vm.throwTypeError("'this' is not an object");
    const std::string hint = args[0].isString() ? args[0].asString()->toUtf8() : "";
    if (hint != "default" && hint != "string" && hint != "number") return vm.throwTypeError("invalid hint");
    Object* o = args.thisValue.asObject();
    for (int i = 0; i < 2; ++i) {
      TRY(const Value f, o->get(vm, (hint != "number") == (i == 0) ? vm.names.toString : vm.names.valueOf));
      if (!isCallable(f)) continue;
      TRY(const Value result, call(vm, f, o, {}));
      if (!result.isObject()) return result;
    }
    return vm.throwTypeError("cannot convert object to a primitive value");
  }, v.symbols.toPrimitive, 1), kConfigurable);
}

}  // namespace twb::js
