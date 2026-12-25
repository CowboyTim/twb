#pragma once

#include <vector>

#include "base/atom.h"
#include "css/values.h"

// Conditions for whole groups of rules: @media, @supports, and what may follow
// the URL of an @import.

namespace twb::css {

struct MediaCondition {
  enum class Kind : uint8_t { Unknown, And, Or, Not, Constant, Scripting, Feature } kind = Kind::Unknown;
  enum class Subject : uint8_t { Width, Height, AspectRatio, Resolution } subject{};
  enum class Compare : uint8_t { None, Less, LessEqual, Equal, GreaterEqual, Greater };
  bool constant = false;
  std::vector<MediaCondition> operands;
  // "subject op value", twice for a range with two ends.
  Compare compare[2] = {Compare::None, Compare::None};
  Value value[2];  // a length, or a number: a ratio or dots per pixel
};

class MediaQueryList {
 public:
  // Never fails; an invalid query matches nothing.
  static MediaQueryList parse(Tokens tokens);

  // An empty list matches.
  bool matches(const Viewport& viewport) const;
  // Whether this is one query, and one that can be read.
  static bool isValid(Tokens tokens);

 private:
  struct Query {
    bool negated = false;
    bool isInvalid = false;
    bool typeMatches = true;
    std::optional<MediaCondition> condition;
  };
  std::vector<Query> queries_;
};

// The condition of @supports.
bool evaluateSupports(Tokens tokens);
// As CSS.supports() has it.
bool supports(std::string_view condition);
bool supports(std::string_view property, std::string_view value);

using LayerName = std::vector<Atom>;
// Such as "a.b".
std::optional<LayerName> parseLayerName(Tokens tokens);

// [layer | layer(name)]? [supports(condition)]? media-query-list?
struct ImportConditions {
  std::optional<LayerName> layer;  // empty if anonymous
  bool supported = true;
  MediaQueryList media;

  static ImportConditions parse(Tokens tokens);
};

}  // namespace twb::css
