#pragma once

#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <string_view>

#include "base/unique_fd.h"

namespace twb::storage {

// Keeps a map from strings to strings in a file. The owner holds the map; this
// records its changes, by appending a checksummed record for each. Once most of
// the file is out of date, it is written again from the owner's map.
//
// Records survive a crash of the process as soon as put() returns. A crash of
// the system may lose the last few; what is left is always valid.
class RecordLog {
 public:
  using Put = std::function<void(std::string_view key, std::string_view value)>;
  // Calls put() for all that is in the map.
  using Snapshot = std::function<void(const Put& put)>;
  // A change read from the file; no value means that the key was erased.
  using Apply = std::function<void(std::string_view key, std::optional<std::string_view> value)>;

  // Reads the file, if there is one. Damaged records and what follows them are
  // dropped. Returns null and logs the reason if the file cannot be used.
  static std::unique_ptr<RecordLog> open(std::string path, const Apply& apply, Snapshot snapshot);
  ~RecordLog();
  RecordLog(const RecordLog&) = delete;
  RecordLog& operator=(const RecordLog&) = delete;

  // Call these after changing the map. Without space on the disk the change is
  // not saved.
  // False if the change is not in the file: the disk is full, or the file cannot be written. Then the owner undoes it.
  bool put(std::string_view key, std::string_view value);
  bool erase(std::string_view key);
  // Writes the file again now, so that nothing erased is left in it.
  // False if the file could not be written again; the old one is kept then.
  bool compact();
  // Writes the appended records to the disk now (they are only written, not synced, by put() and erase()).
  void sync();

 private:
  RecordLog(std::string path, Snapshot snapshot) : path_(std::move(path)), snapshot_(std::move(snapshot)) {}
  bool append(const std::string& record);

  const std::string path_;
  const Snapshot snapshot_;
  UniqueFd file_;
  size_t size_ = 0;
  size_t compactedSize_ = 0;
};

}  // namespace twb::storage
