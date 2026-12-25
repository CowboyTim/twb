#pragma once

#include <string>

#include "dom/dom.h"

namespace twb::html {

// An HTML element that never has an end tag.
bool isVoidElement(const dom::Element& e);

// The HTML of what is in the node, as innerHTML gives it, or with the node itself.
std::string serialize(const dom::Node& node, bool includeSelf);

// With shadow roots too, as <template shadowrootmode>: all that allow it, and these.
struct ShadowsToWrite {
  bool isAnySerializable = false;
  std::vector<const dom::DocumentFragment*> those;
};
std::string serialize(const dom::Node& node, bool includeSelf, const ShadowsToWrite& shadows);

// As XML, with every namespace declared where it is needed.
std::string serializeXml(const dom::Node& node, bool includeSelf);

}  // namespace twb::html
