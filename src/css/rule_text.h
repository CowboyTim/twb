#pragma once

#include <string>
#include <string_view>
#include <vector>

#include "css/tokenizer.h"

// What comes before the block of a rule, the way scripts see it.
namespace twb::css {

// Selectors that were parsed without an error. Those of nested rules always say where the outer one is.
std::string selectorText(Tokens tokens, bool isNested = false);

// Media queries, one by one. Those that are not valid become "not all".
std::vector<std::string> mediaTexts(std::string_view source);
std::string mediaText(std::string_view source);

}  // namespace twb::css
