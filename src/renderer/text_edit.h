#pragma once

#include <cstddef>
#include <string>
#include <string_view>
#include <utility>

#include "dom/dom.h"

namespace twb::renderer {

// The next or previous character or word in UTF-8.
size_t nextPlace(std::string_view text, size_t at, bool word);
size_t previousPlace(std::string_view text, size_t at, bool word);
std::pair<size_t, size_t> wordAround(std::string_view text, size_t at);

// Changes the text of an <input> or <textarea> as the user asks for. Everything
// is kept in the control itself, where scripts see and change it too. Positions
// are byte offsets into dom::textOf(), always between characters.
class TextEdit {
 public:
  explicit TextEdit(dom::Element& control);

  const std::string& text() const { return text_; }
  size_t cursor() const { return cursor_; }
  std::pair<size_t, size_t> selection() const;
  bool hasSelection() const { return cursor_ != anchor_; }
  // Empty for a password, which must not be copied.
  std::string copiedText() const;

  // Extends the selection if `select`, and drops it otherwise.
  void moveTo(size_t at, bool select);
  void selectAll();
  void selectWord(size_t at);
  void selectLine(size_t at);  // up to the next line break
  size_t next(size_t at, bool word) const;
  size_t previous(size_t at, bool word) const;

  // These return whether the text is different now.
  // Replaces the selection, as far as `maxlength` leaves room.
  bool insert(std::string_view text);
  // Deletes the selection, or else what is before or after the cursor.
  bool erase(bool forwards, bool word);
  bool undo() { return travel(true); }
  bool redo() { return travel(false); }

 private:
  size_t aligned(size_t at) const;
  void remember(bool isTyping);
  bool travel(bool isBack);
  bool replace(size_t from, size_t to, std::string_view text, bool isTyping = false);
  void store();

  dom::Element& control_;
  std::string text_;
  size_t cursor_ = 0, anchor_ = 0;
};

}  // namespace twb::renderer
