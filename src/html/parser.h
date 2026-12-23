#pragma once

#include <memory>
#include <string>
#include <string_view>

#include "dom/dom.h"

namespace twb::html {

struct ParserOptions {
  // Whether <noscript> content is parsed as text. Off until scripts run (M5).
  bool scripting = false;
};

// Builds a document from HTML as it arrives, following the WHATWG tokenizer and
// tree construction algorithms, error recovery included. No input is an error.
class Parser {
 public:
  explicit Parser(dom::Document& document, ParserOptions options = {});
  ~Parser();

  // Takes any piece of the input: tags, character references and even UTF-8
  // sequences may be split between calls. The result does not depend on how
  // the input was divided.
  void write(std::string_view utf8);
  void finish();

 private:
  struct Impl;
  std::unique_ptr<Impl> impl_;
};

// Parses as innerHTML does, with `context` as the element whose content it is.
// The nodes belong to the context's document.
dom::DocumentFragment& parseFragment(dom::Element& context, std::string_view utf8,
                                     ParserOptions options = {});

}  // namespace twb::html
