#include "ipc/shared_blob.h"

#include <fcntl.h>
#include <sys/mman.h>
#include <unistd.h>

#include <cerrno>
#include <cstring>
#include <utility>

#include "base/log.h"

namespace twb::ipc {
namespace {
constexpr int kSeals = F_SEAL_WRITE | F_SEAL_GROW | F_SEAL_SHRINK | F_SEAL_SEAL;
}

BlobMapping::BlobMapping(BlobMapping&& o) noexcept
    : data_(std::exchange(o.data_, nullptr)), size_(std::exchange(o.size_, 0)) {}

BlobMapping::~BlobMapping() {
  if (data_) ::munmap(const_cast<uint8_t*>(data_), size_);
}

SharedBlob SharedBlob::create(std::span<const uint8_t> data) {
  SharedBlob blob;
  blob.size = data.size();
  blob.fd.reset(::memfd_create("twb", MFD_CLOEXEC | MFD_ALLOW_SEALING));
  TWB_CHECK(blob.fd) << std::strerror(errno);
  while (!data.empty()) {
    const ssize_t n = ::write(blob.fd.get(), data.data(), data.size());
    TWB_CHECK(n > 0 || errno == EINTR) << std::strerror(errno);
    if (n > 0) data = data.subspan(static_cast<size_t>(n));
  }
  TWB_CHECK(::fcntl(blob.fd.get(), F_ADD_SEALS, kSeals) == 0) << std::strerror(errno);
  return blob;
}

std::optional<BlobMapping> SharedBlob::map(size_t maxSize) const {
  // Fails for anything but a memfd.
  const int seals = ::fcntl(fd.get(), F_GET_SEALS);
  if (seals < 0 || (seals & kSeals) != kSeals) return std::nullopt;
  if (size > maxSize || ::lseek(fd.get(), 0, SEEK_END) != static_cast<off_t>(size)) {
    return std::nullopt;
  }
  if (size == 0) return BlobMapping(nullptr, 0);
  void* p = ::mmap(nullptr, size, PROT_READ, MAP_SHARED, fd.get(), 0);
  if (p == MAP_FAILED) return std::nullopt;
  return BlobMapping(static_cast<const uint8_t*>(p), size);
}

}  // namespace twb::ipc
