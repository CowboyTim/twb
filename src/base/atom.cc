#include "base/atom.h"

#include <mutex>
#include <unordered_map>
#include <unordered_set>

namespace twb {
namespace {
struct Hash {
  using is_transparent = void;
  size_t operator()(std::string_view s) const { return std::hash<std::string_view>()(s); }
};
}  // namespace

const std::string* Atom::intern(std::string_view s) {
  // What this thread has used already needs no lock.
  static thread_local std::unordered_map<std::string_view, const std::string*> known;
  if (const auto it = known.find(s); it != known.end()) return it->second;
  // Element addresses in an unordered_set stay valid as it grows.
  static std::mutex mutex;
  static auto* table = new std::unordered_set<std::string, Hash, std::equal_to<>>();
  const std::string* text = nullptr;
  {
    const std::lock_guard lock(mutex);
    const auto it = table->find(s);
    text = it != table->end() ? &*it : &*table->emplace(s).first;
  }
  known.emplace(*text, text);
  return text;
}

}  // namespace twb
