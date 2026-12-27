#include "network/disposition.h"

#include <algorithm>
#include <cstdint>
#include <optional>

#include "base/strings.h"

namespace twb::network {
namespace {

constexpr size_t kMaxFileName = 1024;

std::string fromLatin1(std::string_view s) {
  std::string out;
  for (const char c : s) {
    const auto b = static_cast<uint8_t>(c);
    if (b < 0x80) {
      out += c;
    } else {
      out += {static_cast<char>(0xC0 | (b >> 6)), static_cast<char>(0x80 | (b & 0x3F))};
    }
  }
  return out;
}

bool isUtf8(std::string_view s) {
  // The replacement character may also have been there before; then this is a bad guess about a bad name.
  return cleanText(s, s.size() * 3).find("\xEF\xBF\xBD") == std::string::npos;
}

int hexDigit(char c) {
  if (isAsciiDigit(c)) return c - '0';
  const char l = asciiLower(c);
  return l >= 'a' && l <= 'f' ? l - 'a' + 10 : -1;
}

// charset'language'text, with % before what is not plain (RFC 8187).
std::optional<std::string> decodeExtended(std::string_view s) {
  const size_t first = s.find('\'');
  const size_t second = first == std::string_view::npos ? first : s.find('\'', first + 1);
  if (second == std::string_view::npos) return std::nullopt;
  std::string bytes;
  for (size_t i = second + 1; i < s.size(); ++i) {
    if (s[i] != '%') {
      bytes += s[i];
      continue;
    }
    if (i + 2 >= s.size() || hexDigit(s[i + 1]) < 0 || hexDigit(s[i + 2]) < 0) return std::nullopt;
    bytes += static_cast<char>(hexDigit(s[i + 1]) * 16 + hexDigit(s[i + 2]));
    i += 2;
  }
  const std::string_view charset = s.substr(0, first);
  if (equalsIgnoreAsciiCase(charset, "utf-8")) return isUtf8(bytes) ? std::optional(bytes) : std::nullopt;
  if (equalsIgnoreAsciiCase(charset, "iso-8859-1")) return fromLatin1(bytes);
  return std::nullopt;
}

struct Parameter {
  std::string name, value;
};

// Takes the next one, after its semicolon.
Parameter takeParameter(std::string_view& s) {
  Parameter out;
  const size_t end = std::min(s.find_first_of("=;"), s.size());
  out.name = toAsciiLower(trimHttpSpace(s.substr(0, end)));
  const bool hasValue = end < s.size() && s[end] == '=';
  s.remove_prefix(end);
  if (hasValue) {
    s.remove_prefix(1);
    s = trimHttpSpace(s);
    if (s.starts_with('"')) {
      size_t i = 1;
      for (; i < s.size() && s[i] != '"'; ++i) {
        if (s[i] == '\\' && i + 1 < s.size()) ++i;
        out.value += s[i];
      }
      s.remove_prefix(i);
    } else {
      out.value = trimHttpSpace(s.substr(0, s.find(';')));
    }
  }
  s.remove_prefix(std::min(s.find(';'), s.size()));
  if (!s.empty()) s.remove_prefix(1);
  return out;
}

}  // namespace

Disposition parseDisposition(std::string_view header) {
  Disposition out;
  const std::string_view type = trimHttpSpace(header.substr(0, header.find(';')));
  // What is not known is to be taken for an attachment, says the RFC. Some servers leave the type out.
  out.isAttachment = isHttpToken(type) && !equalsIgnoreAsciiCase(type, "inline");
  header.remove_prefix(std::min(header.find(';'), header.size()));
  if (!header.empty()) header.remove_prefix(1);
  bool isExtended = false;
  while (!header.empty()) {
    const Parameter p = takeParameter(header);
    if (p.name == "filename*" && !isExtended) {
      if (auto name = decodeExtended(p.value)) {
        out.fileName = std::move(*name);
        isExtended = true;
      }
    } else if (p.name == "filename" && out.fileName.empty()) {
      out.fileName = isUtf8(p.value) ? p.value : fromLatin1(p.value);
    }
  }
  out.fileName = cleanText(out.fileName, kMaxFileName);
  return out;
}

bool isShownAsPage(std::string_view type) {
  return type.starts_with("text/") || type.starts_with("image/") || type.ends_with("+xml") || type.ends_with("+json") ||
         type == "application/xml" || type == "application/json" || type == "application/javascript";
}

}  // namespace twb::network
