#pragma once

#include <string>
#include <string_view>

namespace twb {

constexpr char asciiLower(char c) { return c >= 'A' && c <= 'Z' ? static_cast<char>(c + 32) : c; }
constexpr bool isAsciiDigit(char c) { return c >= '0' && c <= '9'; }
constexpr bool isAsciiAlnum(char c) {
  const char l = asciiLower(c);
  return isAsciiDigit(c) || (l >= 'a' && l <= 'z');
}

std::string toAsciiLower(std::string_view s);
bool equalsIgnoreAsciiCase(std::string_view a, std::string_view b);

// Strips spaces and tabs, the optional whitespace of HTTP headers.
std::string_view trimHttpSpace(std::string_view s);

// Replaces invalid UTF-8 with U+FFFD and control characters with spaces, and cuts
// the text after `maxBytes` at most, but not within a character.
std::string cleanText(std::string_view s, size_t maxBytes);

// Whether a list with spaces between its words has this one, in any case.
bool hasWord(std::string_view list, std::string_view word);

// Offsets between UTF-16, which scripts count in, and bytes. One within a character
// becomes that before it.
size_t utf16Length(std::string_view utf8);
size_t toByteOffset(std::string_view utf8, size_t utf16);
inline size_t toUtf16Offset(std::string_view utf8, size_t bytes) { return utf16Length(utf8.substr(0, bytes)); }

// Where the character before or after this place begins or ends, in bytes.
size_t utf8Before(std::string_view s, size_t at);
size_t utf8After(std::string_view s, size_t at);

std::string encodeBase64(std::string_view bytes);

// RFC 9110 token: a method or header field name.
bool isHttpToken(std::string_view s);

}  // namespace twb
