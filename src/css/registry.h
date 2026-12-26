#pragma once

#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

#include "css/terms.h"
#include "css/values.h"

// Custom properties that say what they hold.
// https://drafts.css-houdini.org/css-properties-values-api/

namespace twb::css {

class CustomProperties;

// What a property may hold, such as "<length> | auto".
class Syntax {
 public:
  // Nothing if it is not valid.
  static std::optional<Syntax> parse(std::string_view text);

  bool isUniversal() const { return parts_.empty(); }
  // Reads a whole value, which has no references. Not for universal ones.
  // `type` becomes what it turned out to be, or "" for a word.
  std::optional<Terms> read(Tokens value, ParseContext& context, std::string_view* type = nullptr) const;

  bool operator==(const Syntax&) const = default;

 private:
  enum class Repeat : uint8_t { None, Spaces, Commas };
  struct Part {
    std::string_view grammar;  // empty: a word
    std::string word;
    Repeat repeat = Repeat::None;
    bool operator==(const Part&) const = default;
  };
  static bool one(const Part& p, Reader& c, ParseContext& context, Terms& out);

  std::vector<Part> parts_;
};

// From an @property rule or CSS.registerProperty().
struct PropertyRule {
  Atom name;
  std::string syntaxText;
  Syntax syntax;
  bool inherits = false;
  std::shared_ptr<const TokenList> initial;  // null: none
  Terms initialTerms;                        // unless the syntax is universal
  std::string initialText;                   // as it was written
};

// The name before the block of the rule, or "".
std::string propertyRuleName(Tokens prelude);
// Null if it is not valid as a whole. `initial` may be null.
std::shared_ptr<const PropertyRule> makePropertyRule(std::string_view name, std::string_view syntax, bool inherits,
                                                     const Tokens* initial, const ParseContext& context);
// The rule with this block.
std::shared_ptr<const PropertyRule> parsePropertyRule(std::string_view name, Tokens block, const ParseContext& context);

// Those of a document.
class Registry {
 public:
  using Map = std::unordered_map<Atom, std::shared_ptr<const PropertyRule>>;

  Registry() = default;
  Registry(Map rules, const LengthContext& context);

  const PropertyRule* find(const Atom& name) const {
    const auto it = rules_.find(name);
    return it == rules_.end() ? nullptr : it->second.get();
  }
  bool isEmpty() const { return rules_.empty(); }
  const Map& rules() const { return rules_; }
  // The initial values, from which every element starts. May be null.
  const std::shared_ptr<const CustomProperties>& initial() const { return initial_; }

 private:
  Map rules_;
  std::shared_ptr<const CustomProperties> initial_;
};

// As a computed value is kept.
std::shared_ptr<const TokenList> tokensOf(const Terms& computed);
// Whether it has lengths that depend on the font of an element.
bool dependsOnFont(const Terms& specified);

}  // namespace twb::css
