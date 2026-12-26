#include "bindings/range.h"

#include <algorithm>
#include <array>

#include "bindings/custom_elements.h"
#include "bindings/glue.h"
#include "bindings/node_util.h"
#include "bindings/streams.h"

namespace twb::bindings {

using namespace js;
using dom::Element;
using dom::Node;
using dom::NodeType;
using dom::Position;

void Range::trace(Tracer& t) {
  Wrapper::trace(t);
  if (const Node* n = range->start().node) NodeWrapper::traceFrom(t, const_cast<Node&>(*n));
}

Range* wrap(Context& c, const std::shared_ptr<dom::LiveRange>& range) {
  if (range->wrapper) return static_cast<Range*>(range->wrapper);
  c.wrap(*range->start().node);
  return c.make<Range>(Id::Range, range);
}

StaticRange* staticRange(Context& c, const Position& start, const Position& end) {
  NodeWrapper* const s = c.wrap(*start.node);
  NodeWrapper* const e = c.wrap(*end.node);
  return c.make<StaticRange>(Id::StaticRange, s, start.offset, e, end.offset);
}

Node* AbstractRange_startContainer(Context&, AbstractRange& self) { return self.start().node; }
uint32_t AbstractRange_startOffset(Context&, AbstractRange& self) { return self.start().offset; }
Node* AbstractRange_endContainer(Context&, AbstractRange& self) { return self.end().node; }
uint32_t AbstractRange_endOffset(Context&, AbstractRange& self) { return self.end().offset; }
bool AbstractRange_collapsed(Context&, AbstractRange& self) { return self.start() == self.end(); }

StaticRange* StaticRange_new(Context& c, Value init) {
  VM& vm = c.vm();
  if (!isDictionary(vm, init, "the range")) return nullptr;
  Position ends[2];
  // In alphabetical order.
  for (const int i : {1, 0}) {
    const char* const node = i ? "endContainer" : "startContainer";
    TRY(const Value n, member(vm, init, node));
    ends[i].node = objectOf<Node>(c, n, Id::Node);
    if (!ends[i].node) {
      if (native(c, n, Id::Attr)) return c.throwDom("InvalidNodeTypeError", "a range cannot be in an attribute");
      return vm.throwTypeError(std::string("'") + node + "' is not a node");
    }
    TRY(const Value offset, member(vm, init, i ? "endOffset" : "startOffset"));
    if (offset.isUndefined()) return vm.throwTypeError("an offset is missing");
    TRY(ends[i].offset, toUnsignedLong(vm, offset));
  }
  for (const Position& p : ends) {
    if (p.node->type() == NodeType::DocumentType) return c.throwDom("InvalidNodeTypeError", "a range cannot be in a doctype");
  }
  return staticRange(c, ends[0], ends[1]);
}

// ---- Range ----

namespace {

Position before(const Node& n) { return {n.parent(), dom::indexOf(n)}; }
Position after(const Node& n) { return {n.parent(), dom::indexOf(n) + 1}; }

Node* childAt(const Position& p) {
  Node* n = p.node->characterData() ? nullptr : p.node->firstChild();
  for (uint32_t i = 0; n && i < p.offset; ++i) n = n->nextSibling();
  return n;
}

bool isValid(Context& c, const Position& p) {
  if (p.node->type() == NodeType::DocumentType) return c.throwDom("InvalidNodeTypeError", "a range cannot be in a doctype"), false;
  if (p.offset > dom::lengthOf(*p.node)) return c.throwDom("IndexSizeError", "the offset is beyond the end"), false;
  return true;
}
bool hasParent(Context& c, const Node& n) {
  return n.parent() || (c.throwDom("InvalidNodeTypeError", "the node has no parent"), false);
}

void setTo(Context& c, Range& r, const Position& start, const Position& end) {
  c.wrap(*start.node);
  r.range->set(start, end);
}
void setStartTo(Context& c, Range& r, const Position& p) {
  const bool fits = &p.node->root() == &r.end().node->root() && dom::compare(p, r.end()) <= 0;
  setTo(c, r, p, fits ? r.end() : p);
}
void setEndTo(Context& c, Range& r, const Position& p) {
  const bool fits = &p.node->root() == &r.start().node->root() && dom::compare(p, r.start()) >= 0;
  setTo(c, r, fits ? r.start() : p, p);
}

Node& commonAncestor(const Position& a, const Position& b) {
  Node* n = a.node;
  while (!n->contains(*b.node)) n = n->parent();
  return *n;
}

// The child of `around` that this node is in.
Node* childWith(const Node& around, Node* inner) {
  while (inner->parent() != &around) inner = inner->parent();
  return inner;
}

// What of a range is in the common ancestor of its ends.
struct Parts {
  Node *first = nullptr, *last = nullptr;  // that are partly in it
  std::vector<Node*> whole;
};
Parts partsOf(const Position& start, const Position& end) {
  Node& around = commonAncestor(start, end);
  Parts out;
  if (start.node != &around) out.first = childWith(around, start.node);
  if (end.node != &around) out.last = childWith(around, end.node);
  Node* const from = out.first ? out.first->nextSibling() : childAt(start);
  Node* const to = out.last ? out.last : childAt(end);
  for (Node* n = from; n && n != to; n = n->nextSibling()) out.whole.push_back(n);
  return out;
}

// Where the range is once its contents are gone.
Position afterRemoval(const Position& start, const Position& end) {
  if (start.node->contains(*end.node)) return start;
  const Node* n = start.node;
  while (!n->parent()->contains(*end.node)) n = n->parent();
  return after(*n);
}

void removeText(const Position& from, uint32_t to) {
  const size_t a = dom::byteOffset(from), b = dom::byteOffset({from.node, to});
  from.node->replaceData(a, b - a, {});
}

void remove(Range& r) {
  const Position start = r.start(), end = r.end();
  if (start == end) return;
  if (start.node == end.node && start.node->characterData()) return removeText(start, end.offset);
  const Position rest = afterRemoval(start, end);
  // Those in the range whose parents are not.
  std::vector<Node*> gone;
  const Parts parts = partsOf(start, end);
  for (Node* n = parts.first; n && !n->characterData();) {
    Node* const inner = n == start.node ? nullptr : childWith(*n, start.node);
    for (Node* s = inner ? inner->nextSibling() : childAt(start); s; s = s->nextSibling()) gone.push_back(s);
    n = inner;
  }
  gone.insert(gone.end(), parts.whole.begin(), parts.whole.end());
  for (Node* n = parts.last; n && !n->characterData();) {
    Node* const inner = n == end.node ? nullptr : childWith(*n, end.node);
    Node* const to = inner ? inner : childAt(end);
    for (Node* s = n->firstChild(); s != to; s = s->nextSibling()) gone.push_back(s);
    n = inner;
  }
  if (start.node->characterData()) removeText(start, dom::lengthOf(*start.node));
  for (Node* n : gone) n->remove();
  if (end.node->characterData()) removeText({end.node, 0}, end.offset);
  r.range->set(rest, rest);
}

dom::DocumentFragment* take(Context& c, Range& r, bool isCopy) {
  const Position start = r.start(), end = r.end();
  dom::Document& d = start.node->document();
  dom::DocumentFragment& out = d.createFragment();
  if (start == end) return &out;
  const auto takeText = [&](Node& into, const Position& from, uint32_t to) {
    Node& copy = from.node->clone(d, false);
    const size_t a = dom::byteOffset(from), b = dom::byteOffset({from.node, to});
    copy.setCharacterData(from.node->characterData()->substr(a, b - a));
    into.append(copy);
    if (!isCopy) removeText(from, to);
  };
  if (start.node == end.node && start.node->characterData()) {
    takeText(out, start, end.offset);
    return &out;
  }
  const Parts parts = partsOf(start, end);
  if (std::any_of(parts.whole.begin(), parts.whole.end(), [](const Node* n) { return n->type() == NodeType::DocumentType; })) {
    return c.throwDom("HierarchyRequestError", "a doctype cannot be in a fragment");
  }
  const Position rest = isCopy ? start : afterRemoval(start, end);
  const auto takeAll = [&](Node& into, Node* from, const Node* to) {
    while (from && from != to) {
      Node* const following = from->nextSibling();
      into.append(isCopy ? from->clone(d, true) : *from);
      from = following;
    }
  };
  // Not by recursion, as trees may be deep.
  std::vector<std::pair<Node*, Node*>> pending;  // copies, and the first child that they still get
  Node* into = &out;
  for (Node* n = parts.first; n;) {
    if (n->characterData()) {
      takeText(*into, start, dom::lengthOf(*n));
      break;
    }
    Node& copy = n->clone(d, false);
    into->append(copy);
    into = &copy;
    Node* const inner = n == start.node ? nullptr : childWith(*n, start.node);
    pending.emplace_back(&copy, inner ? inner->nextSibling() : childAt(start));
    n = inner;
  }
  for (size_t i = pending.size(); i-- > 0;) takeAll(*pending[i].first, pending[i].second, nullptr);
  for (Node* n : parts.whole) out.append(isCopy ? n->clone(d, true) : *n);
  into = &out;
  for (Node* n = parts.last; n;) {
    if (n->characterData()) {
      takeText(*into, {n, 0}, end.offset);
      break;
    }
    Node& copy = n->clone(d, false);
    into->append(copy);
    into = &copy;
    Node* const inner = n == end.node ? nullptr : childWith(*n, end.node);
    takeAll(copy, n->firstChild(), inner ? inner : childAt(end));
    n = inner;
  }
  if (!isCopy) r.range->set(rest, rest);
  if (!start.node->isInTemplate()) c.customReactions().upgradeWithin(out);
  return &out;
}

bool insertInto(Context& c, Range& r, Node& node) {
  const Position start = r.start();
  dom::Text* const text = dom::asText(start.node);
  if (start.node == &node || (text ? !text->parent() : start.node->characterData() != nullptr)) {
    return c.throwDom("HierarchyRequestError", "nothing can be put there"), false;
  }
  Node* reference = text ? text : childAt(start);
  Node& parent = reference ? *reference->parent() : *start.node;
  if (!checkInsertion(c, parent, node, reference, false)) return false;
  if (text) reference = &text->split(dom::byteOffset(start));
  if (reference == &node) reference = node.nextSibling();
  node.remove();
  const uint32_t offset = (reference ? dom::indexOf(*reference) : dom::lengthOf(parent)) + (node.type() == NodeType::DocumentFragment ? dom::lengthOf(node) : 1);
  const bool wasCollapsed = r.range->isCollapsed();
  if (!insert(c, parent, node, reference)) return false;
  if (wasCollapsed) setEndTo(c, r, {&parent, offset});
  return true;
}

}  // namespace

Range* Range_new(Context& c) { return Document_createRange(c, c.document()); }
Range* Document_createRange(Context& c, dom::Document& self) { return wrap(c, std::make_shared<dom::LiveRange>(self)); }

Node* Range_commonAncestorContainer(Context&, Range& self) { return &commonAncestor(self.start(), self.end()); }
void Range_setStart(Context& c, Range& self, Node* node, uint32_t offset) {
  if (isValid(c, {node, offset})) setStartTo(c, self, {node, offset});
}
void Range_setEnd(Context& c, Range& self, Node* node, uint32_t offset) {
  if (isValid(c, {node, offset})) setEndTo(c, self, {node, offset});
}
void Range_setStartBefore(Context& c, Range& self, Node* node) {
  if (hasParent(c, *node)) setStartTo(c, self, before(*node));
}
void Range_setStartAfter(Context& c, Range& self, Node* node) {
  if (hasParent(c, *node)) setStartTo(c, self, after(*node));
}
void Range_setEndBefore(Context& c, Range& self, Node* node) {
  if (hasParent(c, *node)) setEndTo(c, self, before(*node));
}
void Range_setEndAfter(Context& c, Range& self, Node* node) {
  if (hasParent(c, *node)) setEndTo(c, self, after(*node));
}
void Range_collapse(Context&, Range& self, bool toStart) {
  const Position p = toStart ? self.start() : self.end();
  self.range->set(p, p);
}
void Range_selectNode(Context& c, Range& self, Node* node) {
  if (hasParent(c, *node)) setTo(c, self, before(*node), after(*node));
}
void Range_selectNodeContents(Context& c, Range& self, Node* node) {
  if (isValid(c, {node, 0})) setTo(c, self, {node, 0}, {node, dom::lengthOf(*node)});
}
int32_t Range_compareBoundaryPoints(Context& c, Range& self, uint32_t how, Range* other) {
  if (how > 3) return c.throwDom("NotSupportedError", "there are four ways to compare ranges");
  if (&self.start().node->root() != &other->start().node->root()) return c.throwDom("WrongDocumentError", "the ranges are in different trees");
  const Position mine = how == 0 || how == 3 ? self.start() : self.end();
  const Position theirs = how == 0 || how == 1 ? other->start() : other->end();
  return dom::compare(mine, theirs);
}
void Range_deleteContents(Context&, Range& self) { remove(self); }
dom::DocumentFragment* Range_extractContents(Context& c, Range& self) { return take(c, self, false); }
dom::DocumentFragment* Range_cloneContents(Context& c, Range& self) { return take(c, self, true); }
void Range_insertNode(Context& c, Range& self, Node* node) { insertInto(c, self, *node); }
void Range_surroundContents(Context& c, Range& self, Node* around) {
  const auto partOf = [](Node* n) { return dom::asText(n) ? n->parent() : n; };
  if (partOf(self.start().node) != partOf(self.end().node)) return domError(c, "InvalidStateError", "a node is only partly in the range");
  if (around->type() == NodeType::Document || around->type() == NodeType::DocumentType || around->type() == NodeType::DocumentFragment) {
    return domError(c, "InvalidNodeTypeError", "this cannot be put around anything");
  }
  dom::DocumentFragment* const contents = take(c, self, false);
  if (!contents) return;
  if (around->firstChild()) around->replaceChildren(nullptr);
  if (!insertInto(c, self, *around) || !insert(c, *around, *contents, nullptr)) return;
  Range_selectNode(c, self, around);
}
Range* Range_cloneRange(Context& c, Range& self) {
  auto copy = std::make_shared<dom::LiveRange>(self.start().node->document());
  copy->set(self.start(), self.end());
  return wrap(c, copy);
}
void Range_detach(Context&, Range&) {}
bool Range_isPointInRange(Context& c, Range& self, Node* node, uint32_t offset) {
  if (&node->root() != &self.start().node->root() || !isValid(c, {node, offset})) return false;
  return dom::compare({node, offset}, self.start()) >= 0 && dom::compare({node, offset}, self.end()) <= 0;
}
int32_t Range_comparePoint(Context& c, Range& self, Node* node, uint32_t offset) {
  if (&node->root() != &self.start().node->root()) return c.throwDom("WrongDocumentError", "the node is in another tree");
  if (!isValid(c, {node, offset})) return 0;
  return dom::compare({node, offset}, self.start()) < 0 ? -1 : dom::compare({node, offset}, self.end()) > 0 ? 1 : 0;
}
bool Range_intersectsNode(Context&, Range& self, Node* node) {
  if (&node->root() != &self.start().node->root()) return false;
  return !node->parent() || (dom::compare(before(*node), self.end()) < 0 && dom::compare(after(*node), self.start()) > 0);
}
std::string Range_toString(Context&, Range& self) {
  const Position start = self.start(), end = self.end();
  if (start.node == end.node && dom::asText(start.node)) {
    const size_t a = dom::byteOffset(start);
    return start.node->characterData()->substr(a, dom::byteOffset(end) - a);
  }
  std::string out;
  if (dom::asText(start.node)) out = start.node->characterData()->substr(dom::byteOffset(start));
  Node* n = childAt(start);
  if (!n) n = start.node->characterData() ? start.node->next(nullptr) : start.node->nextSkippingChildren(nullptr);
  const Node* last = childAt(end);
  if (!last) last = end.node->characterData() ? end.node : end.node->nextSkippingChildren(nullptr);
  for (; n && n != last; n = n->next(nullptr)) {
    if (dom::asText(n)) out += *n->characterData();
  }
  if (dom::asText(end.node)) out += end.node->characterData()->substr(0, dom::byteOffset(end));
  return out;
}
dom::DocumentFragment* Range_createContextualFragment(Context& c, Range& self, const std::string& html) {
  Node* const node = self.start().node;
  Element* around = dom::asElement(node);
  if (!around) around = node->parentElement();
  if (!around || (node->document().isHtml && around->isHtml("html"))) around = &node->document().createElement("body");
  dom::DocumentFragment* const out = parsedIn(c, *around, html);
  for (Node* n = out; n; n = n->next(out)) {
    Element* const e = dom::asElement(n);
    if (e && e->isScript()) e->isAlreadyStarted = e->isParserInserted = false;  // these do run
  }
  return out;
}
RectList* Range_getClientRects(Context& c, Range& self) {
  const auto rects = c.client().rectsBetween(self.start(), self.end());
  auto* const out = c.make<RectList>(Id::DOMRectList);
  for (const gfx::Rect& r : rects) out->rects.push_back(makeRect(c, r));
  return out;
}
DOMRect* Range_getBoundingClientRect(Context& c, Range& self) {
  const auto rects = c.client().rectsBetween(self.start(), self.end());
  gfx::Rect all;
  bool isFirst = true;
  for (const gfx::Rect& r : rects) {
    if (r.w == 0 || r.h == 0) continue;
    if (std::exchange(isFirst, false)) {
      all = r;
      continue;
    }
    const float right = std::max(all.right(), r.right()), bottom = std::max(all.bottom(), r.bottom());
    all.x = std::min(all.x, r.x);
    all.y = std::min(all.y, r.y);
    all.w = right - all.x;
    all.h = bottom - all.y;
  }
  return makeRect(c, isFirst && !rects.empty() ? rects.front() : all);
}

// ---- Selection ----

void SelectionObject::trace(Tracer& t) {
  Wrapper::trace(t);
  if (const auto& r = selection().range(); r && r->wrapper) t.visit(static_cast<Range*>(r->wrapper));
}

SelectionObject* Document_getSelection(Context& c, dom::Document& self) {
  if (&self != &c.document()) return nullptr;
  return c.part(self, "selection", [&] { return c.make<SelectionObject>(Id::Selection, self); });
}
SelectionObject* Window_getSelection(Context& c, EventTarget&) { return Document_getSelection(c, c.document()); }

namespace {

// The shadow roots that a caller knows, from the options it has given.
bool shadowRootsIn(Context& c, Value options, std::vector<const Node*>& out) {
  VM& vm = c.vm();
  TRY(const Value list, member(vm, options, "shadowRoots"));
  return list.isUndefined() || iterate(vm, list, [&](Value one) {
    const Node* const n = objectOf<Node>(c, one, Id::ShadowRoot);
    if (!n) return vm.throwTypeError("this is not a shadow root"), false;
    out.push_back(n);
    return true;
  });
}

// The shadow root that this node is in, unless they know it.
const dom::DocumentFragment* hiddenIn(const Node& n, const std::vector<const Node*>& known) {
  const Node& root = n.root();
  const dom::DocumentFragment* const shadow = dom::asShadowRoot(&root);
  return shadow && std::none_of(known.begin(), known.end(), [&](const Node* k) { return dom::containsWithShadows(root, *k); }) ? shadow : nullptr;
}

bool isIn(const SelectionObject& s, const Node& n) { return &n.document() == &s.document && n.isConnected(); }

}  // namespace

Node* Selection_anchorNode(Context&, SelectionObject& self) { return self.selection().anchor().node; }
uint32_t Selection_anchorOffset(Context&, SelectionObject& self) { return self.selection().anchor().offset; }
Node* Selection_focusNode(Context&, SelectionObject& self) { return self.selection().focus().node; }
uint32_t Selection_focusOffset(Context&, SelectionObject& self) { return self.selection().focus().offset; }
bool Selection_isCollapsed(Context&, SelectionObject& self) { return self.selection().shownStart() == self.selection().shownEnd(); }
uint32_t Selection_rangeCount(Context&, SelectionObject& self) { return self.selection().range() ? 1 : 0; }
std::string Selection_type(Context& c, SelectionObject& self) {
  return !self.selection().range() ? "None" : Selection_isCollapsed(c, self) ? "Caret" : "Range";
}
std::string Selection_direction(Context& c, SelectionObject& self) {
  return !self.selection().range() || Selection_isCollapsed(c, self) ? "none" : self.selection().isBackwards() ? "backward" : "forward";
}
Range* Selection_getRangeAt(Context& c, SelectionObject& self, uint32_t index) {
  if (index > 0 || !self.selection().range()) return c.throwDom("IndexSizeError", "there is no such range");
  return wrap(c, self.selection().range());
}
void Selection_addRange(Context&, SelectionObject& self, Range* range) {
  if (&range->start().node->root() == &self.document && !self.selection().range()) self.selection().take(range->range);
}
void Selection_removeRange(Context& c, SelectionObject& self, Range* range) {
  if (self.selection().range() != range->range) return domError(c, "NotFoundError", "this is not what is selected");
  self.selection().clear();
}
void Selection_removeAllRanges(Context&, SelectionObject& self) { self.selection().clear(); }
void Selection_empty(Context&, SelectionObject& self) { self.selection().clear(); }
Value Selection_getComposedRanges(Context& c, SelectionObject& self, std::span<const Value> options) {
  VM& vm = c.vm();
  std::vector<const Node*> known;
  if (options.size() == 1 && options[0].isObject() && !native(c, options[0], Id::ShadowRoot)) {
    TRY_VOID(shadowRootsIn(c, options[0], known));
  } else {
    // As they were given at first.
    for (const Value v : options) {
      const Node* const n = objectOf<Node>(c, v, Id::ShadowRoot);
      if (n) known.push_back(n);
      if (!n && !v.isNullish()) return vm.throwTypeError("this is not a shadow root");
    }
  }
  const dom::Selection& s = self.selection();
  if (!s.range()) return vm.array();
  const auto seen = [&](Position p, bool isEnd) {
    for (;;) {
      const dom::DocumentFragment* const shadow = hiddenIn(*p.node, known);
      if (!shadow) return p;
      p = isEnd ? after(*shadow->host()) : before(*shadow->host());
    }
  };
  return vm.arrayFrom({toJs(c, staticRange(c, seen(s.shownStart(), false), seen(s.shownEnd(), true)))});
}
void Selection_collapse(Context& c, SelectionObject& self, Node* node, uint32_t offset) {
  if (!node) return self.selection().clear();
  if (isValid(c, {node, offset}) && isIn(self, *node)) self.selection().set({node, offset}, {node, offset});
}
void Selection_setPosition(Context& c, SelectionObject& self, Node* node, uint32_t offset) { Selection_collapse(c, self, node, offset); }
void Selection_collapseToStart(Context& c, SelectionObject& self) {
  if (!self.selection().range()) return domError(c, "InvalidStateError", "nothing is selected");
  self.selection().set(self.selection().shownStart(), self.selection().shownStart());
}
void Selection_collapseToEnd(Context& c, SelectionObject& self) {
  if (!self.selection().range()) return domError(c, "InvalidStateError", "nothing is selected");
  self.selection().set(self.selection().shownEnd(), self.selection().shownEnd());
}
void Selection_extend(Context& c, SelectionObject& self, Node* node, uint32_t offset) {
  if (!isIn(self, *node)) return;
  if (!self.selection().range()) return domError(c, "InvalidStateError", "nothing is selected");
  if (isValid(c, {node, offset})) self.selection().set(self.selection().shownAnchor(), {node, offset});
}
void Selection_setBaseAndExtent(Context& c, SelectionObject& self, Node* anchor, uint32_t anchorOffset, Node* focus, uint32_t focusOffset) {
  if (!isValid(c, {anchor, anchorOffset}) || !isValid(c, {focus, focusOffset})) return;
  if (isIn(self, *anchor) && isIn(self, *focus)) self.selection().set({anchor, anchorOffset}, {focus, focusOffset});
}
void Selection_selectAllChildren(Context& c, SelectionObject& self, Node* node) {
  if (!isValid(c, {node, 0}) || !isIn(self, *node)) return;
  uint32_t count = 0;
  for (const Node* n = node->firstChild(); n; n = n->nextSibling()) ++count;
  self.selection().set({node, 0}, {node, count});
}
void Selection_modify(Context& c, SelectionObject& self, const std::string& alter, const std::string& direction, const std::string& granularity) {
  dom::Selection& s = self.selection();
  const bool extends = equalsIgnoreAsciiCase(alter, "extend");
  if (!s.range() || (!extends && !equalsIgnoreAsciiCase(alter, "move"))) return;
  const std::string to = toAsciiLower(direction);
  if (to != "forward" && to != "backward" && to != "left" && to != "right") return;
  constexpr std::array<std::string_view, 9> kUnits = {"character", "word", "line", "sentence", "paragraph", "lineboundary", "sentenceboundary", "paragraphboundary", "documentboundary"};
  const auto unit = std::find(kUnits.begin(), kUnits.end(), toAsciiLower(granularity));
  if (unit == kUnits.end()) return;
  const bool isForwards = to == "forward" || to == "right";
  const auto kind = static_cast<TextUnit>(unit - kUnits.begin());
  Position from = s.shownFocus();
  if (!extends && !(s.shownStart() == s.shownEnd())) {
    from = isForwards ? s.shownEnd() : s.shownStart();
    if (kind == TextUnit::Character) return s.set(from, from);
  }
  const Position at = c.client().positionBeside(from, kind, isForwards);
  s.set(extends ? s.shownAnchor() : at, at);
}
void Selection_deleteFromDocument(Context& c, SelectionObject& self) {
  if (self.selection().range()) remove(*wrap(c, self.selection().range()));
}
bool Selection_containsNode(Context&, SelectionObject& self, Node* node, bool allowsPart) {
  const auto& r = self.selection().range();
  if (!r || &node->root() != &self.document) return false;
  const Position start{node, 0}, end{node, dom::lengthOf(*node)};
  if (allowsPart) return dom::compare(start, r->end()) < 0 && dom::compare(end, r->start()) > 0;
  return dom::compare(start, r->start()) >= 0 && dom::compare(end, r->end()) <= 0;
}
std::string Selection_toString(Context& c, SelectionObject& self) {
  return self.selection().range() ? c.client().textBetween(self.selection().shownStart(), self.selection().shownEnd()) : "";
}

// ---- Points ----

CaretPosition* Document_caretPositionFromPoint(Context& c, dom::Document& self, double x, double y, Value options) {
  VM& vm = c.vm();
  std::vector<const Node*> known;
  if (options.isObject()) {
    TRY_VOID(shadowRootsIn(c, options, known));
  }
  if (&self != &c.document()) return nullptr;
  Position p = c.client().positionAt(static_cast<float>(x), static_cast<float>(y));
  if (!p.node) return nullptr;
  while (const dom::DocumentFragment* const shadow = hiddenIn(*p.node, known)) p = before(*shadow->host());
  return c.make<CaretPosition>(Id::CaretPosition, c.wrap(*p.node), p.offset);
}
Range* Document_caretRangeFromPoint(Context& c, dom::Document& self, double x, double y) {
  CaretPosition* const p = Document_caretPositionFromPoint(c, self, x, y, {});
  if (!p) return nullptr;
  Range* const out = Document_createRange(c, self);
  setTo(c, *out, {p->node->node, p->offset}, {p->node->node, p->offset});
  return out;
}
Node* CaretPosition_offsetNode(Context&, CaretPosition& self) { return self.node->node; }
uint32_t CaretPosition_offset(Context&, CaretPosition& self) { return self.offset; }
DOMRect* CaretPosition_getClientRect(Context& c, CaretPosition& self) {
  const auto rects = c.client().rectsBetween({self.node->node, self.offset}, {self.node->node, self.offset});
  return rects.empty() ? nullptr : makeRect(c, rects.front());
}

}  // namespace twb::bindings
