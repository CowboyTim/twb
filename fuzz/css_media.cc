#include <cstdint>

#include "css_page.h"

extern "C" int LLVMFuzzerTestOneInput(const uint8_t* data, size_t size) {
  using namespace twb::css;
  const std::string_view query(reinterpret_cast<const char*>(data), size);
  static const auto* page = new fuzz::Page();
  const bool result = page->engine.matchesMedia(query);
  // White space at the end makes no difference. Strings and escapes could
  // take it in, and an unclosed comment as well.
  if (query.find_first_of("\"'\\/") == std::string_view::npos &&
      page->engine.matchesMedia(std::string(query) + " ") != result) {
    std::abort();
  }
  return 0;
}
