#pragma once

#include <memory>
#include <optional>
#include <string>
#include <string_view>

#include "bindings/objects.h"
#include "css/selector.h"

namespace twb::bindings {

bool isValidName(std::string_view s);
struct QualifiedName {
  std::string uri, prefix, local;
};
// Returns false after an exception.
bool splitName(Context& c, const std::optional<std::string>& uri, const std::string& name, QualifiedName& out);

// As insertBefore() for scripts. Returns null after an exception.
dom::Node* insert(Context& c, dom::Node& parent, dom::Node& node, dom::Node* before);

Collection* byTagName(Context& c, dom::Node& root, const std::string& name);
Collection* byTagNameNs(Context& c, dom::Node& root, const std::optional<std::string>& uri, const std::string& name);
Collection* byClassName(Context& c, dom::Node& root, const std::string& names);
std::vector<std::string> splitSpaces(std::string_view s);

}  // namespace twb::bindings
