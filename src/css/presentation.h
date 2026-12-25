#pragma once

#include "css/properties.h"
#include "css/terms.h"
#include "dom/dom.h"
#include "gfx/path.h"

namespace twb::css {

// Appends the declarations that an element's presentational attributes, such
// as bgcolor and align, stand for.
void addPresentationalHints(const dom::Element& element, const UrlResolver& resolve,
                            DeclarationBlock& out);

// The transform attributes of SVG, whose numbers have no units. Nothing after a mistake.
std::optional<std::vector<Term>> parseSvgTransform(std::string_view s);
// The same as numbers.
struct SvgFunction {
  // As scripts number them.
  enum class Kind : uint8_t { Matrix = 1, Translate, Scale, Rotate, SkewX, SkewY } kind = Kind::Matrix;
  // For a matrix, all of it. An angle, perhaps with a point to turn around. What was
  // left out for the others is there.
  std::vector<double> numbers;
  gfx::Affine matrix() const;
};
std::optional<std::vector<SvgFunction>> readSvgTransform(std::string_view s);

// "Rules for parsing a legacy color value" of the HTML standard, which find a
// color in almost anything.
std::optional<gfx::Color> parseLegacyColor(std::string_view s);

}  // namespace twb::css
