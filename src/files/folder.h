#pragma once

#include <cstdint>
#include <map>
#include <span>
#include <string>
#include <variant>

#include "base/unique_fd.h"

namespace twb::files {

// Where downloads go. Until one is complete, its name ends in ".part". Files that
// were there before stay as they are.
class Folder {
 public:
  explicit Folder(std::string path) : path_(std::move(path)) {}  // empty: there is none
  ~Folder();  // removes what is not complete
  Folder(const Folder&) = delete;
  Folder& operator=(const Folder&) = delete;

  struct Problem {
    std::string text;
  };
  struct File {
    UniqueFd fd;
    std::string name;
  };
  std::variant<File, Problem> create(uint32_t id, const std::string& name);
  // Both return an empty text, or what went wrong. After that the download is gone.
  std::string write(uint32_t id, std::span<const uint8_t> bytes);
  std::string finish(uint32_t id, std::string& name);
  void discard(uint32_t id);
  // Of a complete one; empty if there is none.
  std::string pathOf(uint32_t id) const;

 private:
  std::string path(const std::string& name) const { return path_ + "/" + name; }

  struct Item {
    std::string wanted, name;  // the one that is asked for, and the one it gets
    UniqueFd fd = {};
    bool isDone = false;
  };
  const std::string path_;
  std::map<uint32_t, Item> items_;
};

}  // namespace twb::files
