#include "browser/text_field.h"

#include <algorithm>

#include "base/strings.h"

namespace twb::browser {
namespace {

bool isContinuation(char c) { return (static_cast<uint8_t>(c) & 0xC0) == 0x80; }
bool isWordCharacter(char c) { return isAsciiAlnum(c) || c == '_' || static_cast<uint8_t>(c) >= 0x80; }

}  // namespace

std::string TextField::selectedText() const {
  const auto [from, to] = selection();
  return text_.substr(from, to - from);
}

void TextField::setText(std::string text) {
  text_ = cleanText(text, kMaxSize);
  cursor_ = anchor_ = text_.size();
}

void TextField::selectAll() {
  anchor_ = 0;
  cursor_ = text_.size();
}

size_t TextField::next(size_t at, bool word) const {
  const auto step = [&] {
    ++at;
    while (at < text_.size() && isContinuation(text_[at])) ++at;
  };
  if (!word) {
    if (at < text_.size()) step();
    return at;
  }
  while (at < text_.size() && isWordCharacter(text_[at])) step();
  while (at < text_.size() && !isWordCharacter(text_[at])) step();
  return at;
}

size_t TextField::previous(size_t at, bool word) const {
  const auto step = [&] {
    --at;
    while (at > 0 && isContinuation(text_[at])) --at;
  };
  if (!word) {
    if (at > 0) step();
    return at;
  }
  while (at > 0 && !isWordCharacter(text_[at - 1])) step();
  while (at > 0 && isWordCharacter(text_[at - 1])) step();
  return at;
}

void TextField::selectWord(size_t at) {
  at = std::min(at, text_.size());
  anchor_ = cursor_ = at;
  while (anchor_ > 0 && isWordCharacter(text_[anchor_ - 1])) --anchor_;
  while (cursor_ < text_.size() && isWordCharacter(text_[cursor_])) ++cursor_;
}

void TextField::moveTo(size_t at, bool select) {
  at = std::min(at, text_.size());
  while (at > 0 && at < text_.size() && isContinuation(text_[at])) --at;
  cursor_ = at;
  if (!select) anchor_ = at;
}

void TextField::erase(size_t from, size_t to) {
  text_.erase(from, to - from);
  cursor_ = anchor_ = from;
}

void TextField::insert(std::string_view text) {
  const auto [from, to] = selection();
  erase(from, to);
  // Text copied from elsewhere often ends with a line break.
  while (!text.empty() && static_cast<uint8_t>(text.back()) < 0x20) text.remove_suffix(1);
  const std::string clean = cleanText(text, kMaxSize - text_.size());
  text_.insert(cursor_, clean);
  cursor_ = anchor_ = cursor_ + clean.size();
}

bool TextField::onKey(const ipc::KeyPressed& m) {
  if (m.alt) return false;
  const auto [from, to] = selection();
  switch (m.key) {
    case ipc::Key::Left:
      if (hasSelection() && !m.shift && !m.ctrl) return moveTo(from, false), true;
      return moveTo(previous(cursor_, m.ctrl), m.shift), true;
    case ipc::Key::Right:
      if (hasSelection() && !m.shift && !m.ctrl) return moveTo(to, false), true;
      return moveTo(next(cursor_, m.ctrl), m.shift), true;
    case ipc::Key::Home: return moveTo(0, m.shift), true;
    case ipc::Key::End: return moveTo(text_.size(), m.shift), true;
    case ipc::Key::Backspace:
      return hasSelection() ? erase(from, to) : erase(previous(cursor_, m.ctrl), cursor_), true;
    case ipc::Key::Delete:
      return hasSelection() ? erase(from, to) : erase(cursor_, next(cursor_, m.ctrl)), true;
    default: return false;
  }
}

}  // namespace twb::browser
