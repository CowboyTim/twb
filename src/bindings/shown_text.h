#pragma once

#include <string>

#include "bindings/context.h"
#include "dom/range.h"

namespace twb::bindings {

// The text of an element as it looks, with line breaks between blocks.
std::string shownText(Client& client, const dom::Element& of);
// What is between the two, also in shadow trees, as it is copied.
std::string shownText(Client& client, const dom::Position& from, const dom::Position& to);

}  // namespace twb::bindings
