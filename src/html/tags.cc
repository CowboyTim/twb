#include "html/tags.h"

#include <array>
#include <unordered_map>

namespace twb::html {
namespace {

const std::array<Atom, static_cast<size_t>(Tag::Count)>& names() {
  static const std::array<Atom, static_cast<size_t>(Tag::Count)> all = {
      Atom(),
#define X(id, name) Atom(name),
      TWB_HTML_TAGS(X)
#undef X
  };
  return all;
}

}  // namespace

Tag tagFromName(const Atom& name) {
  static const auto tags = [] {
    std::unordered_map<Atom, Tag> map;
    for (size_t i = 1; i < names().size(); ++i) map.emplace(names()[i], static_cast<Tag>(i));
    return map;
  }();
  const auto it = tags.find(name);
  return it == tags.end() ? Tag::Other : it->second;
}

const Atom& tagName(Tag tag) { return names()[static_cast<size_t>(tag)]; }

}  // namespace twb::html
