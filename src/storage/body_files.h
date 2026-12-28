#pragma once

#include <cstdint>
#include <map>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_set>
#include <vector>

namespace twb::storage {

// The files that hold the bodies of entries, beside a record log, named "<base>.<32 random hex digits>". A body is
// written to a new name and synced by rename, so a crash leaves either nothing or all of it. Without a directory or
// without a base the bodies are kept in memory. Nothing outside the names of this base is ever touched.
class BodyFiles {
 public:
  BodyFiles(std::string directory, std::string base);
  bool inMemory() const { return directory_.empty() || base_.empty(); }

  // Writes a body and returns its name, or "" if it cannot be written, as on a full disk. Only writing creates the
  // directory: asking for something leaves no trace.
  std::string write(std::string_view body);
  // The body of a name, or nothing if it is missing or not a name of this base.
  std::optional<std::string> read(const std::string& name) const;
  // The size of a body, if it is there.
  std::optional<uint64_t> size(const std::string& name) const;
  // Removes one body. Nothing happens for another name.
  void remove(const std::string& name);
  // Removes the bodies of this base that are not in `named`. Lists the directory, so the owner calls it once.
  void sweep(const std::unordered_set<std::string>& named);
  // Removes all bodies of this base.
  void clear();

 private:
  bool isOwn(const std::string& name) const;
  std::string pathOf(const std::string& name) const { return directory_ + "/" + name; }

  const std::string directory_, base_;
  std::map<std::string, std::string> memory_;  // in memory only
};

}  // namespace twb::storage
