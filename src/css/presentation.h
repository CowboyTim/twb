#pragma once

#include "css/properties.h"
#include "dom/dom.h"

namespace twb::css {

// Appends the declarations that an element's presentational attributes, such
// as bgcolor and align, stand for.
void addPresentationalHints(const dom::Element& element, const UrlResolver& resolve,
                            DeclarationBlock& out);

// "Rules for parsing a legacy color value" of the HTML standard, which find a
// color in almost anything.
std::optional<gfx::Color> parseLegacyColor(std::string_view s);

}  // namespace twb::css
