#pragma once

#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "css/style_engine.h"
#include "css/properties.h"
#include "css/values.h"

// @font-face rules, and what scripts make instead of them.

namespace twb::css {

struct FontFaceRule {
  struct Source {
    bool isLocal = false;
    std::string name;  // of an installed font, or an absolute URL
  };
  std::string family;
  std::vector<Source> sources;  // those that can be read, in order of preference
  uint16_t minWeight = 400, maxWeight = 400;
  bool italic = false;
  std::vector<std::pair<char32_t, char32_t>> ranges;  // first and last; empty: all characters
  float sizeAdjust = 1;
  std::optional<float> ascent, descent, lineGap;  // of the font size
  // The descriptors as scripts see them, where they are not the initial ones.
  std::vector<std::pair<std::string, std::string>> texts;

  bool covers(char32_t c) const;
  // That of a descriptor; the initial one if there is none.
  std::string text(std::string_view descriptor) const;
  bool operator==(const FontFaceRule& other) const { return texts == other.texts; }
};

// Returns false, and changes nothing, if the value is not valid.
bool setDescriptor(FontFaceRule& rule, std::string_view name, Tokens value, const ParseContext& context);
bool setDescriptor(FontFaceRule& rule, std::string_view name, std::string_view value, const UrlResolver& resolve);

// The style with this value of the `font` property, as scripts give it to a canvas
// or to document.fonts. Nothing if it is not valid.
std::optional<ComputedStyle> parseFont(std::string_view font, const ComputedStyle& parent = initialStyle());
// The same for the value of any property.
std::optional<ComputedStyle> parseOnto(Prop prop, std::string_view text, const ComputedStyle& parent);

}  // namespace twb::css
