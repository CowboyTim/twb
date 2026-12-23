#include "html/entities.h"

#include <algorithm>
#include <iterator>
#include <type_traits>

namespace twb::html {
namespace {

#include "html/entities.inc"

std::string_view nameOf(const Entity& e) {
  return std::string_view(kEntityNames, sizeof(kEntityNames) - 1)
      .substr(e.nameOffset, e.nameLength);
}

}  // namespace

EntityMatch matchEntity(std::string_view text) {
  // All names that start with the text read so far. They are in byte order, so
  // the one that equals it comes first.
  const Entity* begin = std::begin(kEntities);
  const Entity* end = std::end(kEntities);
  EntityMatch match;
  for (size_t i = 0;; ++i) {
    if (nameOf(*begin).size() == i) {
      match.entity = begin++;
      match.length = i;
      if (begin == end) return match;
    }
    if (i == text.size()) {
      match.incomplete = true;
      return match;
    }
    const auto range = std::equal_range(
        begin, end, text[i], [i](const auto& a, const auto& b) {
          const auto at = [i](const auto& v) {
            if constexpr (std::is_same_v<std::decay_t<decltype(v)>, char>) {
              return v;
            } else {
              return nameOf(v)[i];
            }
          };
          return at(a) < at(b);
        });
    if (range.first == range.second) return match;
    begin = range.first;
    end = range.second;
  }
}

}  // namespace twb::html
