#pragma once

#include <cstdint>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <unordered_map>

#include "ipc/shared_blob.h"
#include "storage/record_log.h"

namespace twb::browser {

// What the pages of one origin keep: one localStorage, or the sessionStorage of
// one tab. Keys and values are UTF-16 as bytes, which this does not look into.
class StorageArea {
 public:
  // With a path it is kept in that file, which appears with the first change.
  explicit StorageArea(std::string path);

  const std::map<std::string, std::string>& items() const { return items_; }
  // All of it, encoded for ipc::StorageContents.
  ipc::SharedBlob contents() const;
  // Of the last change. Starts again if the area does, for which everybody has
  // to have let go of it.
  uint64_t version() const { return version_; }
  uint64_t nextVersion() { return ++version_; }

  const std::string* find(const std::string& key) const;
  // Returns false if there is no space left.
  bool set(const std::string& key, std::string value);
  void remove(const std::string& key);
  void clear();

 private:
  void openLog();

  const std::string path_;
  std::map<std::string, std::string> items_;
  size_t size_ = 0;  // bytes in there
  uint64_t version_ = 0;
  std::unique_ptr<storage::RecordLog> log_;
  bool hasFailed_ = false;  // to open the file; do not try each time
};

// The localStorage of all origins: a file for each in this directory, read when
// a page first asks for it. Without a directory it is all in memory.
class SiteStorage {
 public:
  explicit SiteStorage(std::string directory) : directory_(std::move(directory)) {}

  // The same object for as long as anyone holds it.
  std::shared_ptr<StorageArea> area(const std::string& origin);
  // Deletes everything. The areas in use are empty after this.
  void clear();

  // Empty if there cannot be such a file.
  static std::string fileNameFor(const std::string& origin);

 private:
  const std::string directory_;
  std::unordered_map<std::string, std::weak_ptr<StorageArea>> open_;
  std::unordered_map<std::string, std::shared_ptr<StorageArea>> inMemory_;
};

}  // namespace twb::browser
