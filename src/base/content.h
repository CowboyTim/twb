#pragma once

#include <cstdint>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "base/unique_fd.h"

namespace twb {

// Bytes that never change: some in memory, others in files that somebody has opened. Copies share
// both, so that even large files cost nothing until they are read. May be used by several threads.
class Content {
 public:
  // An open file. What is in it counts only for as long as nobody changes it.
  struct File {
    UniqueFd fd;
    uint64_t size = 0;
    int64_t modified = 0, modifiedNs = 0;  // since 1970
    // Returns null if this is no regular file.
    static std::shared_ptr<const File> of(UniqueFd fd);
    bool isUnchanged() const;
  };
  struct Part {
    std::shared_ptr<const std::string> bytes;  // or else the file
    std::shared_ptr<const File> file;
    uint64_t from = 0, size = 0;
  };

  Content() = default;
  Content(std::string bytes) : Content(std::make_shared<const std::string>(std::move(bytes))) {}
  Content(std::shared_ptr<const std::string> bytes);
  explicit Content(std::shared_ptr<const File> file);

  uint64_t size() const { return size_; }
  bool empty() const { return size_ == 0; }
  const std::vector<Part>& parts() const { return parts_; }
  uint64_t sizeInMemory() const;

  // As much of it as there is.
  Content slice(uint64_t from, uint64_t size) const;
  void append(const Content& more);

  // Fills `out` with what begins there, as far as there is so much. Returns nothing if a file
  // cannot be read any more, or is not what it was.
  std::optional<size_t> read(uint64_t from, std::span<char> out) const;
  // All of it. Null if that cannot be read, or is more than `limit`.
  std::shared_ptr<const std::string> all(uint64_t limit) const;

 private:
  void add(Part p);
  std::vector<Part> parts_;  // none is empty
  uint64_t size_ = 0;
};

}  // namespace twb
