#pragma once

#include <compare>
#include <map>
#include <optional>
#include <set>
#include <string>
#include <unordered_set>

#include "bindings/wrapper.h"
#include "dom/dom.h"

// The Sanitizer API: HTML from others, without what could run.
namespace twb::bindings {

struct SanitizerConfig {
  struct Name {
    std::string uri, name;  // no URI: no namespace
    auto operator<=>(const Name&) const = default;
  };
  using Names = std::set<Name>;
  // Which attributes an element may have, besides what holds for all.
  struct Rule {
    std::optional<Names> attributes, removeAttributes;
    bool operator==(const Rule&) const = default;
  };

  // One of each pair is there. The first lists what stays, the second what goes.
  std::optional<std::map<Name, Rule>> elements;
  std::optional<Names> removeElements;
  std::optional<Names> attributes, removeAttributes;
  std::optional<std::set<std::string>> instructions, removeInstructions;
  std::optional<Names> replaceElements;  // by what is in them
  bool comments = false, javascriptUrls = false;
  std::optional<bool> dataAttributes;  // only together with `attributes`

  // Each returns whether it has changed anything.
  bool allowElement(const Name& name, Rule rule);
  bool removeElement(const Name& name);
  bool replaceElement(const Name& name);
  bool allowAttribute(const Name& name);
  bool removeAttribute(const Name& name);
  bool allowInstruction(const std::string& target);
  bool removeInstruction(const std::string& target);
  bool setDataAttributes(bool isAllowed);
  // Takes out all that can run code, or lead elsewhere without being asked.
  // `handlers` are the attributes that hold code, such as "onclick".
  bool removeUnsafe(const std::unordered_set<std::string>& handlers);
};
// The one that the standard has: common elements and attributes, all harmless.
const SanitizerConfig& defaultSanitizer();

class Sanitizer final : public Wrapper {
 public:
  using Wrapper::Wrapper;
  SanitizerConfig config;
};

// Leaves in the tree below `root` only what the configuration allows.
void sanitize(dom::Node& root, const SanitizerConfig& config);

}  // namespace twb::bindings
