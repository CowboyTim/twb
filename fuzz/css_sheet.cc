#include <cstdint>
#include <cstdio>

#include "css/rule_tree.h"
#include "css_page.h"

extern "C" int LLVMFuzzerTestOneInput(const uint8_t* data, size_t size) {
  using namespace twb::css;
  const std::string_view source(reinterpret_cast<const char*>(data), size);
  fuzz::Page page;
  // The size decides about quirks mode, so that the input is plain CSS.
  if (size % 2) page.document.quirksMode = twb::dom::QuirksMode::Full;
  const auto sheet = Stylesheet::parse(source, fuzz::Page::resolve);
  // The way scripts see it. What that writes has to be the same rules again.
  const std::string text = RuleNode::parseSheet(sheet->source())->text();
  const std::string again = RuleNode::parseSheet(text)->text();
  if (again != text) {
    std::fprintf(stderr, "first:\n%s\nthen:\n%s\n", text.c_str(), again.c_str());
    std::abort();
  }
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
