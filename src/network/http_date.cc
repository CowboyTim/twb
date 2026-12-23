#include "network/http_date.h"

#include <chrono>

#include "base/strings.h"

namespace twb::network {
namespace {

// Reads between `min` and `max` digits, which no other digit may follow.
std::optional<int> number(std::string_view& s, size_t min, size_t max) {
  size_t n = 0;
  int v = 0;
  for (; n < s.size() && isAsciiDigit(s[n]); ++n) {
    if (n == max) return std::nullopt;
    v = v * 10 + (s[n] - '0');
  }
  if (n < min) return std::nullopt;
  s.remove_prefix(n);
  return v;
}

struct Clock {
  int hour, minute, second;
};
std::optional<Clock> clock(std::string_view s) {
  int parts[3];
  for (int i = 0; i < 3; ++i) {
    if (i > 0) {
      if (s.empty() || s[0] != ':') return std::nullopt;
      s.remove_prefix(1);
    }
    const auto n = number(s, 1, 2);
    if (!n) return std::nullopt;
    parts[i] = *n;
  }
  return Clock{parts[0], parts[1], parts[2]};
}

bool isDelimiter(char c) {
  const auto b = static_cast<uint8_t>(c);
  return b == 0x09 || (b >= 0x20 && b <= 0x2F) || (b >= 0x3B && b <= 0x40) || (b >= 0x5B && b <= 0x60) ||
         (b >= 0x7B && b <= 0x7E);
}

}  // namespace

Time currentTime() {
  return std::chrono::duration_cast<std::chrono::seconds>(
             std::chrono::system_clock::now().time_since_epoch())
      .count();
}

std::optional<Time> parseHttpDate(std::string_view s) {
  std::optional<Clock> time;
  std::optional<int> day, month, year;
  while (!s.empty()) {
    size_t end = 0;
    while (end < s.size() && !isDelimiter(s[end])) ++end;
    const std::string_view token = s.substr(0, end);
    s.remove_prefix(end < s.size() ? end + 1 : end);
    if (token.empty()) continue;
    if (!time && (time = clock(token))) continue;
    std::string_view rest = token;
    if (!day && (day = number(rest, 1, 2))) continue;
    if (!month && token.size() >= 3) {
      constexpr std::string_view kMonths = "janfebmaraprmayjunjulaugsepoctnovdec";
      const size_t at = kMonths.find(toAsciiLower(token.substr(0, 3)));
      if (at != std::string_view::npos && at % 3 == 0) {
        month = static_cast<int>(at / 3) + 1;
        continue;
      }
    }
    rest = token;
    if (!year) year = number(rest, 2, 4);
  }
  if (!time || !day || !month || !year) return std::nullopt;
  if (*year < 70) {
    *year += 2000;
  } else if (*year < 100) {
    *year += 1900;
  }
  if (*year < 1601 || time->hour > 23 || time->minute > 59 || time->second > 59) return std::nullopt;
  const std::chrono::year_month_day date{std::chrono::year(*year), std::chrono::month(static_cast<unsigned>(*month)),
                                         std::chrono::day(static_cast<unsigned>(*day))};
  if (!date.ok()) return std::nullopt;
  return Time{std::chrono::sys_days(date).time_since_epoch().count()} * 86400 + time->hour * 3600 +
         time->minute * 60 + time->second;
}

}  // namespace twb::network
