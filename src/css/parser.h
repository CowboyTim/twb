#pragma once

#include <memory>
#include <string_view>
#include <vector>

#include "css/font_face.h"
#include "css/media.h"
#include "css/properties.h"
#include "css/registry.h"
#include "css/selector.h"
#include "css/style_engine.h"

namespace twb::css {

constexpr int kNoIndex = -1;

struct StyleRule {
  std::shared_ptr<const SelectorList> selectors;
  DeclarationBlock block;
  int condition = kNoIndex;  // the innermost @media around the rule
  int layer = kNoIndex;
};

struct Keyframe {
  std::vector<double> offsets;  // from 0 to 1
  DeclarationBlock block;       // without what cannot be animated
};
struct KeyframesRule {
  std::string name;
  std::vector<Keyframe> frames;  // as they were written
};

struct Stylesheet::Rules {
  struct Keyframes {
    std::shared_ptr<const KeyframesRule> rule;
    int condition = kNoIndex;
    int layer = kNoIndex;
  };
  struct FontFace {
    std::shared_ptr<const FontFaceRule> rule;
    int condition = kNoIndex;
    int layer = kNoIndex;
  };
  struct Condition {
    MediaQueryList media;
    int parent = kNoIndex;
  };
  // In order of appearance; a name may occur more than once.
  struct Layer {
    // Relative to `parent`. Empty for an anonymous layer, which is distinct
    // from all others.
    LayerName name;
    int parent = kNoIndex;
    int condition = kNoIndex;
  };

  std::vector<StyleRule> styles;
  std::vector<Condition> conditions;
  std::vector<Layer> layers;
  std::vector<Import> imports;
  std::vector<FontFace> fontFaces;
  std::vector<Keyframes> keyframes;
  struct Property {
    std::shared_ptr<const PropertyRule> rule;
    int condition = kNoIndex;
    int layer = kNoIndex;
  };
  std::vector<Property> properties;
};

// Parses the built-in stylesheet, which has a few keywords of its own.
std::shared_ptr<const Stylesheet::Rules> parseBuiltIn(std::string_view source);

// The content of a style attribute.
std::shared_ptr<const DeclarationBlock> parseInlineStyle(std::string_view source,
                                                         const UrlResolver& resolve);

}  // namespace twb::css
