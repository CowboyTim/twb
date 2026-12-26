// Text that is not in a control but can be edited: `contenteditable` and `designMode`.
// What the commands do with it is in bindings/editor.h.

#include <algorithm>
#include <array>
#include <cmath>

#include "bindings/form_util.h"
#include "bindings/objects.h"
#include "css/terms.h"
#include "dom/editing.h"
#include "dom/forms.h"
#include "renderer/page.h"
#include "renderer/text_edit.h"

namespace twb::renderer {

using bindings::TextUnit;
using dom::Element;
using dom::Position;
using ipc::Key;

namespace {

dom::Node* childAt(const Position& p) {
  dom::Node* n = p.node->characterData() ? nullptr : p.node->firstChild();
  for (uint32_t i = 0; n && i < p.offset; ++i) n = n->nextSibling();
  return n;
}

}  // namespace

// The part of the page that the user is editing, if there is one.
Element* Page::editedHost() {
  // Without scripts nobody would get to know what was changed.
  if (!context_) return nullptr;
  const dom::Selection& s = document_.selection();
  Element* const host = s.range() ? dom::editingHostOf(s.shownFocus().node) : nullptr;
  if (!host) return nullptr;
  Element* const e = focused();
  if (!e) return document_.isInDesignMode ? host : nullptr;
  if (dom::isTextControl(*e) || childOf(e)) return nullptr;
  return dom::containsWithShadows(*e, *host) || dom::containsWithShadows(*host, *e) ? host : nullptr;
}

// Text or a line break that is shown, right where the position is.
std::optional<layout::Layout::Spot> Page::spotOf(const Position& p) {
  if (!layout_ || !p.node) return std::nullopt;
  if (const dom::Text* t = dom::asText(p.node)) return layout_->shows(*t) ? std::optional(layout::Layout::Spot{t, dom::byteOffset(p)}) : std::nullopt;
  if (p.node->characterData()) return std::nullopt;
  dom::Node* const next = childAt(p);
  if (next && next->characterData() == nullptr && layout_->shows(*next)) return layout::Layout::Spot{next, 0};
  dom::Node* const previous = next ? next->previousSibling() : p.node->lastChild();
  const dom::Node *before = nullptr, *after = nullptr;
  if (previous && !(dom::asElement(previous) && dom::asElement(previous)->isHtml("br"))) {
    for (const dom::Node* n = previous; n; n = n->next(previous)) {
      if (layout_->shows(*n)) before = n;
    }
  }
  for (const dom::Node* n = next; n && !after; n = n->next(p.node)) {
    if (layout_->shows(*n)) after = n;
  }
  if (before && after && layout_->blockAround(*before) != layout_->blockAround(*after)) before = nullptr;
  // One that ends with a line break is empty after it.
  if (before && dom::asText(before)) return layout::Layout::Spot{before, static_cast<const dom::Text*>(before)->data.size()};
  if (after) return layout::Layout::Spot{after, 0};
  return before ? std::optional(layout::Layout::Spot{before, 0}) : std::nullopt;
}

// Where the caret is, on the page.
std::optional<gfx::Rect> Page::caretPlace(const Position& p) {
  if (!layout_ || !p.node || !p.node->isConnected()) return std::nullopt;
  const auto onPage = [&](const gfx::Rect& r, bool isFixed) { return isFixed ? r.translated(scrollX_, scrollY_) : r; };
  // Beside a picture or something else that has no text.
  if (!p.node->characterData()) {
    dom::Node* const next = childAt(p);
    dom::Node* const previous = next ? next->previousSibling() : p.node->lastChild();
    for (dom::Node* n : {previous, next}) {
      const Element* const e = dom::asElement(n);
      const auto* const f = e && !e->isHtml("br") && !e->firstChild() ? layout_->find(*e) : nullptr;
      if (!f || f->rect.h <= 0 || f->box->style->display == css::Display::Block) continue;
      return onPage({n == previous ? f->rect.right() : f->rect.x, f->rect.y, 0, f->rect.h}, f->isFixed);
    }
  }
  if (const auto spot = spotOf(p)) {
    if (const auto r = layout_->caretAt(*spot->text, spot->offset)) return onPage(r->rect, r->isFixed);
  }
  // Nothing is there: at the start of what is around it.
  for (const dom::Node* n = p.node; n; n = n->flatParent()) {
    const Element* const e = dom::asElement(n);
    const auto* const f = e ? layout_->find(*e) : nullptr;
    if (!f) continue;
    const layout::Box& b = *f->box;
    return onPage({f->rect.x + b.contentX(), f->rect.y + b.contentY(), 0, b.style->fontSize * 1.2f}, f->isFixed);
  }
  return std::nullopt;
}

void Page::showCaret() {
  Element* const host = editedHost();
  if (!host) return;
  ensureLayout();
  constexpr float kMargin = 4;
  hasScrolled_ = true;
  const auto missing = [](float from, float to, float low, float high) {
    return from < low ? from - low : to > high ? std::min(to - high, from - low) : 0;
  };
  // Each part that scrolls, from the inside.
  std::vector<const Element*> scrollers = layout_->scrollersAround(*host);
  if (std::find(scrollers.begin(), scrollers.end(), host) == scrollers.end()) scrollers.insert(scrollers.begin(), host);
  for (const Element* e : scrollers) {
    const auto r = caretPlace(document_.selection().shownFocus());
    const auto* const f = layout_->find(*e);
    if (!r || !f || !f->box->clipsContents()) continue;
    const layout::Box& b = *f->box;
    const gfx::Rect in{f->rect.x + b.borderWidth.left, f->rect.y + b.borderWidth.top, b.width - b.borderWidth.left - b.borderWidth.right,
                       b.height - b.borderWidth.top - b.borderWidth.bottom};
    const float dx = missing(r->x, r->right(), in.x, in.right()), dy = missing(r->y, r->bottom(), in.y, in.bottom());
    if (dx != 0 || dy != 0) moveContents(const_cast<Element&>(*e), b.scrollX + dx, b.scrollY + dy);
  }
  const auto r = caretPlace(document_.selection().shownFocus());
  const auto* const f = layout_->find(*host);
  if (!r || (f && f->isFixed)) return;
  const css::Viewport v = cssViewport();
  const float dx = missing(r->x, r->right(), scrollX_, scrollX_ + v.width);
  const float dy = missing(r->y - kMargin, r->bottom() + kMargin, scrollY_, scrollY_ + v.height);
  if (dx != 0 || dy != 0) moveTo(scrollX_ + dx, scrollY_ + dy);
}

// What is to be painted of it, on the page.
std::optional<std::pair<gfx::Rect, gfx::Color>> Page::shownCaret() {
  Element* const host = hasFocus() ? editedHost() : nullptr;
  const dom::Selection& s = document_.selection();
  if (!host || s.shownStart() != s.shownEnd()) return std::nullopt;
  const auto r = caretPlace(s.shownFocus());
  if (!r) return std::nullopt;
  std::vector<const Element*> scrollers = layout_->scrollersAround(*host);
  scrollers.push_back(host);
  for (const Element* e : scrollers) {
    const auto* const f = layout_->find(*e);
    if (!f || !f->box->clipsContents()) continue;
    if (r->y + r->h / 2 < f->rect.y || r->y + r->h / 2 > f->rect.bottom() || r->x < f->rect.x || r->x > f->rect.right()) return std::nullopt;
  }
  const dom::Node* n = s.shownFocus().node;
  while (n && (!dom::asElement(n) || !layout_->find(*dom::asElement(n)))) n = n->flatParent();
  if (!n) return std::nullopt;
  const css::ComputedStyle& style = *layout_->find(*dom::asElement(n))->box->style;
  const css::Term& t = css::termsOf(style, css::Prop::CaretColor)[0];
  return std::pair(*r, t.is(css::Term::Kind::Color) ? t.color : style.color);
}

// The first place in it, when it gets the focus some other way than by a click.
void Page::startEditing(Element& host) {
  dom::Selection& s = document_.selection();
  if (s.range() && dom::containsWithShadows(host, *s.shownFocus().node)) return;
  ensureLayout();
  Position at{&host, 0};
  for (dom::Node* n = host.next(&host); n; n = n->next(&host)) {
    if (!layout_ || !layout_->shows(*n)) continue;
    at = n->characterData() ? Position{n, 0} : Position{n->parent(), dom::indexOf(*n)};
    break;
  }
  s.set(at, at);
}

bool Page::onEditableKey(Element& host, const ipc::KeyPressed& m) {
  dom::Selection& s = document_.selection();
  if (m.ctrl && m.key == Key::Character) {
    const auto run = [&](const char* command, const char* inputType) {
      context_->edit(command, "", inputType);
      return true;
    };
    switch (m.character) {
      case 'a':
        hasToldSelecting_ = false;
        if (tellSelecting(host)) s.set({&host, 0}, {&host, dom::lengthOf(host)});
        return true;
      case 'b': return run("bold", "formatBold");
      case 'i': return run("italic", "formatItalic");
      case 'u': return run("underline", "formatUnderline");
      case 'y': return run("redo", "historyRedo");
      case 'z': return m.shift ? run("redo", "historyRedo") : run("undo", "historyUndo");
      case 'c':
      case 'x': context_->copy(m.character == 'x'); return true;
      default: return false;
    }
  }
  if (m.alt) return false;
  const auto isInHost = [&](const Position& p) { return p.node && dom::containsWithShadows(host, *p.node); };
  const auto move = [&](TextUnit unit, bool isForwards) {
    if (unit != TextUnit::Line) cursorX_.reset();
    const bool isRange = s.shownStart() != s.shownEnd();
    Position to = isRange && !m.shift && !m.ctrl && unit == TextUnit::Character ? (isForwards ? s.shownEnd() : s.shownStart())
                                                                               : positionBeside(s.shownFocus(), unit, isForwards);
    // Not out of it; but from its first and last line to its ends.
    if (!isInHost(to) || (unit == TextUnit::DocumentBoundary)) {
      if (unit != TextUnit::Line && unit != TextUnit::DocumentBoundary) return true;
      Position edge{&host, isForwards ? dom::lengthOf(host) : 0};
      if (const auto spot = spotOf(edge)) edge = positionOf(*spot);
      to = edge;
    }
    s.set(m.shift ? s.shownAnchor() : to, to);
    showCaret();
    return true;
  };
  const auto erase = [&](bool isForwards) {
    std::optional<std::pair<Position, Position>> over;
    if (m.ctrl && s.shownStart() == s.shownEnd()) {
      const Position at = s.shownFocus(), to = positionBeside(at, TextUnit::Word, isForwards);
      if (!isInHost(to) || to == at) return true;
      over = isForwards ? std::pair(at, to) : std::pair(to, at);
    }
    context_->edit(isForwards ? "forwarddelete" : "delete", "",
                   m.ctrl ? (isForwards ? "deleteWordForward" : "deleteWordBackward") : (isForwards ? "deleteContentForward" : "deleteContentBackward"), nullptr, over);
    return true;
  };
  switch (m.key) {
    case Key::Left:
    case Key::Right: return move(m.ctrl ? TextUnit::Word : TextUnit::Character, m.key == Key::Right);
    case Key::Up:
    case Key::Down: return move(m.ctrl ? TextUnit::Paragraph : TextUnit::Line, m.key == Key::Down);
    case Key::Home:
    case Key::End: return move(m.ctrl ? TextUnit::DocumentBoundary : TextUnit::LineBoundary, m.key == Key::End);
    case Key::Backspace:
    case Key::Delete: return erase(m.key == Key::Delete);
    case Key::Enter:
      if (!sendKey("keypress", m, "\r") || !editedHost()) return true;
      if (m.shift || dom::isPlainTextHost(host)) {
        context_->edit("insertlinebreak", "", "insertLineBreak");
      } else {
        context_->edit("insertparagraph", "", "insertParagraph");
      }
      return true;
    case Key::Space:
    case Key::Character: return !m.ctrl;  // the text comes by itself
    default: return false;
  }
}

// ---- For scripts ----

// A script does what the user could do in a control.
bool Page::editControl(Element& control, const std::string& command, const std::string& value) {
  TextEdit text(control);
  if (command == "selectall") {
    text.selectAll();
    if (context_) context_->controlSelected(control);
    needsPaint_ = true;
    scheduleFrame();
    return true;
  }
  if (command == "copy" || command == "cut") {
    if (!mayUseClipboard()) return false;
    return copyFrom(control, command == "cut");
  }
  if (!dom::isEditable(control)) return false;
  const char* const kind = command == "inserttext" ? "insertText" : command == "delete" ? "deleteContentBackward" : command == "forwarddelete" ? "deleteContentForward"
                           : command == "undo" ? "historyUndo" : command == "redo" ? "historyRedo" : nullptr;
  if (!kind) return false;
  cursorX_.reset();
  const bool isDifferent = command == "inserttext" ? text.insert(value) : command == "undo" ? text.undo() : command == "redo" ? text.redo() : text.erase(command == "forwarddelete", false);
  if (context_) context_->controlSelected(control);
  showsCursorOf_ = &control;
  changed();
  if (isDifferent) sendInput("input", control, kind, command == "inserttext" ? value : "");
  return true;
}

bool Page::copyFrom(Element& control, bool isCut) {
  if (context_) {
    bool isAllowed = true;
    const std::optional<std::string> own = context_->askToCopy(isCut, isAllowed);
    if (!isAllowed) {
      if (own) host_.setClipboard(*own);
      return true;
    }
    if (!control.isConnected()) return true;
  }
  const std::string copied = TextEdit(control).copiedText();
  if (copied.empty()) return false;
  host_.setClipboard(copied);
  if (isCut && dom::isEditable(control)) edit(control, "deleteByCut", "", [](TextEdit& t) { return t.erase(true, false); });
  return true;
}

// Only in answer to the user, as others could be after what was copied last.
bool Page::mayUseClipboard() {
  constexpr std::chrono::seconds kRecent{5};
  return lastAction_ && Clock::now() - *lastAction_ < kRecent;
}

}  // namespace twb::renderer
