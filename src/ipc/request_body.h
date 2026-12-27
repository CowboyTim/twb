#pragma once

#include <cstddef>
#include <cstdint>
#include <optional>
#include <vector>

#include "base/content.h"
#include "base/unique_fd.h"
#include "ipc/shared_blob.h"

namespace twb::ipc {

// Of what a request may hold in memory. Files have no limit.
inline constexpr size_t kMaxRequestBody = 64u << 20;

// What a request sends. Files stay open files, which are read while they are sent.
struct RequestBody {
  struct Piece {
    uint32_t file = 0;  // 0 for the bytes, or one more than the index of the file
    uint64_t from = 0, size = 0;
    template <typename V> void visit(V& v) { v(file, from, size); }
  };
  std::vector<SharedBlob> bytes;  // at most one
  std::vector<UniqueFd> files;
  std::vector<Piece> pieces;
  template <typename V> void visit(V& v) { v(bytes, files, pieces); }

  // Nothing if it is too much, or cannot be read.
  static std::optional<RequestBody> of(const Content& content);
  // Checks all of it, as it may come from anyone.
  std::optional<Content> take();
};

}  // namespace twb::ipc
