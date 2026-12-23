#include "renderer/data_url.h"

#include <algorithm>

namespace twb::renderer {
namespace {

char lower(char c) { return c >= 'A' && c <= 'Z' ? static_cast<char>(c + 32) : c; }

std::string trimmedLower(std::string_view s) {
  while (!s.empty() && s.front() == ' ') s.remove_prefix(1);
  while (!s.empty() && s.back() == ' ') s.remove_suffix(1);
  std::string out(s);
  std::transform(out.begin(), out.end(), out.begin(), lower);
  return out;
}

int hexDigit(char c) {
  if (c >= '0' && c <= '9') return c - '0';
  c = lower(c);
  return c >= 'a' && c <= 'f' ? c - 'a' + 10 : -1;
}

std::vector<uint8_t> percentDecoded(std::string_view s) {
  std::vector<uint8_t> out;
  out.reserve(s.size());
  for (size_t i = 0; i < s.size(); ++i) {
    if (s[i] == '%' && i + 2 < s.size() && hexDigit(s[i + 1]) >= 0 && hexDigit(s[i + 2]) >= 0) {
      out.push_back(static_cast<uint8_t>(hexDigit(s[i + 1]) * 16 + hexDigit(s[i + 2])));
      i += 2;
    } else {
      out.push_back(static_cast<uint8_t>(s[i]));
    }
  }
  return out;
}

int base64Digit(uint8_t c) {
  if (c >= 'A' && c <= 'Z') return c - 'A';
  if (c >= 'a' && c <= 'z') return c - 'a' + 26;
  if (c >= '0' && c <= '9') return c - '0' + 52;
  return c == '+' ? 62 : c == '/' ? 63 : -1;
}

// The WHATWG "forgiving-base64 decode".
std::optional<std::vector<uint8_t>> base64Decoded(const std::vector<uint8_t>& in) {
  std::vector<uint8_t> digits;
  for (const uint8_t c : in) {
    if (c != ' ' && c != '\t' && c != '\n' && c != '\f' && c != '\r') digits.push_back(c);
  }
  if (digits.size() % 4 == 0) {
    for (int i = 0; i < 2 && !digits.empty() && digits.back() == '='; ++i) digits.pop_back();
  }
  if (digits.size() % 4 == 1) return std::nullopt;
  std::vector<uint8_t> out;
  uint32_t bits = 0;
  int count = 0;
  for (const uint8_t c : digits) {
    const int d = base64Digit(c);
    if (d < 0) return std::nullopt;
    bits = bits << 6 | static_cast<uint32_t>(d);
    count += 6;
    if (count >= 8) {
      count -= 8;
      out.push_back(static_cast<uint8_t>(bits >> count));
    }
  }
  return out;
}

}  // namespace

std::optional<DataUrl> parseDataUrl(const url::Url& url) {
  if (url.scheme() != "data") return std::nullopt;
  const std::string href = url.href(false);
  const std::string_view all = std::string_view(href).substr(5);
  const size_t comma = all.find(',');
  if (comma == std::string_view::npos) return std::nullopt;

  DataUrl out;
  std::string_view head = all.substr(0, comma);
  bool isBase64 = false;
  for (bool first = true; !head.empty(); first = false) {
    const size_t end = std::min(head.find(';'), head.size());
    const std::string part = trimmedLower(head.substr(0, end));
    head.remove_prefix(std::min(end + 1, head.size()));
    if (first && part.find('/') != std::string::npos) {
      out.mimeType = part;
    } else if (part.starts_with("charset=")) {
      out.charset = part.substr(8);
    } else {
      isBase64 = part == "base64";
    }
  }
  if (out.mimeType.empty()) out.mimeType = "text/plain";
  out.bytes = percentDecoded(all.substr(comma + 1));
  if (!isBase64) return out;
  auto decoded = base64Decoded(out.bytes);
  if (!decoded) return std::nullopt;
  out.bytes = std::move(*decoded);
  return out;
}

}  // namespace twb::renderer
