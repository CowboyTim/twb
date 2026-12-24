#include "base/form_header.h"

#include <algorithm>
#include <cstdint>
#include <string>

#include "base/strings.h"

namespace twb {
namespace {

bool hasUnsafeByte(std::string_view s) {
  return std::any_of(s.begin(), s.end(), [](char c) {
    const auto b = static_cast<uint8_t>(c);
    return (b < 0x20 && b != '\t') || b == 0x7F || std::string_view("\"():<>?@[\\]{}").find(c) != std::string_view::npos;
  });
}

}  // namespace

bool isFormHeaderName(std::string_view name) {
  const std::string n = toAsciiLower(name);
  return n == "accept" || n == "accept-language" || n == "content-language" || n == "content-type";
}

bool isFormHeader(std::string_view name, std::string_view value) {
  if (value.size() > kMaxFormHeader || !isFormHeaderName(name)) return false;
  if (equalsIgnoreAsciiCase(name, "accept")) return !hasUnsafeByte(value);
  if (equalsIgnoreAsciiCase(name, "content-type")) {
    if (hasUnsafeByte(value)) return false;
    const std::string type = toAsciiLower(trimHttpSpace(value.substr(0, value.find(';'))));
    return type == "application/x-www-form-urlencoded" || type == "multipart/form-data" || type == "text/plain";
  }
  return std::all_of(value.begin(), value.end(),
                     [](char c) { return isAsciiAlnum(c) || std::string_view(" *,-.;=").find(c) != std::string_view::npos; });
}

}  // namespace twb
