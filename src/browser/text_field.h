#pragma once

#include <algorithm>
#include <string>
#include <string_view>
#include <utility>

#include "ipc/messages.h"

namespace twb::browser {

// A line of text that the user edits. Positions are byte offsets, always
// between characters.
class TextField {
 public:
  static constexpr size_t kMaxSize = 32 * 1024;

  const std::string& text() const { return text_; }
  size_t cursor() const { return cursor_; }
  std::pair<size_t, size_t> selection() const {
    return {std::min(cursor_, anchor_), std::max(cursor_, anchor_)};
  }
  bool hasSelection() const { return cursor_ != anchor_; }
  std::string selectedText() const;

  // Puts the cursor at the end.
  void setText(std::string text);
  void selectAll();
  void selectWord(size_t at);
  // Extends the selection if `select`, and drops it otherwise.
  void moveTo(size_t at, bool select);
  // Replaces the selection. Line breaks and other control characters go.
  void insert(std::string_view text);
  // Handles the keys for moving and deleting. Returns false for any other.
  bool onKey(const ipc::KeyPressed& m);

 private:
  size_t next(size_t at, bool word) const;
  size_t previous(size_t at, bool word) const;
  void erase(size_t from, size_t to);

  std::string text_;
  size_t cursor_ = 0, anchor_ = 0;
};

}  // namespace twb::browser
