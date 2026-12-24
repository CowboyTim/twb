#pragma once

#include <string>

#include "dom/dom.h"

namespace twb::html {

// The HTML of what is in the node, as innerHTML gives it, or with the node itself.
std::string serialize(const dom::Node& node, bool includeSelf);

}  // namespace twb::html
