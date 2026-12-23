// Follows https://mimesniff.spec.whatwg.org/ where that is of use here.

#include "network/mime.h"

#include <algorithm>
#include <string_view>

#include "base/strings.h"

namespace twb::network {
namespace {

using namespace std::string_view_literals;

// Longer ones are no real types, and would take space in messages.
constexpr size_t kMaxTypeLength = 255;
constexpr size_t kMaxCharsetLength = 64;

std::string_view asText(std::span<const uint8_t> bytes) {
  return {reinterpret_cast<const char*>(bytes.data()), bytes.size()};
}

bool isType(std::string_view s) {
  const size_t slash = s.find('/');
  return s.size() <= kMaxTypeLength && slash != std::string_view::npos &&
         isHttpToken(s.substr(0, slash)) && isHttpToken(s.substr(slash + 1));
}

// Cuts off and returns what comes before the next separator outside quotes.
std::string_view takeUntil(std::string_view& s, char separator) {
  bool quoted = false;
  size_t i = 0;
  for (; i < s.size() && (quoted || s[i] != separator); ++i) {
    if (s[i] == '"') quoted = !quoted;
    if (s[i] == '\\' && quoted) ++i;
  }
  i = std::min(i, s.size());
  const std::string_view part = s.substr(0, i);
  s.remove_prefix(std::min(i + 1, s.size()));
  return trimHttpSpace(part);
}

std::string parseCharset(std::string_view parameters) {
  while (!parameters.empty()) {
    std::string_view value = takeUntil(parameters, ';');
    const size_t equals = value.find('=');
    if (equals == std::string_view::npos ||
        !equalsIgnoreAsciiCase(value.substr(0, equals), "charset")) {
      continue;
    }
    value.remove_prefix(equals + 1);
    if (value.starts_with('"')) {
      value.remove_prefix(1);
      value = value.substr(0, value.find('"'));
    }
    if (value.size() <= kMaxCharsetLength && isHttpToken(value)) return std::string(value);
  }
  return "";
}

}  // namespace

ContentType contentType(const net::ResponseHead& head) {
  // The last valid one counts, whether in fields of their own or in a list.
  ContentType result;
  for (const net::Header& h : head.headers) {
    if (!equalsIgnoreAsciiCase(h.name, "Content-Type")) continue;
    std::string_view list = h.value;
    while (!list.empty()) {
      std::string_view parameters = takeUntil(list, ',');
      const std::string type = toAsciiLower(takeUntil(parameters, ';'));
      if (!isType(type) || type == "*/*") continue;
      std::string charset = parseCharset(parameters);
      if (charset.empty() && type == result.mimeType) charset = result.charset;
      result = {type, std::move(charset)};
    }
  }
  // Servers use these to say that they do not know.
  if (result.mimeType == "unknown/unknown" || result.mimeType == "application/unknown") result = {};
  return result;
}

std::string sniffImage(std::span<const uint8_t> start) {
  const std::string_view s = asText(start);
  if (s.starts_with("\x89PNG\r\n\x1a\n"sv)) return "image/png";
  if (s.starts_with("\xff\xd8\xff"sv)) return "image/jpeg";
  if (s.starts_with("GIF87a"sv) || s.starts_with("GIF89a"sv)) return "image/gif";
  if (s.starts_with("RIFF"sv) && s.size() >= 14 && s.substr(8, 6) == "WEBPVP"sv) return "image/webp";
  if (s.size() >= 12 && s.substr(4, 4) == "ftyp"sv &&
      (s.substr(8, 4) == "avif"sv || s.substr(8, 4) == "avis"sv)) {
    return "image/avif";
  }
  if (s.starts_with("\0\0\1\0"sv) || s.starts_with("\0\0\2\0"sv)) return "image/x-icon";
  // "BM" alone could start a text; bytes 6 to 9 are always 0 in practice.
  if (s.starts_with("BM"sv) && s.size() >= 10 && s.substr(6, 4) == "\0\0\0\0"sv) return "image/bmp";
  return "";
}

std::string sniffUnknown(std::span<const uint8_t> start) {
  start = start.first(std::min(start.size(), kSniffSize));
  const std::string_view s = asText(start);

  std::string_view markup = s;
  if (markup.starts_with("\xef\xbb\xbf"sv)) markup.remove_prefix(3);
  markup.remove_prefix(std::min(markup.find_first_not_of("\t\n\f\r "), markup.size()));
  if (markup.starts_with("<!--")) return "text/html";
  if (markup.starts_with("<?xml")) return "text/xml";
  for (const std::string_view tag :
       {"<!doctype html", "<html", "<head", "<script", "<iframe", "<h1", "<div", "<font", "<table",
        "<a", "<style", "<title", "<b", "<body", "<br", "<p"}) {
    if (markup.size() > tag.size() && equalsIgnoreAsciiCase(markup.substr(0, tag.size()), tag) &&
        "\t\n\f\r />"sv.find(markup[tag.size()]) != std::string_view::npos) {
      return "text/html";
    }
  }
  if (s.starts_with("%PDF-")) return "application/pdf";
  if (const std::string image = sniffImage(start); !image.empty()) return image;

  if (s.starts_with("\xfe\xff"sv) || s.starts_with("\xff\xfe"sv)) return "text/plain";  // UTF-16
  const bool binary = std::any_of(start.begin(), start.end(), [](uint8_t b) {
    return b <= 0x08 || b == 0x0b || (b >= 0x0e && b <= 0x1a) || (b >= 0x1c && b <= 0x1f);
  });
  return binary ? "application/octet-stream" : "text/plain";
}

bool isDocumentType(const std::string& m) {
  if (m == "image/svg+xml") return false;
  return m == "text/html" || m == "text/plain" || m == "text/json" || m == "application/json" ||
         m.ends_with("+json") || m == "text/xml" || m == "application/xml" || m.ends_with("+xml");
}

}  // namespace twb::network
