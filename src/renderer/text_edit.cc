#include "renderer/text_edit.h"

#include <algorithm>
#include <tuple>

#include "base/strings.h"
#include "dom/forms.h"

namespace twb::renderer {
namespace {

bool isContinuation(char c) { return (static_cast<uint8_t>(c) & 0xC0) == 0x80; }
bool isWordCharacter(char c) { return isAsciiAlnum(c) || c == '_' || static_cast<uint8_t>(c) >= 0x80; }

// What can be typed or pasted into the control, out of any text.
std::string cleaned(const dom::Element& control, std::string_view text) {
  const bool hasLines = control.isHtml("textarea");
  std::string out;
  for (size_t i = 0; i < text.size(); ++i) {
    const char c = text[i];
    if (c == '\r' || c == '\n') {
      if (c == '\r' && i + 1 < text.size() && text[i + 1] == '\n') ++i;
      if (hasLines) out += '\n';
    } else if (c == '\t' || (static_cast<uint8_t>(c) >= 0x20 && c != 0x7F)) {
      out += c;
    }
  }
  return out;
}

}  // namespace

std::pair<size_t, size_t> wordAround(std::string_view text, size_t at) {
  size_t from = at, to = at;
  while (from > 0 && isWordCharacter(text[from - 1])) --from;
  while (to < text.size() && isWordCharacter(text[to])) ++to;
  return {from, to};
}

size_t nextPlace(std::string_view text, size_t at, bool word) {
  const auto step = [&] {
    ++at;
    while (at < text.size() && isContinuation(text[at])) ++at;
  };
  if (!word) {
    if (at < text.size()) step();
    return at;
  }
  while (at < text.size() && isWordCharacter(text[at])) step();
  while (at < text.size() && !isWordCharacter(text[at])) step();
  return at;
}

size_t previousPlace(std::string_view text, size_t at, bool word) {
  const auto step = [&] {
    --at;
    while (at > 0 && isContinuation(text[at])) --at;
  };
  if (!word) {
    if (at > 0) step();
    return at;
  }
  while (at > 0 && !isWordCharacter(text[at - 1])) step();
  while (at > 0 && isWordCharacter(text[at - 1])) step();
  return at;
}

TextEdit::TextEdit(dom::Element& control) : control_(control), text_(dom::textOf(control)) {
  if (const dom::ControlState* s = control.controlState()) {
    // A script may have changed the text since.
    const size_t from = aligned(s->selectionStart), to = std::max(from, aligned(s->selectionEnd));
    cursor_ = s->isBackward ? from : to;
    anchor_ = s->isBackward ? to : from;
  }
}

std::pair<size_t, size_t> TextEdit::selection() const { return {std::min(cursor_, anchor_), std::max(cursor_, anchor_)}; }

std::string TextEdit::copiedText() const {
  if (dom::isInput(control_, dom::InputType::Password)) return {};
  const auto [from, to] = selection();
  return text_.substr(from, to - from);
}

size_t TextEdit::aligned(size_t at) const {
  at = std::min(at, text_.size());
  while (at > 0 && at < text_.size() && isContinuation(text_[at])) --at;
  return at;
}

void TextEdit::store() {
  dom::ControlState& s = control_.control();
  std::tie(s.selectionStart, s.selectionEnd) = selection();
  s.isBackward = cursor_ < anchor_;
}

void TextEdit::moveTo(size_t at, bool select) {
  control_.control().isTyping = false;
  cursor_ = aligned(at);
  if (!select) anchor_ = cursor_;
  store();
}

void TextEdit::selectAll() {
  anchor_ = 0;
  cursor_ = text_.size();
  store();
}

void TextEdit::selectWord(size_t at) {
  // Where the words of a password are is nobody's business.
  if (dom::isInput(control_, dom::InputType::Password)) return selectAll();
  std::tie(anchor_, cursor_) = wordAround(text_, aligned(at));
  store();
}

void TextEdit::selectLine(size_t at) {
  at = aligned(at);
  const size_t before = at == 0 ? std::string::npos : text_.rfind('\n', at - 1);
  anchor_ = before == std::string::npos ? 0 : before + 1;
  cursor_ = std::min(text_.find('\n', at), text_.size());
  store();
}

size_t TextEdit::next(size_t at, bool word) const {
  return word && dom::isInput(control_, dom::InputType::Password) ? text_.size() : nextPlace(text_, at, word);
}
size_t TextEdit::previous(size_t at, bool word) const {
  return word && dom::isInput(control_, dom::InputType::Password) ? 0 : previousPlace(text_, at, word);
}

// Before the text changes.
void TextEdit::remember(bool isTyping) {
  constexpr size_t kMaxSteps = 200, kMaxBytes = 4 << 20;
  dom::ControlState& s = control_.control();
  if (std::hash<std::string>()(text_) != s.textAfter) {
    // A script has written something else since.
    s.past.clear();
    s.isTyping = false;
  }
  s.future.clear();
  if (!std::exchange(s.isTyping, isTyping) || !isTyping || s.past.empty()) {
    const auto [from, to] = selection();
    s.past.push_back({text_, from, to});
  }
  while (s.past.size() > std::max<size_t>(1, std::min(kMaxSteps, kMaxBytes / (text_.size() + 1)))) s.past.erase(s.past.begin());
}

bool TextEdit::travel(bool isBack) {
  dom::ControlState& s = control_.control();
  auto &source = isBack ? s.past : s.future, &other = isBack ? s.future : s.past;
  if (source.empty() || std::hash<std::string>()(text_) != s.textAfter) return false;
  const auto [from, to] = selection();
  other.push_back({text_, from, to});
  const dom::ControlState::Past next = std::move(source.back());
  source.pop_back();
  s.isTyping = false;
  text_ = next.text;
  dom::setTypedText(control_, text_);
  s.textAfter = std::hash<std::string>()(text_);
  anchor_ = aligned(next.from);
  cursor_ = aligned(next.to);
  store();
  return true;
}

bool TextEdit::replace(size_t from, size_t to, std::string_view text, bool isTyping) {
  const bool isChanged = std::string_view(text_).substr(from, to - from) != text;
  if (isChanged) {
    remember(isTyping);
    text_.replace(from, to - from, text);
    dom::setTypedText(control_, text_);
    control_.control().textAfter = std::hash<std::string>()(text_);
  }
  cursor_ = anchor_ = from + text.size();
  store();
  return isChanged;
}

bool TextEdit::insert(std::string_view text) {
  const auto [from, to] = selection();
  std::string clean = cleaned(control_, text);
  if (clean.empty() && !text.empty()) return false;
  if (const auto most = dom::lengthAttribute(control_, "maxlength")) {
    const size_t kept = utf16Length(text_) - utf16Length(std::string_view(text_).substr(from, to - from));
    const size_t room = *most > kept ? *most - kept : 0;
    size_t used = 0, end = 0;
    while (end < clean.size()) {
      size_t after = end + 1;
      while (after < clean.size() && isContinuation(clean[after])) ++after;
      used += utf16Length(std::string_view(clean).substr(end, after - end));
      if (used > room) break;
      end = after;
    }
    // Typing into a full field does nothing, rather than delete.
    if (end == 0 && !clean.empty()) return false;
    clean.resize(end);
  }
  constexpr size_t kOneKey = 4;
  return replace(from, to, clean, from == to && clean.size() <= kOneKey && clean != "\n");
}

bool TextEdit::erase(bool forwards, bool word) {
  auto [from, to] = selection();
  if (from == to) (forwards ? to : from) = forwards ? next(cursor_, word) : previous(cursor_, word);
  return replace(from, to, "");
}

}  // namespace twb::renderer
