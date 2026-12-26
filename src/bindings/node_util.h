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

// Whether the node may go before `child`, or in its place. Returns false after an exception.
bool checkInsertion(Context& c, const dom::Node& parent, const dom::Node& node, const dom::Node* child, bool replaces);
// As insertBefore() for scripts. Returns null after an exception.
dom::Node* insert(Context& c, dom::Node& parent, dom::Node& node, dom::Node* before);

Collection* byTagName(Context& c, dom::Node& root, const std::string& name);
Collection* byTagNameNs(Context& c, dom::Node& root, const std::optional<std::string>& uri, const std::string& name);
Collection* byClassName(Context& c, dom::Node& root, const std::string& names);
// The nodes that this HTML (or XML, in such documents) stands for within that element.
// Null after an exception.
dom::DocumentFragment* parsedIn(Context& c, dom::Element& around, const std::string& text);
std::string textOf(const dom::Node& n, bool includesSelf);
// As code in the tree of `root` may see them.
dom::Element* elementFromPoint(Context& c, dom::Node& root, double x, double y);
js::Value elementsFromPoint(Context& c, dom::Node& root, double x, double y);

std::vector<std::string> splitSpaces(std::string_view s);

}  // namespace twb::bindings
