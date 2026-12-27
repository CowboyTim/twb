#pragma once

#include <array>
#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <vector>

#include "base/atom.h"
#include "css/style_engine.h"
#include "css/tokenizer.h"
#include "dom/dom.h"

// Selectors Level 4.

namespace twb::css {

struct Selector;
using SelectorList = std::vector<Selector>;

enum class SimpleKind : uint8_t {
  Universal, Type, Id, Class, Attribute,
  Nesting,  // '&' without a parent rule
  Anchor,   // the element a relative selector in :has() starts from
  Never,    // valid, but matches nothing here
  Root, Scope, Empty, FirstChild, LastChild, OnlyChild, FirstOfType, LastOfType, OnlyOfType,
  NthChild, NthLastChild, NthOfType, NthLastOfType,
  Link, Hover, Active, Focus, FocusVisible, FocusWithin, Checked, Disabled, Enabled, Required, Optional,
  PlaceholderShown, ReadOnly, ReadWrite, Indeterminate, Default, Open, Lang, DirLtr, DirRtl,
  Is, Not, Has,
  Any,  // stands for a pseudo-element, which is known from elsewhere
  Host, HostContext,  // the host of the shadow tree that the rule is in
  Part,               // `value` has the names, with spaces around each
  Defined, State, HasSlotted,
};

enum class AttributeMatch : uint8_t { Exists, Equals, Includes, Dash, Prefix, Suffix, Substring };

struct SimpleSelector {
  SimpleKind kind = SimpleKind::Universal;
  AttributeMatch match = AttributeMatch::Exists;
  bool ignoreCase = false;      // attribute value: "i"
  bool ignoreHtmlCase = false;  // the same, on HTML elements only
  Atom name;                    // type, id, class or attribute
  Atom lowerName;               // type or attribute, for HTML elements
  std::string value;            // attribute value, or languages separated by commas
  int32_t a = 0, b = 0;         // :nth-*(an+b)
  // :is(), :not(), :has(), "of S", and '&' in a nested rule.
  std::shared_ptr<const SelectorList> list;
};

// Slotted: the compound to the left is for the slot that shows the element. Part:
// it is for the host that has the element as a part.
enum class Combinator : uint8_t { None, Descendant, Child, NextSibling, SubsequentSibling, Slotted, Part };

struct Compound {
  std::vector<SimpleSelector> simples;
  // How the next compound in the list, the one to the left, relates to this.
  Combinator combinator = Combinator::None;
};

// Unknown: a pseudo-element that is valid but not generated.
enum class PseudoTarget : uint8_t { None, Before, After, FileButton, Unknown };

// Which elements a selector in a shadow tree, or one that looks into it, is for.
enum class SubjectKind : uint8_t { Normal, Host, Slotted, Part };

struct Selector {
  std::vector<Compound> compounds;  // from right to left
  uint32_t specificity = 0;         // 10 bits each for ids, classes and types
  uint32_t complexity = 0;          // simple selectors, including nested ones
  PseudoTarget pseudo = PseudoTarget::None;
  bool usesHover = false;
  SubjectKind subject = SubjectKind::Normal;
};

// `parent` is the selector list of the enclosing style rule, if any. Returns
// null if any selector in the list is invalid.
std::shared_ptr<const SelectorList> parseSelectorList(
    Tokens tokens, const std::shared_ptr<const SelectorList>& parent);

// "2n+1", "odd" and the like.
bool parseNth(Tokens tokens, int32_t& a, int32_t& b);

struct MatchContext {
  const dom::Element* root = nullptr;
  bool quirks = false;  // classes and ids are case-insensitive
  Interaction interaction;
  const dom::Element* anchor = nullptr;
  const dom::Element* scope = nullptr;  // null: the root
  // The shadow tree that the selector belongs to, or null.
  const dom::DocumentFragment* shadow = nullptr;
  const dom::Element* slot = nullptr;  // for Combinator::Slotted
  const dom::Element* partHost = nullptr;               // for Combinator::Part
  const std::vector<std::string>* partNames = nullptr;  // that the element has there
};

// Ignores the pseudo-element.
bool matches(const Selector& selector, const dom::Element& element, const MatchContext& context);

// Direction of an element according to dir attributes.
Direction directionality(const dom::Element& element);

// The name in lower case; the same atom if it already is.
Atom foldCase(const Atom& name);

// Tells quickly that an element has no ancestor with some name, class or id.
class AncestorFilter {
 public:
  static uint32_t hashType(const Atom& lowerName) { return hash(lowerName, 1); }
  static uint32_t hashId(const Atom& id) { return hash(id, 2); }
  static uint32_t hashClass(const Atom& name) { return hash(name, 3); }

  void build(const dom::Element& element, bool quirks);
  bool mayContain(uint32_t h) const {
    return all_ || ((bits_[(h & 1023) / 64] >> (h & 63) & 1) &&
                    (bits_[(h >> 10 & 1023) / 64] >> (h >> 10 & 63) & 1));
  }

 private:
  static uint32_t hash(const Atom& a, uint64_t kind) {
    const uint64_t h = (std::hash<Atom>()(a) + kind) * 0x9e3779b97f4a7c15u;
    return static_cast<uint32_t>(h >> 40);
  }
  void add(uint32_t h) {
    bits_[(h & 1023) / 64] |= uint64_t{1} << (h & 63);
    bits_[(h >> 10 & 1023) / 64] |= uint64_t{1} << (h >> 10 & 63);
  }
  std::array<uint64_t, 16> bits_{};
  bool all_ = false;
};

// Hashes of what the ancestors of a matching element must have; 0 for none.
std::array<uint32_t, 4> requiredAncestors(const Selector& selector, bool quirks);

}  // namespace twb::css
