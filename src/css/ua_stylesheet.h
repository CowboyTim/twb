#pragma once

#include <memory>

#include "css/parser.h"

namespace twb::css {

// The built-in stylesheet, after the rendering section of the HTML standard.
const Stylesheet::Rules& builtInRules();
// Rules that are added for documents in quirks mode.
const Stylesheet::Rules& builtInQuirksRules();

}  // namespace twb::css
