#include "base/atom.h"

#include <unordered_set>

namespace twb {
namespace {
struct Hash {
  using is_transparent = void;
  size_t operator()(std::string_view s) const { return std::hash<std::string_view>()(s); }
};
}  // namespace

const std::string* Atom::intern(std::string_view s) {
  // Element addresses in an unordered_set stay valid as it grows.
  static auto* table = new std::unordered_set<std::string, Hash, std::equal_to<>>();
  if (const auto it = table->find(s); it != table->end()) return &*it;
  return &*table->emplace(s).first;
}

}  // namespace twb
