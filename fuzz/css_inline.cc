#include <cstdint>

#include "css_page.h"

extern "C" int LLVMFuzzerTestOneInput(const uint8_t* data, size_t size) {
  using namespace twb;
  const std::string source(reinterpret_cast<const char*>(data), size);
  css::fuzz::Page page;
  page.document.documentElement()->setAttribute(Atom("style"), source);
  page.target->setAttribute(Atom("style"), source);
  // The presentational attributes have small parsers of their own.
  for (const std::string_view name : {"bgcolor", "width", "border", "align", "dir", "size"}) {
    page.target->parentElement()->setAttribute(Atom(name), source);
    page.add(*page.document.body(), "table", {{name, source}});
    page.add(*page.document.body(), "font", {{name, source}, {"color", source}, {"face", source}});
  }
  page.styleAll();
  return 0;
}
