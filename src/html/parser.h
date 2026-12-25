#pragma once

#include <memory>
#include <string>
#include <string_view>

#include "dom/dom.h"

namespace twb::html {

class XmlParser;

struct ParserOptions {
  // Scripts run: <noscript> content is parsed as text, and the parser waits at
  // the end of each <script>.
  bool scripting = false;
  // XML instead, which is parsed once all of it is there. Nothing can be inserted.
  bool isXml = false;
  // <template shadowrootmode> makes a shadow root.
  bool hasShadows = false;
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

  // With scripting, write() and finish() do nothing further once a <script> has
  // ended. This returns it, once. After resume() parsing goes on.
  dom::Element* takeScript();
  void resume();
  bool isPaused() const;

  // For document.write() while that script runs; see Tokenizer.
  size_t beginScript();
  void insert(std::string_view utf8);
  void resumeInserted();
  void endScript(size_t before);

  // The parser of an XML document, else null.
  const XmlParser* xml() const;

  // The nodes that must not be freed while the parser is in use.
  std::vector<dom::Node*> nodes() const;

 private:
  struct Impl;
  std::unique_ptr<Impl> impl_;
};

// Parses as innerHTML does, with `context` as the element whose content it is.
// The nodes belong to the context's document.
dom::DocumentFragment& parseFragment(dom::Element& context, std::string_view utf8,
                                     ParserOptions options = {});

}  // namespace twb::html
