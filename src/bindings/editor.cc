#include "bindings/editor.h"

#include <algorithm>

#include "base/strings.h"
#include "css/serialize.h"
#include "css/terms.h"

namespace twb::bindings {

using dom::asElement;
using dom::asText;
using dom::Element;
using dom::indexOf;
using dom::lengthOf;
using dom::Node;
using dom::NodeType;
using dom::Position;

namespace {

constexpr Names kParagraphBreakers = {
    "address", "article", "aside", "blockquote", "caption", "center", "col", "colgroup", "dd", "details", "dir", "div", "dl", "dt",
    "fieldset", "figcaption", "figure", "footer", "form", "h1", "h2", "h3", "h4", "h5", "h6", "header", "hgroup", "hr", "li", "listing",
    "menu", "nav", "ol", "p", "plaintext", "pre", "section", "summary", "table", "tbody", "td", "tfoot", "th", "thead", "tr", "ul", "xmp"};
constexpr Names kWithInlineContents = {
    "a", "abbr", "b", "bdi", "bdo", "cite", "code", "dfn", "em", "h1", "h2", "h3", "h4", "h5", "h6", "i", "kbd", "mark", "p", "pre", "q",
    "rp", "rt", "ruby", "s", "samp", "small", "span", "strong", "sub", "sup", "u", "var", "acronym", "listing", "strike", "xmp", "big",
    "blink", "font", "marquee", "nobr", "tt"};
constexpr Names kHeadings = {"h1", "h2", "h3", "h4", "h5", "h6"};
constexpr Names kTableParts = {"caption", "col", "colgroup", "tbody", "td", "tfoot", "th", "thead", "tr"};

std::string_view htmlName(const Node* n) {
  const Element* const e = asElement(n);
  return e && e->ns() == dom::Namespace::Html ? std::string_view(e->name().str()) : std::string_view();
}

bool isSpaceOnly(const std::string& s) { return std::all_of(s.begin(), s.end(), dom::isHtmlSpace); }

}  // namespace

// ---- Helpers ----

bool isOneOf(std::string_view s, Names names) { return std::find(names.begin(), names.end(), s) != names.end(); }
bool isOne(const Node* n, Names names) { return isOneOf(htmlName(n), names) && !htmlName(n).empty(); }
bool isParagraphBreaker(const Node* n) { return isOne(n, kParagraphBreakers); }

bool isIndentation(const Node* n) {
  if (isOne(n, {"blockquote"})) return true;
  if (!isOne(n, {"div"})) return false;
  const auto names = styleNames(*asElement(n));
  return std::any_of(names.begin(), names.end(), [](const std::string& s) { return s.starts_with("margin"); });
}

bool isSimpleIndentation(const Node* n) {
  if (!isIndentation(n)) return false;
  const Element& e = *asElement(n);
  for (const dom::Attribute& a : e.attributes()) {
    if (a.name != "style" && a.name != "dir") return false;
  }
  const auto names = styleNames(e);
  return std::all_of(names.begin(), names.end(), [](const std::string& s) {
    return s.starts_with("margin") || s.starts_with("border") || s.starts_with("padding");
  });
}

bool isSingleLineNoList(const Node* n) { return isOne(n, {"address", "div", "h1", "h2", "h3", "h4", "h5", "h6", "listing", "p", "pre", "xmp"}); }
bool isSingleLine(const Node* n) { return isSingleLineNoList(n) || isOne(n, {"li", "dt", "dd"}); }

std::string styleText(const Element& e, std::string_view property) {
  const std::string* const s = e.attribute("style");
  return s ? css::InlineStyle::parse(*s).get(property) : "";
}
std::vector<std::string> styleNames(const Element& e) {
  const std::string* const s = e.attribute("style");
  return s ? css::InlineStyle::parse(*s).names() : std::vector<std::string>();
}
void dropEmptyStyle(Element& e) {
  if (const std::string* s = e.attribute("style"); s && s->empty()) e.removeAttribute("style");
}
void setStyleText(Element& e, std::string_view property, std::string_view value) {
  css::InlineStyle style = css::InlineStyle::parse(e.attributeOrEmpty("style"));
  if (!(value.empty() ? style.remove(property) : style.set(property, value, false))) return;
  // The policy of the page has nothing against what commands do.
  dom::Document& d = e.document();
  const bool isFromScript = std::exchange(d.isStyleFromScript, true);
  e.setAttribute(Atom("style"), style.text());
  d.isStyleFromScript = isFromScript;
}

Node* childAt(const Position& p) {
  if (!p.node || p.node->characterData()) return nullptr;
  Node* n = p.node->firstChild();
  for (uint32_t i = 0; n && i < p.offset; ++i) n = n->nextSibling();
  return n;
}
Node* childBefore(const Position& p) { return p.offset == 0 ? nullptr : childAt({p.node, p.offset - 1}); }
Position before(const Node& n) { return {n.parent(), indexOf(n)}; }
Position after(const Node& n) { return {n.parent(), indexOf(n) + 1}; }

std::vector<Node*> childrenOf(const Node& n) {
  std::vector<Node*> out;
  for (Node* c = n.firstChild(); c; c = c->nextSibling()) out.push_back(c);
  return out;
}
std::vector<Node*> ancestorsOf(const Node* n) {
  std::vector<Node*> out;
  for (Node* p = n->parent(); p; p = p->parent()) out.push_back(p);
  std::reverse(out.begin(), out.end());
  return out;
}

void EditMemory::keep(std::vector<Node*>& out) const {
  for (const auto* list : {&done, &undone}) {
    for (const Step& s : *list) {
      s.changes.keep(out);
      for (const Position& p : {s.before[0], s.before[1], s.after[0], s.after[1]}) {
        if (p.node) out.push_back(p.node);
      }
    }
  }
}

// ---- What nodes are ----

Editor::Editor(Context& c, dom::Document& d)
    : c_(c), document_(d), memory_(c.editMemory()), range_(std::make_unique<dom::LiveRange>(d)) {
  const dom::Selection& s = d.selection();
  if (!s.range()) return;
  hasRange_ = true;
  range_->set(s.shownStart(), s.shownEnd());
}

Element* Editor::host() const {
  if (!hasRange_) return nullptr;
  Element *const a = dom::editingHostOf(start().node), *const b = dom::editingHostOf(end().node);
  if (!a || !b) return nullptr;
  // It is enough if there is one around both.
  for (Element* e = a; e; e = dom::editingHostOf(e->parent())) {
    if (e->contains(*end().node)) return e;
  }
  return nullptr;
}

const css::ComputedStyle* Editor::styleOf(const Node* n) {
  const Element* const e = asElement(n);
  if (!e) return nullptr;
  if (std::exchange(stylesAt_, document_.version()) != document_.version()) styles_.clear();
  if (const auto it = styles_.find(e); it != styles_.end()) return &it->second;
  auto s = c_.client().style(*e, std::nullopt);
  return s ? &styles_.emplace(e, std::move(*s)).first->second : nullptr;
}

bool Editor::isBlock(const Node* n) {
  if (!n) return false;
  if (n->type() == NodeType::Document || n->type() == NodeType::DocumentFragment) return true;
  const css::ComputedStyle* const s = styleOf(n);
  if (!s) return false;
  return s->display != css::Display::Inline && s->display != css::Display::InlineBlock && s->display != css::Display::InlineTable &&
         s->display != css::Display::None;
}

// Whether white space in this text always takes room.
bool Editor::isShownWhiteSpace(const Node& text) {
  const css::ComputedStyle* const s = styleOf(text.parent());
  return s && (s->whiteSpace == css::WhiteSpace::Pre || s->whiteSpace == css::WhiteSpace::PreWrap || s->whiteSpace == css::WhiteSpace::BreakSpaces);
}

bool Editor::isHollow(const Node* n) { return isOne(n, {"div", "p"}) && isBlock(n) && !hasVisibleChild(*n); }

bool Editor::isEmptySpace(const Node* n) {
  const auto isSpace = [&](const Node* t) {
    const dom::Text* const text = asText(t);
    if (!text) return false;
    if (text->data.empty()) return true;
    const css::ComputedStyle* const s = styleOf(text->parent());
    if (!s || !isSpaceOnly(text->data) || isShownWhiteSpace(*text)) return false;
    return s->whiteSpace != css::WhiteSpace::PreLine || text->data.find('\n') == std::string::npos;
  };
  if (!isSpace(n)) return false;
  if (asText(n)->data.empty() || !n->parent()) return true;
  const Node* around = n->parent();
  for (const Node* p = around; p; p = p->parent()) {
    if (const css::ComputedStyle* s = styleOf(p); s && s->display == css::Display::None) return true;
  }
  while (!isBlock(around) && around->parent()) around = around->parent();
  // Nothing: there is a border of a block or a line; else what is there.
  const auto isAtEdge = [&](const Node* other) { return !other || other == around || isBlock(other) || isOne(other, {"br"}); };
  const auto isShown = [&](const Node* other) { return (asText(other) && !isSpace(other)) || isOne(other, {"img"}); };
  for (const Node* p = n;;) {
    p = p->previous(around);
    if (isAtEdge(p)) return true;
    if (isShown(p)) break;
  }
  for (const Node* p = n;;) {
    p = p->next(around);
    if (isAtEdge(p)) return true;
    if (isShown(p)) break;
  }
  return false;
}

// Whether a line would begin after it, but nothing is there.
bool Editor::endsBlock(const Element& br) {
  const Node* around = br.parent();
  while (around && !isBlock(around)) {
    const css::ComputedStyle* const s = styleOf(around);
    if (!s || s->display != css::Display::Inline) break;
    around = around->parent();
  }
  if (!around) return false;
  for (const Node* n = br.next(around); n;) {
    if (isBlock(n)) return true;
    const css::ComputedStyle* const s = styleOf(n);
    if (asElement(n) && (!s || s->display == css::Display::None)) {
      n = n->nextSkippingChildren(around);
      continue;
    }
    if (asText(n) ? !isEmptySpace(n) : isOne(n, {"br", "img"}) || (s && s->display != css::Display::Inline)) return false;
    n = n->next(around);
  }
  return true;
}

bool Editor::isExtraBreak(const Node* n) {
  if (!isOne(n, {"br"}) || !n->parent()) return false;
  const Element& br = *asElement(n);
  if (isOne(br.parent(), {"li"}) && !br.previousSibling() && !br.nextSibling()) return false;
  if (!endsBlock(br)) return false;
  // It matters if it is all that is on its line.
  const Node* around = br.parent();
  while (around->parent() && isInline(around)) around = around->parent();
  for (const Node* p = br.previous(around); p && p != around; p = p->previous(around)) {
    if (p->contains(br)) continue;
    // Is it within something that is not shown, or a block?
    for (const Node* up = p; up && up != around; up = up->parent()) {
      if (isBlock(up)) return false;
      if (const css::ComputedStyle* s = styleOf(up); s && s->display == css::Display::None) p = up;
    }
    if (const css::ComputedStyle* s = styleOf(p); s && s->display == css::Display::None) continue;
    if (isOne(p, {"br"})) return false;
    const css::ComputedStyle* const s = styleOf(p);
    if (asText(p) ? !isEmptySpace(p) : isOne(p, {"img"}) || (s && s->display != css::Display::Inline)) return true;
  }
  return false;
}

bool Editor::isVisible(const Node* n) {
  if (!n) return false;
  for (const Node* p = n; p; p = p->parent()) {
    if (const css::ComputedStyle* s = styleOf(p); s && s->display == css::Display::None) return false;
  }
  for (const Node* p = n; p;) {
    if (const css::ComputedStyle* s = styleOf(p); s && s->display == css::Display::None) {
      p = p->nextSkippingChildren(n);
      continue;
    }
    if (isBlock(p) || (asText(p) && !isEmptySpace(p)) || isOne(p, {"img"}) || (isOne(p, {"br"}) && !isExtraBreak(p))) return true;
    p = p->next(n);
  }
  return false;
}

bool Editor::holdsBlockOpen(const Node* n, int depth) {
  if (isOne(n, {"br"}) && endsBlock(*asElement(n)) && !isExtraBreak(n)) return true;
  constexpr int kMaxDepth = 200;
  if (!asElement(n) || !isInline(n) || depth > kMaxDepth) return false;
  bool isOpen = false;
  for (const Node* c = n->firstChild(); c; c = c->nextSibling()) {
    const bool holds = holdsBlockOpen(c, depth + 1);
    if (!holds && isVisible(c)) return false;
    isOpen |= holds;
  }
  return isOpen;
}

bool Editor::isSameHost(const Node* a, const Node* b) const {
  const Element* const h = dom::editingHostOf(a);
  return h && h == dom::editingHostOf(b);
}

bool Editor::hasVisibleChild(const Node& n) {
  for (const Node* c = n.firstChild(); c; c = c->nextSibling()) {
    if (isVisible(c)) return true;
  }
  return false;
}

bool Editor::hasEditableDescendant(const Node& n) const {
  for (const Node* c = n.next(&n); c; c = c->next(&n)) {
    if (dom::isInEditing(c)) return true;
  }
  return false;
}

Node* Editor::blockOf(Node* n) {
  while (isInline(n)) n = n->parent();
  return n;
}

// The outermost nodes that are all between the two, or everything there.
Editor::Nodes Editor::contained(const Position& a, const Position& b, const Test& is, bool withInner) const {
  Nodes out;
  if (a == b) return out;
  Node* const stop = b.node->nextSkippingChildren(nullptr);
  for (Node* n = a.node; n && n != stop;) {
    const bool isIn = n->parent() && dom::compare({n, 0}, a) > 0 && dom::compare(endOf(*n), b) < 0 && is(n);
    if (isIn) out.push_back(n);
    n = isIn && !withInner ? n->nextSkippingChildren(nullptr) : n->next(nullptr);
  }
  return out;
}

// ---- What may be where ----

bool Editor::isAllowed(std::string_view child, const Node* parent) const {
  const std::string_view p = htmlName(parent);
  if (p.empty()) return parent && (asElement(parent) || parent->type() == NodeType::DocumentFragment);
  for (const Node* n = parent; n; n = n->parent()) {
    if (child == "a" && isOne(n, {"a"})) return false;
    if (isOneOf(child, kParagraphBreakers) && isOne(n, kWithInlineContents)) return false;
    if (isOneOf(child, kHeadings) && isOne(n, kHeadings)) return false;
  }
  if (p == "colgroup") return child == "col";
  if (p == "table") return isOneOf(child, kTableParts);
  if (p == "tbody" || p == "thead" || p == "tfoot") return isOneOf(child, {"td", "th", "tr"});
  if (p == "tr") return isOneOf(child, {"td", "th"});
  if (p == "dl") return isOneOf(child, {"dt", "dd"});
  if (p == "dir" || p == "ol" || p == "ul") return isOneOf(child, {"dir", "li", "ol", "ul"});
  if (p == "hgroup") return isOneOf(child, kHeadings);
  if (isOneOf(p, {"script", "style", "plaintext", "xmp"})) return false;
  if (isOneOf(child, {"body", "caption", "col", "colgroup", "frame", "frameset", "head", "html", "tbody", "td", "tfoot", "th", "thead", "tr"})) return false;
  if (child == "dd" || child == "dt" || child == "li") return false;
  if (p == "nobr" && child == "nobr") return false;
  if (isOneOf(p, {"td", "th"}) && isOneOf(child, kTableParts)) return false;
  return true;
}

bool Editor::isAllowedIn(const Node* child, const Node* parent) const {
  if (!child || !parent) return false;
  if (const dom::Text* t = asText(child)) {
    return !isOne(parent, {"colgroup", "table", "tbody", "tfoot", "thead", "tr"}) || isSpaceOnly(t->data);
  }
  if (isOne(parent, {"script", "style", "plaintext", "xmp"})) return false;
  const std::string_view name = htmlName(child);
  if (name.empty()) return asElement(child) || child->type() == NodeType::Comment || child->type() == NodeType::ProcessingInstruction;
  return isAllowed(name, parent);
}

// As if the parent were on its own.
bool Editor::isAllowedIn(const Node* child, std::string_view parent) const { return isAllowedIn(child, &document_.createElement(parent)); }

// ---- Moving ----

void Editor::put(Node& n) {
  Position at = start();
  const bool wasCollapsed = range_->isCollapsed();
  if (dom::Text* t = asText(at.node)) {
    if (!t->parent()) return;
    if (at.offset == 0) {
      at = before(*t);
    } else {
      if (at.offset < lengthOf(*t)) t->split(dom::byteOffset(at));
      at = after(*t);
    }
  }
  const auto count = n.type() == NodeType::DocumentFragment ? lengthOf(n) : 1;
  const Position from = start();
  at.node->insertBefore(n, childAt(at));
  if (wasCollapsed) select(from, {at.node, at.offset + count});
}

void Editor::move(Node& n, Node& parent, Node* next) { document_.moveKeepingRanges(n, parent, next); }

void Editor::removeUnwrapped(Node& n) {
  if (!n.parent()) return;
  while (Node* child = n.firstChild()) move(*child, *n.parent(), &n);
  n.remove();
}

Node* Editor::rename(Node* n, std::string_view name) {
  Element* const e = asElement(n);
  if (!e || !e->parent() || e->isHtml(name)) return n;
  Element& other = create(name);
  e->parent()->insertBefore(other, e);
  for (const dom::Attribute& a : std::vector<dom::Attribute>(e->attributes())) {
    const bool isFromScript = std::exchange(document_.isStyleFromScript, true);
    other.setAttribute(a);
    document_.isStyleFromScript = isFromScript;
  }
  while (Node* child = e->firstChild()) move(*child, other, nullptr);
  e->remove();
  return &other;
}

void Editor::removeBreaksBefore(Node& n) {
  Node* at = n.previousSibling();
  if (!at) return;
  while (at->lastChild()) at = at->lastChild();
  while (at && at != n.parent() && isInvisible(at) && !isExtraBreak(at)) at = at->previous(nullptr);
  if (at && dom::isInEditing(at) && isExtraBreak(at)) at->remove();
}

void Editor::removeBreaksAtEnd(Node& n) {
  Node* at = &n;
  while (at->lastChild()) at = at->lastChild();
  while (at && at != &n && isInvisible(at) && !isExtraBreak(at)) at = at->previous(nullptr);
  if (!at || !dom::isInEditing(at) || !isExtraBreak(at)) return;
  while (dom::isInEditing(at->parent()) && isInvisible(at->parent())) at = at->parent();
  at->remove();
}

Node* Editor::wrap(Nodes nodes, const Test& isGoodSibling, const std::function<Node*()>& make) {
  if (nodes.empty() || !nodes[0]->parent()) return nullptr;
  if (std::all_of(nodes.begin(), nodes.end(), [&](Node* n) { return isInvisible(n); }) &&
      std::none_of(nodes.begin(), nodes.end(), [](Node* n) { return isOne(n, {"br"}); })) {
    return nullptr;
  }
  if (Node* last = nodes.back(); isInline(last) && !isOne(last, {"br"}) && isOne(last->nextSibling(), {"br"})) nodes.push_back(last->nextSibling());
  while (isInvisible(nodes.front()->previousSibling())) nodes.insert(nodes.begin(), nodes.front()->previousSibling());
  while (isInvisible(nodes.back()->nextSibling())) nodes.push_back(nodes.back()->nextSibling());
  const auto isGood = [&](Node* n) { return dom::isInEditing(n) && isGoodSibling && isGoodSibling(n); };
  Node* parent = nullptr;
  if (isGood(nodes.front()->previousSibling())) {
    parent = nodes.front()->previousSibling();
  } else if (isGood(nodes.back()->nextSibling())) {
    parent = nodes.back()->nextSibling();
  } else if (make) {
    parent = make();
  }
  Node* const around = nodes.front()->parent();
  if (!parent || !around || parent->contains(*around)) return nullptr;
  if (!parent->parent()) {
    around->insertBefore(*parent, nodes.front());
    const Position at = before(*parent);
    Position a = start(), b = end();
    if (a == at) ++a.offset;
    if (b == at) ++b.offset;
    select(a, b);
  }
  const auto firstVisible = [&](Nodes list, bool isLast) -> Node* {
    if (isLast) std::reverse(list.begin(), list.end());
    const auto it = std::find_if(list.begin(), list.end(), [&](Node* n) { return isVisible(n); });
    return it == list.end() ? nullptr : *it;
  };
  if (parent->precedes(*nodes.front())) {
    if (isBlock(parent) && isInline(firstVisible(childrenOf(*parent), true)) && isInline(firstVisible(nodes, false)) && !isOne(parent->lastChild(), {"br"})) {
      parent->append(create("br"));
    }
    for (Node* n : nodes) move(*n, *parent, nullptr);
  } else {
    if (isBlock(parent) && isInline(firstVisible(childrenOf(*parent), false)) && isInline(firstVisible(nodes, true)) && !isOne(nodes.back(), {"br"})) {
      parent->insertBefore(create("br"), parent->firstChild());
    }
    for (auto it = nodes.rbegin(); it != nodes.rend(); ++it) move(**it, *parent, parent->firstChild());
  }
  if (dom::isInEditing(around) && !around->firstChild()) around->remove();
  if (Node* next = parent->nextSibling(); isGood(next)) {
    if (isBlock(parent) && isInline(parent->lastChild()) && isInline(next->firstChild()) && !isOne(parent->lastChild(), {"br"})) {
      parent->append(create("br"));
    }
    while (Node* child = next->firstChild()) move(*child, *parent, nullptr);
    next->remove();
  }
  removeBreaksBefore(*parent);
  removeBreaksAtEnd(*parent);
  return parent;
}

void Editor::fixAncestors(Node* n) {
  if (!n || !dom::isInEditing(n)) return;
  const auto hasPlace = [&](Node* node) {
    for (Node* p = node->parent(); p; p = p->parent()) {
      if (isSameHost(node, p) && isAllowedIn(node, p)) return true;
    }
    return false;
  };
  if (!hasPlace(n)) {
    if (isOne(n, {"dd", "dt"})) {
      wrap({n}, [](Node* s) { return isOne(s, {"dl"}) && asElement(s)->attributes().empty(); }, [&] { return &create("dl"); });
      return;
    }
    if (!isAllowed("p", dom::editingHostOf(n)) || !isParagraphBreaker(n)) return;
    n = rename(n, memory_.separator);
    if (hasPlace(n)) fixAncestors(n);
    for (Node* child : childrenOf(*n)) {
      if (!isParagraphBreaker(child)) continue;
      const auto values = record({child});
      splitParent({child});
      restore(values);
    }
    return;
  }
  const auto values = record({n});
  while (n->parent() && !isAllowedIn(n, n->parent())) {
    Node* const from = n->parent();
    splitParent({n});
    if (n->parent() == from) break;
  }
  restore(values);
}

void Editor::splitParent(Nodes nodes) {
  if (nodes.empty()) return;
  Node* const parent = nodes[0]->parent();
  if (!parent || !dom::isInEditing(parent) || !parent->parent()) return;
  const auto has = [&](Node* n) { return std::find(nodes.begin(), nodes.end(), n) != nodes.end(); };
  const bool hasFirst = has(parent->firstChild()), hasLast = has(parent->lastChild());
  if (hasFirst) removeBreaksBefore(*parent);
  const bool wasAfterBreak = hasFirst && followsBreak(parent), wasBeforeBreak = hasLast && precedesBreak(parent);
  Node& last = *nodes.back();
  const auto endWithBreak = [&] {
    if (wasBeforeBreak && last.parent() && !precedesBreak(&last)) last.parent()->insertBefore(create("br"), last.nextSibling());
  };
  if (!hasFirst && hasLast) {
    for (auto it = nodes.rbegin(); it != nodes.rend(); ++it) move(**it, *parent->parent(), parent->nextSibling());
    endWithBreak();
    removeBreaksAtEnd(*parent);
    return;
  }
  if (!hasFirst) {
    Node& copy = parent->clone(document_, false);
    asElement(parent)->removeAttribute("id");
    parent->parent()->insertBefore(copy, parent);
    while (nodes[0]->previousSibling()) move(*parent->firstChild(), copy, nullptr);
  }
  for (Node* n : nodes) move(*n, *parent->parent(), parent);
  if (wasAfterBreak && !followsBreak(nodes[0])) nodes[0]->parent()->insertBefore(create("br"), nodes[0]);
  if (isInline(&last) && !isOne(&last, {"br"}) && isOne(parent->firstChild(), {"br"}) && isBlock(parent)) parent->firstChild()->remove();
  if (!parent->firstChild()) {
    parent->remove();
    endWithBreak();
  } else {
    removeBreaksBefore(*parent);
  }
  if (last.parent() && !last.nextSibling()) removeBreaksAtEnd(*last.parent());
}

void Editor::unwrap(Node& n) {
  if (n.firstChild()) {
    splitParent(childrenOf(n));
  } else {
    n.remove();
  }
}

}  // namespace twb::bindings
