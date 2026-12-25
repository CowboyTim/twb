#pragma once

#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "dom/dom.h"

namespace twb::html {

struct XmlError {
  std::string message;
  size_t line = 1, column = 1;
};

// Reads an XML document, with namespaces and with the entities that it declares
// itself. Nothing else is ever loaded. After an error, what came before it is
// in the document.
class XmlParser {
 public:
  // With scripting, parsing stops at the end of each <script>.
  explicit XmlParser(dom::Document& document, bool scripting = false);
  // Puts what may be inside of the context into the fragment.
  XmlParser(const dom::Element& context, dom::DocumentFragment& into);
  ~XmlParser();

  // Nothing is parsed before all of it is there.
  void write(std::string_view utf8);
  void finish();
  dom::Element* takeScript();
  void resume();
  bool isPaused() const;
  std::vector<dom::Node*> nodes() const;

  const std::string& text() const;
  const std::optional<XmlError>& error() const;

 private:
  struct Impl;
  std::unique_ptr<Impl> impl_;
};

std::optional<XmlError> parseXml(dom::Document& document, std::string_view utf8);

// What scripts and people see of an error: https://html.spec.whatwg.org/multipage/dynamic-markup-insertion.html#dom-domparser-parsefromstring
void replaceWithError(dom::Document& document, const XmlError& error);

}  // namespace twb::html
