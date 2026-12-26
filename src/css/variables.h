#pragma once

#include <memory>
#include <span>
#include <string_view>
#include <vector>

#include "css/properties.h"
#include "css/registry.h"

// Custom properties and var().

namespace twb::css {

// Whether the value has var() or env(), so that it can only be parsed once
// those are replaced.
bool containsReferences(Tokens value);

// Copies a value for use at computed value time, with its URLs resolved.
// Returns null if it is invalid in any case.
std::shared_ptr<const RawValue> makeRaw(Prop prop, std::string_view name, Tokens value,
                                        const ParseContext& context);

struct CustomDeclaration;
struct CustomContext;

// The custom properties of an element. Most elements share those of their
// parent; the others only store what is different.
class CustomProperties {
 public:
  using Value = std::shared_ptr<const TokenList>;
  struct Entry {
    Atom name;
    Value value;  // null: explicitly without a value
  };

  // Null if there is no such property.
  const TokenList* find(const Atom& name) const;
  // The same, to share it.
  Value share(const Atom& name) const;

  // What the children of an element with these start from.
  static std::shared_ptr<const CustomProperties> inheritedFrom(const std::shared_ptr<const CustomProperties>& p) {
    return p && p->inheritable_ ? p->inheritable_ : p;
  }

  // `declared` must have unique names.
  static std::shared_ptr<const CustomProperties> extend(
      std::shared_ptr<const CustomProperties> parent, std::vector<Entry> declared);

 private:
  friend std::shared_ptr<const CustomProperties> computeCustomProperties(
      const std::shared_ptr<const CustomProperties>&, std::span<const CustomDeclaration>, const CustomContext&, bool&);
  const Entry* findOwn(const Atom& name) const;

  std::vector<Entry> entries_;  // sorted by the address of the name
  std::shared_ptr<const CustomProperties> parent_;
  // Without those that are not inherited, if there are any.
  std::shared_ptr<const CustomProperties> inheritable_;
  int depth_ = 0;
};

// Replaces var() and env() using `properties`, which may be null. False if the
// result is invalid or too large.
bool substitute(const TokenList& value, const CustomProperties* properties, TokenList& out);

struct CustomDeclaration {
  Atom name;
  std::shared_ptr<const RawValue> value;  // null for one of the keywords
  bool isInherit = false;                 // otherwise `initial`
  std::shared_ptr<const TokenList> computed = nullptr;  // instead of all that

  bool operator==(const CustomDeclaration&) const = default;
};
struct CustomContext {
  const Registry& registry;
  LengthContext lengths;
};
// Computes the custom properties of an element that declares some. Properties may refer to
// each other in any order; cycles make them invalid. `parent` are all those of its parent.
// Sets `usesFont` if the result depends on the font size that is in the context.
std::shared_ptr<const CustomProperties> computeCustomProperties(
    const std::shared_ptr<const CustomProperties>& parent, std::span<const CustomDeclaration> declared,
    const CustomContext& context, bool& usesFont);

}  // namespace twb::css
