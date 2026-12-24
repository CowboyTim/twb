#include "js/numbers.h"

#include <algorithm>
#include <charconv>
#include <cmath>
#include <cstdlib>

namespace twb::js {
namespace {

bool isDigit(char16_t c) { return c >= '0' && c <= '9'; }

// The longest prefix that is a decimal literal, or 0.
size_t decimalPrefix(Chars s) {
  size_t i = 0;
  if (i < s.size && (s[i] == '+' || s[i] == '-')) ++i;
  if (s.size - i >= 8 && s.sub(i, 8) == Chars("Infinity")) return i + 8;
  size_t digits = 0;
  while (i < s.size && isDigit(s[i])) ++i, ++digits;
  if (i < s.size && s[i] == '.') {
    size_t j = i + 1;
    while (j < s.size && isDigit(s[j])) ++j;
    if (digits == 0 && j == i + 1) return 0;
    digits += j - i - 1;
    i = j;
  }
  if (digits == 0) return 0;
  if (i < s.size && (s[i] == 'e' || s[i] == 'E')) {
    size_t j = i + 1;
    if (j < s.size && (s[j] == '+' || s[j] == '-')) ++j;
    const size_t start = j;
    while (j < s.size && isDigit(s[j])) ++j;
    if (j > start) i = j;
  }
  return i;
}

double parseDecimal(Chars s) {
  std::string text;
  for (uint32_t i = 0; i < s.size; ++i) text += static_cast<char>(s[i]);
  const bool negative = text[0] == '-';
  if (text[0] == '+' || negative) text.erase(0, 1);
  double d = 0;
  if (text == "Infinity") {
    d = std::numeric_limits<double>::infinity();
  } else if (std::from_chars(text.data(), text.data() + text.size(), d).ec == std::errc::result_out_of_range) {
    // This one tells too large from too small. It is only used for digits.
    d = std::strtod(text.c_str(), nullptr);
  }
  return negative ? -d : d;
}

// Digits without a dot; the value is 0.DIGITS * 10^point.
struct Decimal {
  std::string digits;
  int point = 0;
};

Decimal shortest(double d) {
  char buffer[40];
  char* const end = std::to_chars(buffer, buffer + sizeof buffer - 1, d, std::chars_format::scientific).ptr;
  *end = '\0';
  Decimal out;
  const char* p = buffer;
  for (; p < end && *p != 'e'; ++p) {
    if (*p != '.') out.digits += *p;
  }
  out.point = std::atoi(p + 1) + 1;
  return out;
}

// All digits that it really has.
Decimal exact(double d) {
  char buffer[1200];
  std::snprintf(buffer, sizeof buffer, "%.800e", d);
  Decimal out;
  const char* p = buffer;
  for (; *p != 'e'; ++p) {
    if (*p != '.') out.digits += *p;
  }
  out.point = std::atoi(p + 1) + 1;
  return out;
}

// Keeps this many digits. Halves go up.
void roundTo(Decimal& d, int count) {
  if (count < 0) {
    d.digits.clear();
    return;
  }
  const auto n = static_cast<size_t>(count);
  if (n >= d.digits.size()) {
    d.digits.append(n - d.digits.size(), '0');
    return;
  }
  const bool up = d.digits[n] >= '5';
  d.digits.resize(n);
  if (!up) return;
  size_t i = n;
  while (i > 0 && d.digits[i - 1] == '9') d.digits[--i] = '0';
  if (i > 0) {
    ++d.digits[i - 1];
  } else {
    d.digits.insert(0, 1, '1');
    ++d.point;
  }
}

std::string exponentText(int e) { return std::string(e < 0 ? "e-" : "e+") + std::to_string(std::abs(e)); }

}  // namespace

bool isSpace(char16_t c) {
  if (c < 128) return c == ' ' || (c >= 9 && c <= 13);
  return c == 0xA0 || c == 0xFEFF || c == 0x1680 || (c >= 0x2000 && c <= 0x200A) || c == 0x2028 || c == 0x2029 ||
         c == 0x202F || c == 0x205F || c == 0x3000;
}

Chars trim(Chars s, bool start, bool end) {
  size_t from = 0, to = s.size;
  while (start && from < to && isSpace(s[from])) ++from;
  while (end && to > from && isSpace(s[to - 1])) --to;
  return s.sub(from, to - from);
}

int digitValue(char16_t c) {
  if (c >= '0' && c <= '9') return c - '0';
  if (c >= 'a' && c <= 'z') return c - 'a' + 10;
  if (c >= 'A' && c <= 'Z') return c - 'A' + 10;
  return 36;
}

double digitsToNumber(Chars s, int radix) {
  double d = 0;
  for (uint32_t i = 0; i < s.size; ++i) d = d * radix + digitValue(s[i]);
  if (d < 9007199254740992.0) return d;
  if (radix == 10) return parseDecimal(s);
  if ((radix & (radix - 1)) != 0) return d;
  // Rounds once, from all bits.
  const int bits = std::countr_zero(static_cast<unsigned>(radix));
  uint64_t top = 0;
  int64_t exponent = 0;
  bool rest = false;
  for (uint32_t i = 0; i < s.size; ++i) {
    const int v = digitValue(s[i]);
    for (int b = bits - 1; b >= 0; --b) {
      const uint64_t bit = v >> b & 1;
      if (top >> 53 == 0) {
        top = top << 1 | bit;
      } else {
        ++exponent;
        rest |= bit != 0;
      }
    }
  }
  // 54 bits: the last one decides together with the rest.
  const bool half = top & 1;
  top >>= 1;
  if (half && (rest || (top & 1))) ++top;
  return std::ldexp(static_cast<double>(top), static_cast<int>(std::min<int64_t>(exponent + 1, 5000)));
}

double stringToNumber(Chars s) {
  s = trim(s);
  if (s.size == 0) return 0;
  constexpr double nan = std::numeric_limits<double>::quiet_NaN();
  if (s.size > 2 && s[0] == '0' && !isDigit(s[1]) && s[1] != '.') {
    const int radix = (s[1] | 32) == 'x' ? 16 : (s[1] | 32) == 'o' ? 8 : (s[1] | 32) == 'b' ? 2 : 0;
    if (radix != 0) {
      for (uint32_t i = 2; i < s.size; ++i) {
        if (digitValue(s[i]) >= radix) return nan;
      }
      return digitsToNumber(s.sub(2), radix);
    }
  }
  return decimalPrefix(s) == s.size ? parseDecimal(s) : nan;
}

double parseFloatPrefix(Chars s) {
  s = trim(s);
  const size_t n = decimalPrefix(s);
  return n == 0 ? std::numeric_limits<double>::quiet_NaN() : parseDecimal(s.sub(0, n));
}

std::string numberToString(double d) {
  if (d != d) return "NaN";
  if (d == 0) return "0";
  if (std::isinf(d)) return d < 0 ? "-Infinity" : "Infinity";
  if (d < 0) return "-" + numberToString(-d);
  if (d < 1e15 && d == std::floor(d)) return std::to_string(static_cast<int64_t>(d));
  auto [digits, point] = shortest(d);
  const int k = static_cast<int>(digits.size());
  if (k <= point && point <= 21) return digits + std::string(static_cast<size_t>(point - k), '0');
  if (point > 0 && point <= 21) return digits.insert(static_cast<size_t>(point), 1, '.');
  if (point > -6 && point <= 0) return "0." + std::string(static_cast<size_t>(-point), '0') + digits;
  if (k > 1) digits.insert(1, 1, '.');
  return digits + exponentText(point - 1);
}

std::string numberToRadixString(double value, int radix) {
  if (radix == 10 || value != value || std::isinf(value) || value == 0) return numberToString(value);
  constexpr char kDigits[] = "0123456789abcdefghijklmnopqrstuvwxyz";
  const bool negative = value < 0;
  value = std::fabs(value);
  double integer = std::floor(value), fraction = value - integer;
  // As many digits as are needed to tell it from the next number.
  double delta = 0.5 * (std::nextafter(value, std::numeric_limits<double>::infinity()) - value);
  delta = std::max(std::nextafter(0.0, 1.0), delta);
  std::string after;
  if (fraction >= delta) {
    do {
      fraction *= radix;
      delta *= radix;
      const int digit = static_cast<int>(fraction);
      after += kDigits[digit];
      fraction -= digit;
      if (fraction > 0.5 || (fraction == 0.5 && (digit & 1))) {
        if (fraction + delta > 1) {
          // Rounds up, which may carry.
          for (;;) {
            if (after.empty()) {
              integer += 1;
              break;
            }
            const int last = digitValue(static_cast<char16_t>(after.back()));
            after.pop_back();
            if (last + 1 < radix) {
              after += kDigits[last + 1];
              break;
            }
          }
          break;
        }
      }
    } while (fraction >= delta);
  }
  std::string before;
  while (std::ilogb(integer) >= 53) {
    integer /= radix;
    before += '0';
  }
  do {
    const double rest = std::fmod(integer, radix);
    before += kDigits[static_cast<int>(rest)];
    integer = (integer - rest) / radix;
  } while (integer > 0);
  if (negative) before += '-';
  std::reverse(before.begin(), before.end());
  return after.empty() ? before : before + "." + after;
}

std::string toFixed(double d, int digits) {
  if (!(std::fabs(d) < 1e21)) return numberToString(d);
  if (d < 0) return "-" + toFixed(-d, digits);
  Decimal n = d == 0 ? Decimal{"0", 1} : exact(d);
  roundTo(n, n.point + digits);
  // 0.05 has no digits before the dot, and some that are missing behind it.
  std::string all = n.digits;
  if (n.point <= 0) all.insert(0, static_cast<size_t>(1 - n.point), '0');
  const size_t before = n.point <= 0 ? 1 : static_cast<size_t>(n.point);
  all.resize(before + static_cast<size_t>(digits), '0');
  if (digits > 0) all.insert(before, 1, '.');
  return all;
}

std::string toExponential(double d, int digits) {
  if (d < 0) return "-" + toExponential(-d, digits);
  Decimal n;
  if (d == 0) {
    n = {std::string(static_cast<size_t>(std::max(digits, 0)) + 1, '0'), 1};
  } else if (digits < 0) {
    n = shortest(d);
  } else {
    n = exact(d);
    roundTo(n, digits + 1);
    n.digits.resize(static_cast<size_t>(digits) + 1);
  }
  std::string s = n.digits;
  if (s.size() > 1) s.insert(1, 1, '.');
  return s + exponentText(n.point - 1);
}

std::string toPrecision(double d, int precision) {
  if (d < 0) return "-" + toPrecision(-d, precision);
  const auto p = static_cast<size_t>(precision);
  Decimal n;
  if (d == 0) {
    n = {std::string(p, '0'), 1};
  } else {
    n = exact(d);
    roundTo(n, precision);
    n.digits.resize(p);
  }
  const int e = n.point - 1;
  std::string s = n.digits;
  if (e < -6 || e >= precision) {
    if (p > 1) s.insert(1, 1, '.');
    return s + exponentText(e);
  }
  if (e == precision - 1) return s;
  if (e >= 0) return s.insert(static_cast<size_t>(e) + 1, 1, '.');
  return "0." + std::string(static_cast<size_t>(-e - 1), '0') + s;
}

}  // namespace twb::js
