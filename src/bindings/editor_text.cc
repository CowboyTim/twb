// Inserting and deleting.

#include <unicode/brkiter.h>

#include <algorithm>
#include <memory>

#include "base/strings.h"
#include "bindings/editor.h"
#include "bindings/glue.h"
#include "bindings/node_util.h"
#include "bindings/range.h"
#include "url/url.h"

namespace twb::bindings {

using dom::asElement;
using dom::asText;
using dom::indexOf;
using dom::lengthOf;

namespace {

constexpr std::string_view kNoBreakSpace = "\xC2\xA0";

// How many bytes of white space there are right at this place, or before it.
size_t spaceAt(const std::string& s, size_t at, bool withBreaks) {
  if (at < s.size() && (s[at] == ' ' || (withBreaks && s[at] == '\n'))) return 1;
  return std::string_view(s).substr(std::min(at, s.size())).starts_with(kNoBreakSpace) ? 2 : 0;
}
size_t spaceBefore(const std::string& s, size_t at, bool withBreaks) {
  if (at > 0 && (s[at - 1] == ' ' || (withBreaks && s[at - 1] == '\n'))) return 1;
  return std::string_view(s).substr(0, at).ends_with(kNoBreakSpace) ? 2 : 0;
}

// So much white space that does not collapse ("canonical space sequence"): true for one
// that does not break.
std::vector<bool> spaces(size_t n, bool isFirstFixed, bool isLastFixed) {
  std::vector<bool> out;
  if (n == 0) return out;
  if (n == 1) return {isFirstFixed || isLastFixed};
  while (n > 3) {
    out.push_back(isFirstFixed);
    out.push_back(!isFirstFixed);
    n -= 2;
  }
  if (n == 3) {
    const std::vector<bool> end = !isFirstFixed && !isLastFixed ? std::vector<bool>{false, true, false}
                                  : isFirstFixed && !isLastFixed ? std::vector<bool>{true, true, false}
                                  : !isFirstFixed ? std::vector<bool>{false, true, true}
                                                  : std::vector<bool>{true, false, true};
    out.insert(out.end(), end.begin(), end.end());
  } else {
    out.push_back(isFirstFixed || !isLastFixed);
    out.push_back(isLastFixed);
  }
  return out;
}

// Where the character ends that is there, as the reader sees characters.
size_t clusterAfter(const std::string& s, size_t at) {
  constexpr size_t kMax = 256;
  UErrorCode error = U_ZERO_ERROR;
  const std::unique_ptr<icu::BreakIterator> breaks(icu::BreakIterator::createCharacterInstance(icu::Locale::getRoot(), error));
  if (U_FAILURE(error)) return utf8After(s, at);
  if (at >= s.size()) return s.size();
  const size_t end = s.size() - at > kMax ? utf8Before(s, at + kMax) : s.size();
  const std::string_view part = std::string_view(s).substr(at, end - at);
  const icu::UnicodeString text = icu::UnicodeString::fromUTF8(icu::StringPiece(part.data(), static_cast<int32_t>(part.size())));
  breaks->setText(text);
  const int32_t to = breaks->following(0);
  return to == icu::BreakIterator::DONE ? utf8After(s, at) : at + toByteOffset(part, static_cast<size_t>(to));
}
// Where the last one before it begins. Accents go one by one, but not what an emoji is made of.
size_t clusterBefore(const std::string& s, size_t at) {
  constexpr size_t kMax = 128;
  const size_t one = utf8Before(s, at);
  const auto isJoined = [](std::string_view c) { return c == "\xE2\x80\x8D" || c == "\xEF\xB8\x8F" || c == "\xE2\x83\xA3" || (!c.empty() && static_cast<uint8_t>(c[0]) >= 0xF0); };
  if (!isJoined(std::string_view(s).substr(one, at - one))) return one;
  size_t from = at > kMax ? utf8Before(s, at - kMax) : 0;
  while (from < one) {
    const size_t next = clusterAfter(s, from);
    if (next >= at) return from;
    from = next;
  }
  return one;
}

bool isListItem(const dom::Node* n) { return isOne(n, {"li", "dt", "dd"}); }

}  // namespace

// ---- White space ----

bool Editor::followsBreak(Node* n) {
  uint32_t offset = 0;
  while (n && !isBlockStart({n, offset}) && !isBlockEnd({n, offset})) {
    Node* const previous = childBefore({n, offset});
    if (isVisible(previous)) return false;
    if (!previous) {
      offset = n->parent() ? indexOf(*n) : 0;
      n = n->parent();
    } else {
      n = previous;
      offset = lengthOf(*n);
    }
  }
  return true;
}

bool Editor::precedesBreak(Node* n) {
  uint32_t offset = lengthOf(*n);
  while (n && !isBlockStart({n, offset}) && !isBlockEnd({n, offset})) {
    Node* const next = childAt({n, offset});
    if (isVisible(next)) return false;
    if (!next) {
      offset = n->parent() ? 1 + indexOf(*n) : 0;
      n = n->parent();
    } else {
      n = next;
      offset = 0;
    }
  }
  return true;
}

void Editor::tidySpace(Node* node, uint32_t offset, bool fixesCollapsed) {
  if (!dom::editingHostOf(node)) return;
  // `at` is in bytes for texts.
  struct Place {
    Node* node;
    size_t at;
  };
  const auto sizeOf = [](Node* n) { return n->characterData() ? n->characterData()->size() : lengthOf(*n); };
  // Line breaks in the source are like spaces, unless they are shown.
  const auto hasBreaks = [this](const dom::Text& t) {
    const css::ComputedStyle* const s = styleOf(t.parent());
    return s && (s->whiteSpace == css::WhiteSpace::Normal || s->whiteSpace == css::WhiteSpace::Nowrap);
  };
  const auto inner = [](const Place& p) { return childAt({p.node, static_cast<uint32_t>(p.at)}); };
  const auto innerBefore = [](const Place& p) { return childBefore({p.node, static_cast<uint32_t>(p.at)}); };
  Place a{node, node->characterData() ? dom::byteOffset({node, offset}) : offset};
  for (;;) {
    dom::Text* const t = asText(a.node);
    if (Node* child = innerBefore(a); child && isSameHost(a.node, child)) {
      a = {child, sizeOf(child)};
    } else if (a.at == 0 && isSameHost(a.node, a.node->parent()) && !followsBreak(a.node)) {
      a = {a.node->parent(), indexOf(*a.node)};
    } else if (const size_t n = t && !isShownWhiteSpace(*t) ? spaceBefore(t->data, a.at, hasBreaks(*t)) : 0) {
      a.at -= n;
    } else {
      break;
    }
  }
  // All the white space from there on.
  struct Space {
    dom::Text* text;
    size_t at;
  };
  std::vector<Space> found;
  Place b = a;
  bool collapses = a.at == 0 && followsBreak(a.node);
  for (;;) {
    dom::Text* const t = asText(b.node);
    if (Node* child = inner(b); child && isSameHost(b.node, child)) {
      b = {child, 0};
    } else if (b.at == sizeOf(b.node) && isSameHost(b.node, b.node->parent()) && !precedesBreak(b.node)) {
      b = {b.node->parent(), indexOf(*b.node) + size_t{1}};
    } else if (const size_t n = t && !isShownWhiteSpace(*t) ? spaceAt(t->data, b.at, hasBreaks(*t)) : 0) {
      if (fixesCollapsed && collapses && n == 1) {
        t->replaceData(b.at, 1, {});
        continue;
      }
      collapses = n == 1;
      found.push_back({t, b.at});
      b.at += n;
    } else {
      break;
    }
  }
  if (fixesCollapsed) {
    while (!found.empty()) {
      dom::Text* const t = found.back().text;
      if (spaceAt(t->data, found.back().at, hasBreaks(*t)) != 1 || found.back().at + 1 != t->data.size() || !precedesBreak(t)) break;
      t->replaceData(found.back().at, 1, {});
      if (b.node == t) b.at = t->data.size();
      found.pop_back();
    }
  }
  const std::vector<bool> wanted = spaces(found.size(), a.at == 0 && followsBreak(a.node), b.at == sizeOf(b.node) && precedesBreak(b.node));
  // From the end, so that the places before stay right.
  for (size_t i = found.size(); i-- > 0;) {
    dom::Text& t = *found[i].text;
    const size_t n = spaceAt(t.data, found[i].at, hasBreaks(t));
    if (n == 0 || (n == 2) == wanted[i]) continue;
    // Positions behind it stay behind it.
    t.replaceData(found[i].at, 0, wanted[i] ? kNoBreakSpace : std::string_view(" "));
    t.replaceData(found[i].at + (wanted[i] ? 2 : 1), n, {});
  }
}

dom::Position Editor::lastEquivalent(Position p) {
  for (;;) {
    const uint32_t length = lengthOf(*p.node);
    if (length == 0) return p;
    if (Node* child = childAt(p); child && lengthOf(*child) != 0 && isInline(child)) {
      p = {child, 0};
    } else if (p.offset == length && p.node->parent() && isInline(p.node)) {
      p = after(*p.node);
    } else {
      return p;
    }
  }
}
dom::Position Editor::firstEquivalent(Position p) {
  for (;;) {
    if (lengthOf(*p.node) == 0) return p;
    if (Node* child = childBefore(p); child && lengthOf(*child) != 0 && isInline(child)) {
      p = endOf(*child);
    } else if (p.offset == 0 && p.node->parent() && isInline(p.node)) {
      p = before(*p.node);
    } else {
      return p;
    }
  }
}

// ---- Deleting ----

void Editor::erase(const Deletion& how) {
  tidySpace(start().node, start().offset);
  tidySpace(end().node, end().offset);
  const auto collapseTo = [&] { collapse(how.isForwards ? start() : end()); };
  Position a = lastEquivalent(start()), b = firstEquivalent(end());
  if (dom::compare(a, b) >= 0) return collapseTo();
  if (asText(a.node) && a.offset == 0) a = before(*a.node);
  if (asText(b.node) && b.offset == lengthOf(*b.node)) b = after(*b.node);
  select(a, b);
  const auto blockAround = [&](Node* n) -> Node* {
    while (isSameHost(n, n->parent()) && isInline(n)) n = n->parent();
    return (!isBlock(n) && !dom::isEditingHost(n)) || !isAllowed("span", n) || isOne(n, {"td", "th"}) ? nullptr : n;
  };
  Node *startBlock = blockAround(a.node), *endBlock = blockAround(b.node);
  const std::vector<Override> wanted = looks();

  if (a.node == b.node && dom::isInEditing(a.node) && asText(a.node)) {
    const size_t from = dom::byteOffset(a);
    a.node->replaceData(from, dom::byteOffset(b) - from, {});
    tidySpace(a.node, a.offset, false);
    collapseTo();
    return restore(wanted);
  }
  if (dom::isInEditing(a.node) && asText(a.node)) {
    const size_t from = dom::byteOffset(a);
    a.node->replaceData(from, asText(a.node)->data.size() - from, {});
  }
  const Nodes inside = contained(start(), end(), [](Node* n) {
    // What cannot be edited itself goes as a whole.
    if (!dom::editingHostOf(n)) return dom::editingHostOf(n->parent()) != nullptr;
    return dom::isInEditing(n) && !isOne(n, {"thead", "tbody", "tfoot", "tr", "th", "td"});
  });
  for (Node* n : inside) {
    Node* parent = n->parent();
    if (!parent) continue;
    n->remove();
    if (how.stripsWrappers || !parent->contains(*a.node)) {
      while (dom::isInEditing(parent) && isInline(parent) && lengthOf(*parent) == 0) {
        Node* const around = parent->parent();
        parent->remove();
        parent = around;
      }
    }
    Node* const block = blockOf(parent);
    if (block && !hasVisibleChild(*block) && dom::editingHostOf(block) && dom::editingHostOf(parent)) parent->append(create("br"));
  }
  if (dom::isInEditing(b.node) && asText(b.node)) b.node->replaceData(0, dom::byteOffset(b), {});
  tidySpace(start().node, start().offset, false);
  tidySpace(end().node, end().offset, false);
  if (!how.mergesBlocks || !startBlock || !endBlock || startBlock == endBlock || !isSameHost(startBlock, endBlock)) {
    collapseTo();
    return restore(wanted);
  }

  // What is left of the last block goes to the first one.
  if (Node* only = startBlock->firstChild(); only && !only->nextSibling() && holdsBlockOpen(only)) only->remove();
  std::vector<Known> values;
  if (startBlock->contains(*endBlock)) {
    Node* reference = endBlock;
    while (reference->parent() != startBlock) reference = reference->parent();
    collapse(before(*reference));
    if (!endBlock->firstChild()) {
      while (dom::isInEditing(endBlock) && endBlock->parent() != startBlock && !endBlock->previousSibling() && !endBlock->nextSibling()) {
        Node* const parent = endBlock->parent();
        endBlock->remove();
        endBlock = parent;
      }
      if (dom::isInEditing(endBlock)) {
        if (isBlock(endBlock) && isInline(endBlock->previousSibling()) && isInline(endBlock->nextSibling())) {
          endBlock->parent()->insertBefore(create("br"), endBlock->nextSibling());
        }
        endBlock->remove();
      }
      return restore(wanted);
    }
    if (isBlock(endBlock->firstChild())) return restore(wanted);
    Nodes children = {endBlock->firstChild()};
    while (!isOne(children.back(), {"br"}) && isInline(children.back()->nextSibling())) children.push_back(children.back()->nextSibling());
    values = record(children);
    while (children[0]->parent() != startBlock) {
      Node* const from = children[0]->parent();
      splitParent(children);
      if (children[0]->parent() == from) break;
    }
    if (Node* previous = children[0]->previousSibling(); dom::isInEditing(previous) && isOne(previous, {"br"})) previous->remove();
  } else if (endBlock->contains(*startBlock)) {
    collapse(endOf(*startBlock));
    Node* reference = startBlock;
    while (reference->parent() != endBlock) reference = reference->parent();
    if (isInline(reference->nextSibling()) && isOne(startBlock->lastChild(), {"br"})) startBlock->lastChild()->remove();
    Nodes children;
    for (Node* n = reference->nextSibling(); isInline(n); n = n->nextSibling()) {
      children.push_back(n);
      if (isOne(n, {"br"})) break;
    }
    values = record(children);
    for (Node* n : children) move(*n, *startBlock, nullptr);
  } else {
    collapse(endOf(*startBlock));
    if (isInline(endBlock->firstChild()) && isOne(startBlock->lastChild(), {"br"})) startBlock->lastChild()->remove();
    values = record(childrenOf(*endBlock));
    while (Node* child = endBlock->firstChild()) move(*child, *startBlock, nullptr);
    while (!endBlock->firstChild() && dom::isInEditing(endBlock)) {
      Node* const parent = endBlock->parent();
      endBlock->remove();
      endBlock = parent;
    }
  }
  // Lists that have come together become one.
  for (Node* n = startBlock; n && isSameHost(startBlock, n); n = n->parent()) {
    while (n->nextSibling() && isSameHost(n, n->nextSibling()) &&
           ((isOne(n, {"ol"}) && isOne(n->nextSibling(), {"ol"})) || (isOne(n, {"ul"}) && isOne(n->nextSibling(), {"ul"})))) {
      Node& next = *n->nextSibling();
      while (Node* child = next.firstChild()) move(*child, *n, nullptr);
      next.remove();
    }
  }
  restore(values);
  if (!startBlock->firstChild()) startBlock->append(create("br"));
  removeBreaksAtEnd(*startBlock);
  restore(wanted);
}

void Editor::eraseBackward() {
  if (!range_->isCollapsed()) return erase({});
  tidySpace(start().node, start().offset);
  Position p = start();
  for (;;) {
    Node* const previous = childBefore(p);
    if (p.offset == 0 && dom::isInEditing(p.node->previousSibling()) && isInvisible(p.node->previousSibling())) {
      p.node->previousSibling()->remove();
    } else if (dom::isInEditing(previous) && isInvisible(previous)) {
      previous->remove();
      --p.offset;
    } else if (p.node->parent() && ((p.offset == 0 && isInline(p.node)) || isInvisible(p.node))) {
      p = before(*p.node);
    } else if (dom::isInEditing(previous) && isOne(previous, {"a"})) {
      return unwrap(*previous);
    } else if (previous && isInline(previous) && !isOne(previous, {"br", "img"}) && dom::editingHostOf(previous)) {
      p = endOf(*previous);
    } else {
      break;
    }
  }
  if (dom::Text* t = asText(p.node); t && p.offset != 0) {
    const size_t to = dom::byteOffset(p), from = clusterBefore(t->data, to);
    select({t, static_cast<uint32_t>(toUtf16Offset(t->data, from))}, p);
    return erase({});
  }
  if (isBlock(p.node) && isOne(childBefore(p), {"br", "hr", "img"})) {
    select({p.node, p.offset - 1}, p);
    return erase({});
  }
  // A thing that cannot be edited goes as a whole.
  if (Node* n = childBefore(p); n && dom::editingHostOf(p.node) && isInline(n) && !dom::editingHostOf(n)) {
    n->remove();
    return;
  }
  if (isInline(p.node) || !p.node->parent()) return;
  if (isListItem(p.node) && !p.node->previousSibling() && p.offset == 0) {
    for (Node* n : ancestorsOf(p.node)) {
      if (isOne(n, {"li"})) normalizeSublists(n);
    }
    Node* n = p.node;
    const auto values = record({n});
    splitParent({n});
    restore(values);
    if (isOne(n, {"dd", "dt"}) && !isOne(n->parent(), {"dl"})) n = rename(n, memory_.separator);
    if (!n->firstChild()) n->append(create("br"));
    return fixAncestors(n);
  }
  Position a = p;
  while (a.node) {
    if (a.offset == 0) {
      if (!a.node->parent()) return;
      a = before(*a.node);
    } else if (Node* n = childBefore(a); dom::isInEditing(n) && (isInvisible(n) || isHollow(n))) {
      n->remove();
      --a.offset;
    } else {
      break;
    }
  }
  if (p.offset == 0) {
    bool isIndented = false;
    for (Node* n = p.node; n && !isIndented; n = n->parent()) isIndented = dom::isInEditing(n) && isSameHost(n, p.node) && isIndentation(n);
    if (isIndented) {
      const auto [from, to] = extended({p.node, 0}, {p.node, 0});
      for (Node* n : contained(from, to, [&](Node* one) { return dom::isInEditing(one) && !hasEditableDescendant(*one); })) outdent(n);
      return;
    }
  }
  if (isOne(childAt(a), {"table"})) return;
  Node* const previous = childBefore(a);
  if (isOne(previous, {"table"})) return select({a.node, a.offset - 1}, a);
  if (p.offset == 0 && (isOne(previous, {"hr"}) || (isOne(previous, {"br"}) && (isOne(previous->previousSibling(), {"br"}) || !isInline(previous->previousSibling()))))) {
    if (dom::isInEditing(previous)) previous->remove();
    return collapse(p);
  }
  Node* const item = childAt(a);
  if (isListItem(item) && isInline(item->firstChild()) && a.offset != 0 && previous) {
    if (isInline(previous->lastChild()) && !isOne(previous->lastChild(), {"br"})) previous->append(create("br"));
    if (isInline(previous->lastChild())) previous->append(create("br"));
  }
  if (isListItem(item) && isListItem(item->previousSibling())) {
    // The cursor stays in front of what was the item.
    dom::LiveRange here(document_);
    here.set(start(), end());
    Node& to = *item->previousSibling();
    select(endOf(to), {item, 0});
    erase({});
    return select(here.start(), here.end());
  }
  while (Node* n = childBefore(a)) {
    if (dom::isInEditing(n) && isInvisible(n)) {
      n->remove();
      --a.offset;
    } else {
      a = endOf(*n);
    }
  }
  if (!isSameHost(a.node, p.node)) return;
  select(a, p);
  erase({.isForwards = false});
}

void Editor::eraseForward() {
  if (!range_->isCollapsed()) return erase({});
  tidySpace(start().node, start().offset);
  Position p = start();
  for (;;) {
    Node* const next = childAt(p);
    const bool isAtEnd = p.offset == lengthOf(*p.node);
    if (isAtEnd && dom::isInEditing(p.node->nextSibling()) && isInvisible(p.node->nextSibling())) {
      p.node->nextSibling()->remove();
    } else if (dom::isInEditing(next) && isInvisible(next)) {
      next->remove();
    } else if (p.node->parent() && ((isAtEnd && isInline(p.node)) || isInvisible(p.node))) {
      p = after(*p.node);
    } else if (next && isInline(next) && !isOne(next, {"br", "img"}) && !holdsBlockOpen(next) && dom::editingHostOf(next)) {
      p = {next, 0};
    } else {
      break;
    }
  }
  if (dom::Text* t = asText(p.node); t && p.offset != lengthOf(*t)) {
    select(p, {t, static_cast<uint32_t>(toUtf16Offset(t->data, clusterAfter(t->data, dom::byteOffset(p))))});
    return erase({});
  }
  Node* const next = childAt(p);
  // There is nothing to bring here after the last line of a cell.
  if (isOne(next, {"br"}) && isOne(p.node, {"td", "th"}) && endsBlock(*asElement(next))) return;
  if (isOne(next, {"br", "hr", "img"}) && !holdsBlockOpen(next)) {
    select(p, {p.node, p.offset + 1});
    return erase({});
  }
  if (next && dom::editingHostOf(p.node) && isInline(next) && !dom::editingHostOf(next)) {
    next->remove();
    return;
  }
  if (isInline(p.node)) return;
  Position b = p;
  if (next && holdsBlockOpen(next)) ++b.offset;
  while (b.node) {
    if (Node* n = childAt(b); b.offset == lengthOf(*b.node)) {
      if (!b.node->parent()) return;
      b = after(*b.node);
    } else if (dom::isInEditing(n) && isInvisible(n)) {
      n->remove();
    } else {
      break;
    }
  }
  if (isOne(childBefore(b), {"table"})) return;
  if (isOne(childAt(b), {"table"})) return select(b, {b.node, b.offset + 1});
  if (p.offset == lengthOf(*p.node) && isOne(childAt(b), {"br", "hr"})) {
    if (dom::isInEditing(childAt(b))) childAt(b)->remove();
    return collapse(p);
  }
  while (Node* n = childAt(b)) {
    if (dom::isInEditing(n) && isInvisible(n)) {
      n->remove();
    } else {
      b = {n, 0};
    }
  }
  if (!isSameHost(b.node, p.node)) return;
  select(p, b);
  erase({});
}

// ---- Inserting ----

void Editor::insertText(const std::string& text) {
  erase({.stripsWrappers = false});
  if (!dom::editingHostOf(start().node)) return;
  // White space and line breaks have rules of their own; all else goes in as it is.
  for (size_t i = 0; i < text.size();) {
    if (text[i] == '\n') {
      if (host() && dom::isPlainTextHost(*host())) {
        insertLineBreak();
      } else {
        insertParagraph();
      }
      ++i;
      continue;
    }
    size_t to = i + 1;
    if (!dom::isHtmlSpace(text[i])) {
      while (to < text.size() && !dom::isHtmlSpace(text[to])) ++to;
    }
    insertRun(text.substr(i, to - i));
    i = to;
  }
}

void Editor::insertRun(const std::string& text) {
  Position p = start();
  if (Node* n = childBefore(p); asText(n)) {
    p = endOf(*n);
  } else if (Node* next = childAt(p); asText(next)) {
    p = {next, 0};
  }
  const std::vector<Override> wanted = overrides();
  collapse(p);
  tidySpace(p.node, p.offset);
  p = start();
  const auto length = static_cast<uint32_t>(utf16Length(text));
  if (asText(p.node)) {
    p.node->replaceData(dom::byteOffset(p), 0, text);
    select(p, {p.node, p.offset + length});
  } else {
    if (Node* only = p.node->firstChild(); only && !only->nextSibling() && isOne(only, {"br"}) && endsBlock(*asElement(only))) only->remove();
    dom::Text& t = document_.createText(text);
    put(t);
    if (!t.parent()) return;
    select({&t, 0}, {&t, length});
  }
  restore(wanted);
  tidySpace(start().node, start().offset, false);
  tidySpace(end().node, end().offset, false);
  collapse(end());
}

void Editor::insertLineBreak() {
  erase({.stripsWrappers = false});
  if (!dom::editingHostOf(start().node)) return;
  Node* const around = asElement(start().node) ? start().node : start().node->parent();
  if (!isAllowed("br", around)) return;
  if (const Position p = start(); asText(p.node) && p.offset == 0) {
    collapse(before(*p.node));
  } else if (asText(p.node) && p.offset == lengthOf(*p.node)) {
    collapse(after(*p.node));
  }
  Element& br = create("br");
  put(br);
  if (!br.parent()) return;
  collapse(after(br));
  // Nothing would be seen of one at the end.
  if (endsBlock(br)) {
    put(create("br"));
    collapse(after(br));
  }
}

void Editor::insertParagraph() {
  erase({});
  if (!dom::editingHostOf(start().node)) return;
  Position p = start();
  if (dom::Text* t = asText(p.node); t && p.offset != 0) {
    if (p.offset != lengthOf(*t)) t->split(dom::byteOffset(p));
    p = after(*t);
  }
  if (p.node->characterData()) p = before(*p.node);
  collapse(p);
  Node* container = p.node;
  while (!isSingleLine(container) && dom::isInEditing(container->parent()) && isSameHost(p.node, container->parent())) container = container->parent();
  if (dom::isInEditing(container) && isOne(container, {"p", "div"}) && isSameHost(p.node, container->parent())) {
    Node* outer = container;
    while (!isListItem(outer) && dom::isInEditing(outer->parent())) outer = outer->parent();
    if (isListItem(outer)) container = outer;
  }
  if (!dom::isInEditing(container) || !isSameHost(container, p.node) || !isSingleLine(container)) {
    // There is none yet around this line.
    const std::string& name = memory_.separator;
    const auto [a, b] = extended();
    Nodes nodes = contained(a, b, [&](Node* n) { return dom::isInEditing(n) && isAllowedIn(n, "p"); });
    if (nodes.empty()) {
      if (!isAllowed(name, start().node)) return;
      Element& made = create(name);
      put(made);
      made.append(create("br"));
      return collapse({&made, 0});
    }
    nodes = Nodes{nodes.front()};
    while (nodes.back()->nextSibling() && isAllowedIn(nodes.back()->nextSibling(), "p")) nodes.push_back(nodes.back()->nextSibling());
    container = wrap(nodes, nullptr, [&] { return &create(name); });
    if (!container) return;
  }
  if (isOne(container, {"address", "listing", "pre"})) {
    Element& br = create("br");
    put(br);
    if (!br.parent()) return;
    collapse(after(br));
    const Node* const next = br.next(nullptr);
    if (!next || !container->contains(*next)) {
      put(create("br"));
      collapse(after(br));
    }
    return;
  }
  if (isListItem(container) && (!container->firstChild() || (isOne(container->firstChild(), {"br"}) && !container->firstChild()->nextSibling()))) {
    // Out of the list.
    splitParent({container});
    if (!container->firstChild()) container->append(create("br"));
    if (isOne(container, {"dd", "dt"}) && !isOne(container->parent(), {"dl"})) container = rename(container, memory_.separator);
    return fixAncestors(container);
  }
  Position a = start(), b = endOf(*container);
  // An empty line looks like the text that it comes from, but is no part of a link.
  Nodes wrappers;
  for (Node* n = a.node; n && n != container; n = n->parent()) {
    if (isInline(n) && asElement(n) && !isOne(n, {"a"})) wrappers.push_back(n);
  }
  const auto fill = [&](Node* line) {
    Node* inner = &create("br");
    for (Node* n : wrappers) {
      Node& copy = n->clone(document_, false);
      asElement(&copy)->removeAttribute("id");
      copy.append(*inner);
      inner = &copy;
    }
    line->append(*inner);
    while (inner->firstChild()) inner = inner->firstChild();
    return before(*inner);
  };
  while (a.offset == 0 && !isParagraphBreaker(a.node) && a.node->parent()) a = before(*a.node);
  while (a.offset == lengthOf(*a.node) && !isParagraphBreaker(a.node) && a.node->parent()) a = after(*a.node);
  if (!container->parent()) return;
  const Nodes rest = contained(a, b, [](Node*) { return true; });
  const bool isAtEnd = rest.empty() || (rest.size() == 1 && isOne(rest[0], {"br"}));
  std::string name = asElement(container)->name().str();
  if (isAtEnd && isOne(container, {"h1", "h2", "h3", "h4", "h5", "h6"})) name = memory_.separator;
  if (isAtEnd && name == "dt") {
    name = "dd";
  } else if (isAtEnd && name == "dd") {
    name = "dt";
  }
  Node* next = &create(name);
  const bool isFromScript = std::exchange(document_.isStyleFromScript, true);
  for (const dom::Attribute& one : asElement(container)->attributes()) {
    if (one.name != "id") asElement(next)->setAttribute(one);
  }
  document_.isStyleFromScript = isFromScript;
  container->parent()->insertBefore(*next, container->nextSibling());
  const Nodes moved = contained(a, b, [](Node*) { return true; }, true);
  auto range = std::make_shared<dom::LiveRange>(document_);
  if (dom::compare(a, b) <= 0) range->set(a, b);
  Range* const object = bindings::wrap(c_, range);
  dom::DocumentFragment* const taken = Range_extractContents(c_, *object);
  if (!taken) return;
  for (Node* n = taken->next(taken); n; n = n->next(taken)) {
    if (asElement(n) && std::find(moved.begin(), moved.end(), n) == moved.end()) asElement(n)->removeAttribute("id");
  }
  next->append(*taken);
  while (isParagraphBreaker(container->lastChild())) container = container->lastChild();
  while (isParagraphBreaker(next->lastChild())) next = next->lastChild();
  if (!hasVisibleChild(*container)) fill(container);
  if (!hasVisibleChild(*next)) return collapse(fill(next));
  bool isEmpty = true;
  for (Node* n = next->next(next); n; n = n->next(next)) isEmpty &= !asText(n) && !isOne(n, {"img"}) && (!isOne(n, {"br"}) || holdsBlockOpen(n));
  if (isEmpty) {
    for (Node* n = next->next(next); n; n = n->next(next)) {
      if (!isOne(n, {"a"})) continue;
      Node* const child = n->firstChild();
      removeUnwrapped(*n);
      if (!child) break;
      n = child;
    }
  }
  collapse({next, 0});
}

void Editor::insertHtml(const std::string& html) {
  erase({});
  if (!dom::editingHostOf(start().node)) return;
  Element* const around = asElement(start().node) ? asElement(start().node) : start().node->parentElement();
  dom::DocumentFragment* const f = around ? parsedIn(c_, *around, html) : nullptr;
  Node* const last = f ? f->lastChild() : nullptr;
  if (!last) return;
  // Items into an empty item take its place, and preformatted text joins such text.
  Node* const only = f->firstChild();
  Node* item = start().node;
  while (item && !isOne(item, {"li"}) && isInline(item)) item = item->parent();
  if (only == last && isOne(only, {"ol", "ul"}) && isOne(item, {"li"}) && dom::isInEditing(item) && dom::isInEditing(item->parent())) {
    const Nodes items = childrenOf(*only);
    bool isEmpty = true;
    for (const Node* n = item->next(item); n; n = n->next(item)) isEmpty &= isOne(n, {"br"}) ? holdsBlockOpen(n) : asElement(n) || isInvisible(n);
    if (isEmpty && !items.empty() && std::all_of(items.begin(), items.end(), [](Node* n) { return isOne(n, {"li"}); })) {
      for (Node* n : items) item->parent()->insertBefore(*n, item);
      item->remove();
      return collapse(endOf(*items.back()));
    }
  }
  if (only == last && isOne(only, {"pre"}) && only->firstChild()) {
    Node* p = start().node;
    while (p && !isOne(p, {"pre"})) p = p->parent();
    if (p) {
      Node* const end = only->lastChild();
      removeUnwrapped(*only);
      put(*f);
      collapse(after(*end));
      return removeBreaksAtEnd(*p);
    }
  }
  Nodes all;
  for (Node* n = f->next(f); n; n = n->next(f)) all.push_back(n);
  if (isBlock(start().node)) {
    Nodes gone;
    for (Node* n = childAt(start()); n; n = n->nextSibling()) {
      if (dom::isInEditing(n) && holdsBlockOpen(n)) gone.push_back(n);
    }
    for (Node* n : gone) n->remove();
  }
  put(*f);
  if (isBlock(start().node) && !hasVisibleChild(*start().node)) start().node->append(create("br"));
  if (!last->parent()) return;
  collapse(after(*last));
  for (Node* n : all) fixAncestors(n);
}

void Editor::insertImage(const std::string& url) {
  erase({.stripsWrappers = false});
  if (!dom::editingHostOf(start().node)) return;
  const Position p = start();
  if (isBlock(p.node) && p.offset == 0 && isOne(p.node->firstChild(), {"br"}) && !p.node->firstChild()->nextSibling()) p.node->firstChild()->remove();
  Element& img = create("img");
  img.setAttribute(Atom("src"), url);
  put(img);
  if (img.parent()) collapse(after(img));
}

void Editor::insertRule() {
  Position a = start(), b = end();
  while (a.offset == 0 && a.node->parent()) a = before(*a.node);
  while (b.offset == lengthOf(*b.node) && b.node->parent()) b = after(*b.node);
  select(a, b);
  erase({.mergesBlocks = false});
  if (!dom::editingHostOf(start().node)) return;
  if (const Position p = start(); asText(p.node) && p.offset == 0) {
    collapse(before(*p.node));
  } else if (asText(p.node) && p.offset == lengthOf(*p.node)) {
    collapse(after(*p.node));
  }
  Element& hr = create("hr");
  put(hr);
  fixAncestors(&hr);
  if (hr.parent()) collapse(after(hr));
}

}  // namespace twb::bindings
