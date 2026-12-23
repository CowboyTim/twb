#pragma once

#include <memory>
#include <span>
#include <string_view>
#include <vector>

#include "css/properties.h"

// Custom properties and var().

namespace twb::css {

// Whether the value has var() or env(), so that it can only be parsed once
// those are replaced.
bool containsReferences(Tokens value);

// Copies a value for use at computed value time, with its URLs resolved.
// Returns null if it is invalid in any case.
std::shared_ptr<const RawValue> makeRaw(Prop prop, std::string_view name, Tokens value,
                                        const ParseContext& context);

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

  // `declared` must have unique names.
  static std::shared_ptr<const CustomProperties> extend(
      std::shared_ptr<const CustomProperties> parent, std::vector<Entry> declared);

 private:
  const Entry* findOwn(const Atom& name) const;

  std::vector<Entry> entries_;  // sorted by the address of the name
  std::shared_ptr<const CustomProperties> parent_;
  int depth_ = 0;
};

// Replaces var() and env() using `properties`, which may be null. False if the
// result is invalid or too large.
bool substitute(const TokenList& value, const CustomProperties* properties, TokenList& out);

struct CustomDeclaration {
  Atom name;
  const RawValue* value;  // null to remove the property
};
// Computes the custom properties of an element that declares some. Properties
// may refer to each other in any order; cycles make them invalid.
std::shared_ptr<const CustomProperties> computeCustomProperties(
    std::shared_ptr<const CustomProperties> parent, std::span<const CustomDeclaration> declared);

}  // namespace twb::css
