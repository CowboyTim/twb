#pragma once

#include <optional>
#include <string>
#include <utility>
#include <vector>

#include "ipc/shared_blob.h"

namespace twb::ipc {

// Text as raw UTF-16, which need not be valid, or any other bytes.
struct Bytes {
  std::string small;
  std::vector<SharedBlob> large = {};  // one, instead of `small`, if it is too long for a message
  template <typename V> void visit(V& v) { v(small, large); }

  static constexpr size_t kMaxSmall = 8 * 1024;
  static Bytes of(std::string bytes) {
    if (bytes.size() <= kMaxSmall) return {std::move(bytes), {}};
    Bytes b;
    b.large.push_back(SharedBlob::create({reinterpret_cast<const uint8_t*>(bytes.data()), bytes.size()}));
    return b;
  }
  // Nothing if it is longer than that, or invalid.
  std::optional<std::string> take(size_t maxSize) const {
    if (large.empty()) return small.size() <= maxSize ? std::optional(small) : std::nullopt;
    const auto map = large.size() == 1 ? large[0].map(maxSize) : std::nullopt;
    if (!map) return std::nullopt;
    return std::string(reinterpret_cast<const char*>(map->bytes().data()), map->bytes().size());
  }
};

// Whether the bytes are valid and not longer than `maxSize`. Nothing is copied, and the bytes stay where they are.
inline bool fits(const Bytes& b, size_t maxSize) {
  if (b.large.empty()) return b.small.size() <= maxSize;
  return b.large.size() == 1 && b.large[0].map(maxSize).has_value();
}

}  // namespace twb::ipc
