#include <cstdint>

#include "css_page.h"

extern "C" int LLVMFuzzerTestOneInput(const uint8_t* data, size_t size) {
  using namespace twb::css;
  const std::string_view source(reinterpret_cast<const char*>(data), size);
  fuzz::Page page;
  // The size decides about quirks mode, so that the input is plain CSS.
  if (size % 2) page.document.quirksMode = twb::dom::QuirksMode::Full;
  const auto sheet = Stylesheet::parse(source, fuzz::Page::resolve);
  std::vector<AuthorSheet> sheets;
  for (const auto& i : sheet->imports()) {
    if (i.url.empty()) std::abort();
    sheets.push_back({Stylesheet::parse("p{color:red}", nullptr), i.media});
  }
  sheets.push_back({sheet, ""});
  page.engine.setAuthorSheets(std::move(sheets));
  page.styleAll();
  page.engine.setViewport({300, 400, 1});
  page.styleAll();
  return 0;
}
