#include "base/strings.h"

#include <algorithm>
#include <cstdint>

namespace twb {

std::string toAsciiLower(std::string_view s) {
  std::string out(s);
  std::transform(out.begin(), out.end(), out.begin(), asciiLower);
  return out;
}

bool equalsIgnoreAsciiCase(std::string_view a, std::string_view b) {
  return std::equal(a.begin(), a.end(), b.begin(), b.end(),
                    [](char x, char y) { return asciiLower(x) == asciiLower(y); });
}

std::string_view trimHttpSpace(std::string_view s) {
  const size_t first = s.find_first_not_of(" \t");
  if (first == std::string_view::npos) return {};
  return s.substr(first, s.find_last_not_of(" \t") - first + 1);
}

std::string cleanText(std::string_view s, size_t maxBytes) {
  std::string out;
  for (size_t i = 0; i < s.size();) {
    const auto at = [&](size_t k) { return i + k < s.size() ? static_cast<uint8_t>(s[i + k]) : 0u; };
    const unsigned c = at(0);
    size_t length = c < 0x80 ? 1 : c >= 0xC2 && c < 0xE0 ? 2 : c >= 0xE0 && c < 0xF0 ? 3
                    : c >= 0xF0 && c < 0xF5 ? 4 : 0;
    for (size_t k = 1; k < length; ++k) {
      if ((at(k) & 0xC0) != 0x80) length = 0;
    }
    // Overlong forms, surrogates, and what is beyond U+10FFFF.
    if ((c == 0xE0 && at(1) < 0xA0) || (c == 0xED && at(1) >= 0xA0) || (c == 0xF0 && at(1) < 0x90) ||
        (c == 0xF4 && at(1) >= 0x90)) {
      length = 0;
    }
    const std::string_view piece = length == 0 ? "\xEF\xBF\xBD"
                                   : c < 0x20 || c == 0x7F ? " " : s.substr(i, length);
    if (out.size() + piece.size() > maxBytes) break;
    out += piece;
    i += std::max<size_t>(length, 1);
  }
  return out;
}

bool isHttpToken(std::string_view s) {
  constexpr std::string_view kSymbols = "!#$%&'*+-.^_`|~";
  return !s.empty() && std::all_of(s.begin(), s.end(), [&](char c) {
    return isAsciiAlnum(c) || kSymbols.find(c) != std::string_view::npos;
  });
}

bool hasWord(std::string_view list, std::string_view word) {
  constexpr std::string_view kSpace = " \t\n\f\r";
  while (true) {
    list.remove_prefix(std::min(list.find_first_not_of(kSpace), list.size()));
    if (list.empty()) return false;
    const size_t end = std::min(list.find_first_of(kSpace), list.size());
    if (equalsIgnoreAsciiCase(list.substr(0, end), word)) return true;
    list.remove_prefix(end);
  }
}

size_t utf16Length(std::string_view s) {
  size_t n = 0;
  for (const char ch : s) {
    const auto b = static_cast<uint8_t>(ch);
    n += ((b & 0xC0) != 0x80 ? 1u : 0u) + (b >= 0xF0 ? 1u : 0u);
  }
  return n;
}

size_t toByteOffset(std::string_view s, size_t utf16) {
  size_t at = 0;
  while (at < s.size() && utf16 > 0) {
    const auto b = static_cast<uint8_t>(s[at]);
    const size_t units = b >= 0xF0 ? 2 : 1;
    if (utf16 < units) break;  // within a character: before it
    utf16 -= units;
    at += b >= 0xF0 ? 4 : b >= 0xE0 ? 3 : b >= 0xC0 ? 2 : 1;
  }
  return std::min(at, s.size());
}

size_t utf8Before(std::string_view s, size_t at) {
  if (at > 0) --at;
  while (at > 0 && (static_cast<uint8_t>(s[at]) & 0xC0) == 0x80) --at;
  return at;
}
size_t utf8After(std::string_view s, size_t at) {
  if (at < s.size()) ++at;
  while (at < s.size() && (static_cast<uint8_t>(s[at]) & 0xC0) == 0x80) ++at;
  return at;
}

std::string encodeBase64(std::string_view bytes) {
  static constexpr char kDigits[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
  std::string out;
  out.reserve((bytes.size() + 2) / 3 * 4);
  uint32_t bits = 0;
  int count = 0;
  for (const char c : bytes) {
    bits = bits << 8 | static_cast<uint8_t>(c);
    for (count += 8; count >= 6; count -= 6) out += kDigits[bits >> (count - 6) & 63];
  }
  if (count > 0) out += kDigits[bits << (6 - count) & 63];
  while (out.size() % 4 != 0) out += '=';
  return out;
}

}  // namespace twb
