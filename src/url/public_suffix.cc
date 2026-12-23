#include <algorithm>
#include <string>
#include <string_view>

#include "base/strings.h"
#include "url/url.h"

namespace twb::url {
namespace {

// Sorted lines, searched in place. An array of strings would need relocating at
// every process start. GCC and Clang take literals far longer than the standard's
// minimum, which is all that Clang warns about.
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Woverlength-strings"
constexpr std::string_view kRules =
#include "url/public_suffixes.inc"
    ;
#pragma GCC diagnostic pop

bool hasRule(std::string_view rule) {
  size_t low = 0, high = kRules.size();  // both at the start of a line, or the end
  while (low < high) {
    size_t start = low + (high - low) / 2;
    while (start > low && kRules[start - 1] != '\n') --start;
    const size_t end = kRules.find('\n', start);
    const int order = kRules.substr(start, end - start).compare(rule);
    if (order == 0) return true;
    if (order < 0) {
      low = end + 1;
    } else {
      high = start;
    }
  }
  return false;
}

// Where the public suffix starts. An unlisted top-level domain is one.
size_t publicSuffixStart(std::string_view host) {
  size_t start = 0;
  for (;;) {
    const std::string_view suffix = host.substr(start);
    const size_t dot = suffix.find('.');
    if (dot == std::string_view::npos) return start;
    const std::string_view parent = suffix.substr(dot + 1);
    if (suffix.size() <= 253) {  // the longest name DNS allows
      if (hasRule("!" + std::string(suffix))) return start + dot + 1;
      if (hasRule(suffix) || hasRule("*." + std::string(parent))) return start;
    }
    start += dot + 1;
  }
}

}  // namespace

std::string registrableDomain(std::string_view host) {
  const std::string lower = toAsciiLower(host);
  std::string_view name = lower;
  if (name.ends_with('.')) name.remove_suffix(1);
  if (name.empty() || name.front() == '[' || name.front() == '.' ||
      name.find("..") != std::string_view::npos) {
    return "";
  }
  // Url turns every host whose last label is a number into an IPv4 address.
  const std::string_view last = name.substr(name.rfind('.') + 1);
  if (std::all_of(last.begin(), last.end(), isAsciiDigit)) return "";

  const size_t suffix = publicSuffixStart(name);
  if (suffix == 0) return "";
  const size_t dot = name.rfind('.', suffix - 2);
  return lower.substr(dot == std::string_view::npos ? 0 : dot + 1);
}

}  // namespace twb::url
