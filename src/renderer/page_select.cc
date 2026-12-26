// What is selected of a page, by users and scripts.

#include <algorithm>
#include <cmath>

#include "base/strings.h"
#include "bindings/shown_text.h"
#include "dom/editing.h"
#include "dom/forms.h"
#include "renderer/page.h"
#include "renderer/text_edit.h"

namespace twb::renderer {

using bindings::TextUnit;
using dom::Element;
using dom::Position;

namespace {

// How much text there is; none in a <br>.
size_t sizeOf(const dom::Node& n) { return n.characterData() ? n.characterData()->size() : 0; }
const std::string& dataOf(const dom::Node& n) {
  static const std::string kNone;
  return n.characterData() ? *n.characterData() : kNone;
}

}  // namespace

Position Page::positionOf(const layout::Layout::Spot& spot) {
  auto* const n = const_cast<dom::Node*>(spot.text);
  if (!n->characterData()) return {n->parent(), dom::indexOf(*n)};
  return {n, static_cast<uint32_t>(toUtf16Offset(*n->characterData(), spot.offset))};
}

const dom::Between* Page::selectedNodes() {
  const dom::Selection& s = document_.selection();
  if (!s.range() || s.shownStart() == s.shownEnd()) return nullptr;
  if (selectedAt_ != std::pair(s.version(), document_.version())) {
    selectedAt_ = {s.version(), document_.version()};
    selected_ = dom::nodesBetween(s.shownStart(), s.shownEnd());
  }
  return &selected_;
}

void Page::selectionChanged() {
  needsPaint_ = true;
  scheduleFrame();
}

// ---- Where things are ----

std::vector<gfx::Rect> Page::rectsBetween(const Position& from, const Position& to) {
  ensureLayout();
  std::vector<gfx::Rect> out;
  if (!layout_ || !from.node || !from.node->isConnected()) return out;
  const auto add = [&](const layout::Layout::TextRect& r) { out.push_back(r.isFixed ? r.rect : r.rect.translated(-scrollX_, -scrollY_)); };
  if (from == to) {
    const auto spot = spotOf(from);
    const auto r = spot && spot->text->characterData() ? layout_->caretAt(*spot->text, spot->offset) : std::nullopt;
    if (r) add(*r);
    return out;
  }
  const auto isWhole = [&](const dom::Node& n) {
    if (!n.parent() || &n.root() != &from.node->root()) return false;
    const uint32_t at = dom::indexOf(n);
    return dom::compare({n.parent(), at}, from) >= 0 && dom::compare({n.parent(), at + 1}, to) <= 0;
  };
  dom::eachBetween(from, to, [&](dom::Node& n) {
    if (&n.root() != &from.node->root()) return;
    if (const Element* e = dom::asElement(&n)) {
      if (!isWhole(n) || (n.parent() && isWhole(*n.parent()))) return;
      if (const bindings::Metrics m = metrics(*e); m.hasBox) out.push_back(m.border);
    } else if (const dom::Text* t = dom::asText(&n)) {
      const size_t a = &n == from.node ? dom::byteOffset(from) : 0, b = &n == to.node ? dom::byteOffset(to) : t->data.size();
      for (const auto& r : layout_->rectsOf(*t, a, b)) add(r);
    }
  });
  return out;
}

Position Page::positionAt(float x, float y) {
  ensureLayout();
  if (!layout_ || x < 0 || y < 0 || x > cssViewport().width || y > cssViewport().height) return {};
  auto* const hit = const_cast<dom::Node*>(layout_->nodeAt(x + scrollX_, y + scrollY_, scrollX_, scrollY_).node);
  // What can be edited is entered even if it is empty.
  Element* const host = hit && !(dom::asElement(hit) && dom::isTextControl(*dom::asElement(hit))) ? dom::editingHostOf(hit) : nullptr;
  if (const auto spot = layout_->spotAt(x + scrollX_, y + scrollY_, scrollX_, scrollY_, host)) return positionOf(*spot);
  if (host) return {hit, 0};
  return {hit, 0};
}

std::string Page::textBetween(const Position& from, const Position& to) {
  ensureLayout();
  return bindings::shownText(*this, from, to);
}

Position Page::positionBeside(const Position& from, TextUnit unit, bool isForwards) {
  ensureLayout();
  if (!layout_ || !from.node) return from;
  // To some text first.
  const dom::Node* text = nullptr;
  size_t at = 0;
  if (const auto spot = spotOf(from)) {
    std::tie(text, at) = std::pair(spot->text, spot->offset);
  } else {
    dom::Node* n = from.node->characterData() ? nullptr : from.node->firstChild();
    for (uint32_t i = 0; n && i < from.offset; ++i) n = n->nextSibling();
    if (!n) n = from.node->characterData() ? from.node : from.node->nextSkippingChildren(nullptr);
    text = nullptr;
    for (; n && !text; n = n->nextWithShadows(nullptr)) {
      if (layout_->shows(*n)) text = n;
    }
    if (!text) return from;
  }
  const auto here = [&] { return positionOf({text, at}); };
  const auto edge = [&](const auto& isOver) {
    while (const dom::Node* beside = layout_->textBeside(text, isForwards)) {
      if (isOver(*beside)) break;
      text = beside;
    }
    at = isForwards ? sizeOf(*text) : 0;
    return here();
  };
  const auto cross = [&] {
    const dom::Node* const beside = layout_->textBeside(text, isForwards);
    if (!beside) return false;
    const bool isSameLine = layout_->blockAround(*beside) == layout_->blockAround(*text);
    text = beside;
    at = isForwards ? 0 : sizeOf(*text);
    return isSameLine;
  };
  switch (unit) {
    case TextUnit::Character: {
      const auto place = [&] {
        const auto r = layout_->caretAt(*text, at);
        return r ? std::pair(r->rect.x, r->rect.y) : std::pair(0.f, 0.f);
      };
      const auto before = place();
      // White space that is not shown is no step.
      for (;;) {
        const size_t next = isForwards ? nextPlace(dataOf(*text), at, false) : previousPlace(dataOf(*text), at, false);
        if (next == at) {
          const dom::Node* const old = text;
          if (!cross() || text == old || (!text->characterData() && place() != before)) return here();
          continue;
        }
        at = next;
        if (place() != before) return here();
      }
    }
    case TextUnit::Word: {
      for (;;) {
        const size_t next = isForwards ? nextPlace(dataOf(*text), at, true) : previousPlace(dataOf(*text), at, true);
        if (next != at) {
          at = next;
          return here();
        }
        const dom::Node* const old = text;
        cross();
        if (text == old) return here();
      }
    }
    case TextUnit::Line: {
      const auto caret = layout_->caretAt(*text, at);
      if (!caret) return from;
      if (!cursorX_) cursorX_ = caret->rect.x;
      const float x = *cursorX_ + (caret->isFixed ? scrollX_ : 0), top = caret->rect.y + (caret->isFixed ? scrollY_ : 0), height = std::max(1.f, caret->rect.h);
      // There may be room between this line and the next.
      for (float by = height / 2; by < 40 * height; by += height / 2) {
        const auto spot = layout_->spotAt(x, isForwards ? top + height + by : top - by, scrollX_, scrollY_, dom::editingHostOf(from.node));
        const auto there = spot ? layout_->caretAt(*spot->text, spot->offset) : std::nullopt;
        if (there && (isForwards ? there->rect.y > caret->rect.y + 0.5f : there->rect.y < caret->rect.y - 0.5f)) return positionOf(*spot);
      }
      return edge([](const dom::Node&) { return false; });
    }
    case TextUnit::LineBoundary: {
      const auto line = layout_->lineAround(*text, at);
      if (!line) return from;
      return positionOf(isForwards ? line->second : line->first);
    }
    case TextUnit::Sentence:
    case TextUnit::Paragraph:
    case TextUnit::SentenceBoundary:
    case TextUnit::ParagraphBoundary: {
      const layout::Box* const block = layout_->blockAround(*text);
      if ((unit == TextUnit::Paragraph || unit == TextUnit::Sentence) && at == (isForwards ? sizeOf(*text) : 0) && cross()) return here();
      return edge([&](const dom::Node& t) { return layout_->blockAround(t) != block; });
    }
    case TextUnit::DocumentBoundary: return edge([](const dom::Node&) { return false; });
  }
  return from;
}

// ---- The user selects ----

bool Page::isSelectableAt(const Element& e) {
  for (const Element* n = &e; n; n = n->flatParent()) {
    if (dom::isButton(*n) || dom::isTextControl(*n) || n->isHtml("select") || (n->isHtml("input") && !dom::isInput(*n, dom::InputType::Image))) return false;
    const auto s = style(*n, std::nullopt);
    if (!s || css::isInitial(*s, css::Prop::UserSelect)) continue;
    return !css::isWord(*s, css::Prop::UserSelect, "none");
  }
  return true;
}

void Page::pressText(Element& target, const ipc::PointerEvent& m) {
  if (!isSelectableAt(target)) return;
  const float s = cssViewport().scale;
  const Position at = positionAt(m.x / s, m.y / s);
  if (!at.node) return;
  dom::Selection& selection = document_.selection();
  cursorX_.reset();
  hasToldSelecting_ = false;
  if (m.shift && selection.range()) {
    selection.set(selection.shownAnchor(), at);
  } else if (m.clicks == 2 && dom::asText(at.node)) {
    const auto [from, to] = wordAround(static_cast<const dom::Text*>(at.node)->data, dom::byteOffset(at));
    const auto* const t = static_cast<const dom::Text*>(at.node);
    if (tellSelecting(*at.node)) selection.set(positionOf({t, from}), positionOf({t, to}));
    return;
  } else if (m.clicks > 2 && dom::asText(at.node)) {
    if (!tellSelecting(*at.node)) return;
    const Position start = positionBeside(at, TextUnit::ParagraphBoundary, false);
    selection.set(start, positionBeside(at, TextUnit::ParagraphBoundary, true));
    return;
  } else {
    selection.set(at, at);
  }
  // One that is on a link takes the link along, or would if that were possible.
  if (linkAround(&target) || target.isHtml("img")) return;
  drag_ = Drag::Select;
  dragged_ = document_.documentElement();
}

// Listeners may object to the start of a selection.
bool Page::tellSelecting(dom::Node& from) {
  if (std::exchange(hasToldSelecting_, true)) return true;
  if (send("selectstart", from, true, true)) return true;
  drag_ = Drag::None;
  return false;
}

void Page::dragSelection(float x, float y) {
  dom::Selection& selection = document_.selection();
  if (!selection.range()) return;
  // What is beyond the edge comes into view.
  const float height = cssViewport().height;
  if (y < 0 || y > height) {
    hasScrolled_ = true;
    moveTo(scrollX_, scrollY_ + (y < 0 ? y : y - height));
  }
  const Position at = positionAt(std::clamp(x, 0.f, cssViewport().width), std::clamp(y, 0.f, height));
  if (!at.node || at == selection.shownFocus() || !tellSelecting(*selection.shownAnchor().node)) return;
  if (selection.range()) selection.set(selection.shownAnchor(), at);
}

std::string Page::selectedText() {
  const dom::Selection& s = document_.selection();
  return s.range() ? textBetween(s.shownStart(), s.shownEnd()) : "";
}

// Keys that have to do with what is selected, while no control wants them.
bool Page::onSelectionKey(const ipc::KeyPressed& m) {
  using ipc::Key;
  dom::Selection& s = document_.selection();
  if (m.ctrl && m.key == Key::Character) {
    if (m.character == 'c') {
      if (context_) {
        context_->copy(false);
      } else if (const std::string text = selectedText(); !text.empty()) {
        host_.setClipboard(text);
      }
      return true;
    }
    Element* const all = document_.body() ? document_.body() : document_.documentElement();
    if (m.character != 'a' || !all) return false;
    hasToldSelecting_ = false;
    if (tellSelecting(*all)) s.set({all, 0}, {all, dom::lengthOf(*all)});
    return true;
  }
  if (!m.shift || m.alt || !s.range() || s.shownStart() == s.shownEnd()) return false;
  const bool isForwards = m.key == Key::Right || m.key == Key::Down || m.key == Key::End;
  TextUnit unit = TextUnit::Character;
  switch (m.key) {
    case Key::Left:
    case Key::Right: unit = m.ctrl ? TextUnit::Word : TextUnit::Character; break;
    case Key::Up:
    case Key::Down: unit = m.ctrl ? TextUnit::Paragraph : TextUnit::Line; break;
    case Key::Home:
    case Key::End: unit = m.ctrl ? TextUnit::DocumentBoundary : TextUnit::LineBoundary; break;
    default: return false;
  }
  if (unit != TextUnit::Line) cursorX_.reset();
  s.set(s.shownAnchor(), positionBeside(s.shownFocus(), unit, isForwards));
  return true;
}

}  // namespace twb::renderer
