#pragma once

#include <string>

#include "dom/dom.h"

namespace twb::html {

// An HTML element that never has an end tag.
bool isVoidElement(const dom::Element& e);

// The HTML of what is in the node, as innerHTML gives it, or with the node itself.
std::string serialize(const dom::Node& node, bool includeSelf);

// As XML, with every namespace declared where it is needed.
std::string serializeXml(const dom::Node& node, bool includeSelf);

}  // namespace twb::html
