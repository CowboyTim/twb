#pragma once

#include <cstdint>
#include <optional>
#include <span>

#include "base/unique_fd.h"

namespace twb::ipc {

// A read-only view of a received SharedBlob.
class BlobMapping {
 public:
  BlobMapping(const uint8_t* data, size_t size) : data_(data), size_(size) {}
  BlobMapping(BlobMapping&& o) noexcept;
  BlobMapping& operator=(BlobMapping&&) = delete;
  ~BlobMapping();
  std::span<const uint8_t> bytes() const { return {data_, size_}; }

 private:
  const uint8_t* data_;
  size_t size_;
};

// Immutable bytes in shared memory, for data too large for a message.
//
// The memory is sealed, which map() verifies. The sender therefore cannot
// change it while the receiver is validating, nor shrink it to cause a fault.
struct SharedBlob {
  UniqueFd fd;
  uint64_t size = 0;

  static SharedBlob create(std::span<const uint8_t> data);
  // Returns nullopt if the blob is not sealed, has another size than it says,
  // or is larger than maxSize.
  std::optional<BlobMapping> map(size_t maxSize) const;

  template <typename V>
  void visit(V& v) {
    v(fd, size);
  }
};

}  // namespace twb::ipc
