#pragma once

#include <cstdint>
#include <string>
#include <vector>

#include "storage/json.h"

namespace twb::browser {

struct Bookmark {
  uint32_t id = 0;
  std::string title;
  std::string url;  // empty for folders
  std::vector<Bookmark> children;
  bool isFolder() const { return url.empty(); }
};

// The user's bookmarks, in a file that is easy to read and copy.
class Bookmarks {
 public:
  // Kept in this file, or only in memory if the path is empty.
  explicit Bookmarks(std::string path);

  const std::vector<Bookmark>& items() const { return root_.children; }
  const Bookmark* find(uint32_t id) const;
  const Bookmark* findUrl(const std::string& url) const;

  // These add at the end, and return the new id.
  uint32_t add(const std::string& title, const std::string& url);
  uint32_t addFolder(const std::string& title);
  void remove(uint32_t id);
  void rename(uint32_t id, const std::string& title);

  // Up and Down swap it with its neighbour, In puts it at the end of the folder
  // before it, and Out after the folder that it is in. No effect if there is no
  // such place.
  enum class Move { Up, Down, In, Out };
  void move(uint32_t id, Move how);

 private:
  struct Place {
    Bookmark* parent = nullptr;
    size_t index = 0;
    Bookmark& item() const { return parent->children[index]; }
  };
  Place locate(uint32_t id, Bookmark& in);
  bool load(const storage::Json::Array& items, Bookmark& into, int depth);
  void save() const;

  const std::string path_;
  Bookmark root_;
  uint32_t nextId_ = 1;
};

}  // namespace twb::browser
