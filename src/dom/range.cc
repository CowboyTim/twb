#include "dom/range.h"

#include <algorithm>
#include <utility>

#include "base/log.h"
#include "base/strings.h"

namespace twb::dom {

uint32_t indexOf(const Node& child) {
  uint32_t out = 0;
  for (const Node* n = child.previousSibling(); n; n = n->previousSibling()) ++out;
  return out;
}

uint32_t lengthOf(const Node& n) {
  if (const std::string* data = n.characterData()) return static_cast<uint32_t>(utf16Length(*data));
  uint32_t out = 0;
  for (const Node* c = n.firstChild(); c; c = c->nextSibling()) ++out;
  return out;
}

size_t byteOffset(const Position& p) { return toByteOffset(*p.node->characterData(), p.offset); }

int compare(const Position& a, const Position& b) {
  if (a.node == b.node) return a.offset < b.offset ? -1 : a.offset > b.offset ? 1 : 0;
  // Whether `outer`, which is around the other node, comes after it.
  const auto isAfter = [](const Position& outer, const Node& inner) {
    const Node* child = &inner;
    while (child->parent() != outer.node) child = child->parent();
    return indexOf(*child) < outer.offset;
  };
  if (a.node->contains(*b.node)) return isAfter(a, *b.node) ? 1 : -1;
  if (b.node->contains(*a.node)) return isAfter(b, *a.node) ? -1 : 1;
  return a.node->precedes(*b.node) ? -1 : 1;
}

namespace {

// It and where the hosts around it are, from the innermost.
std::vector<Position> levelsOf(const Position& p) {
  std::vector<Position> out{p};
  while (const DocumentFragment* f = asShadowRoot(&out.back().node->root())) out.push_back({f->host(), 0});
  return out;
}

}  // namespace

int compareShown(const Position& a, const Position& b) {
  const auto x = levelsOf(a), y = levelsOf(b);
  size_t i = x.size() - 1, k = y.size() - 1;
  while (i > 0 && k > 0 && &x[i - 1].node->root() == &y[k - 1].node->root()) {
    --i;
    --k;
  }
  if (const int c = compare(x[i], y[k])) return c;
  return i > 0 ? 1 : k > 0 ? -1 : 0;  // the shadow tree comes after the start of its host
}

void eachBetween(const Position& from, const Position& to, const std::function<void(Node&)>& visit) {
  if (!from.node || !to.node) return;
  const auto childAt = [](const Position& p) {
    Node* n = p.node->characterData() ? nullptr : p.node->firstChild();
    for (uint32_t i = 0; n && i < p.offset; ++i) n = n->nextSibling();
    return n;
  };
  // The first node that comes after the end, or null.
  const auto after = [](const Node& n) -> Node* {
    for (const Node* p = &n; p; p = p->parentOrHost()) {
      if (p->nextSibling()) return p->nextSibling();
      if (const DocumentFragment* f = asShadowRoot(p); f && f->host()->firstChild()) return f->host()->firstChild();
    }
    return nullptr;
  };
  Node* first = childAt(from);
  if (!first) first = from.node->characterData() || !from.node->firstChild() ? from.node : after(*from.node->lastChild());
  Node* last = childAt(to);
  if (!last) last = after(*to.node);
  for (Node* n = first; n && n != last; n = n->nextWithShadows(nullptr)) visit(*n);
}

Between nodesBetween(const Position& from, const Position& to) {
  Between out;
  eachBetween(from, to, [&](Node& n) {
    const std::string* const data = n.characterData();
    if (!data) return static_cast<void>(out.try_emplace(&n));
    const size_t a = &n == from.node ? byteOffset(from) : 0, b = &n == to.node ? byteOffset(to) : data->size();
    if (a < b) out.try_emplace(&n, a, b);
  });
  return out;
}

// ---- LiveRange ----

LiveRange::LiveRange(Document& d) {
  moveTo(&d);
  start_ = end_ = {&d, 0};
}

LiveRange::~LiveRange() { moveTo(nullptr); }

void LiveRange::moveTo(Document* d) {
  if (document_ == d) return;
  if (document_) std::erase(document_->ranges_, this);
  document_ = d;
  if (d) d->ranges_.push_back(this);
}

void LiveRange::set(const Position& start, const Position& end) {
  if (start == start_ && end == end_) return;
  moveTo(&start.node->document());
  start_ = start;
  end_ = end;
  if (selection_) selection_->moved();
}

// ---- Selection ----

Selection::~Selection() {
  if (range_) range_->selection_ = nullptr;
  for (const auto& r : shown_) {
    if (r) r->selection_ = nullptr;
  }
}

void Selection::changed() {
  ++version_;
  if (onChange) onChange();
}

void Selection::take(std::shared_ptr<LiveRange> range, bool isBackwards) {
  if (range == range_ && !shown_[0] && (!range || isBackwards == isBackwards_)) return;
  if (range_) range_->selection_ = nullptr;
  shown_[0].reset();
  shown_[1].reset();
  range_ = std::move(range);
  if (range_) range_->selection_ = this;
  isBackwards_ = range_ && isBackwards;
  changed();
}

void Selection::set(const Position& anchor, const Position& focus) {
  const bool isBackwards = compareShown(anchor, focus) > 0;
  const Position &start = isBackwards ? focus : anchor, &end = isBackwards ? anchor : focus;
  const bool isSame = range_ && start == shownStart() && end == shownEnd() && isBackwards == isBackwards_;
  // Where the outermost host is, for one in a shadow tree.
  bool isInShadow = false;
  const auto outside = [&](const Position& p) {
    const Position top = levelsOf(p).back();
    if (top.node == p.node || !top.node->parent()) return p;
    isInShadow = true;
    return Position{top.node->parent(), indexOf(*top.node)};
  };
  auto next = std::make_shared<LiveRange>(document_);
  next->set(outside(start), outside(end));
  if (range_) range_->selection_ = nullptr;
  shown_[0].reset();
  shown_[1].reset();
  range_ = std::move(next);
  range_->selection_ = this;
  isBackwards_ = isBackwards;
  if (isInShadow) {
    for (const int i : {0, 1}) {
      const Position& p = i == 0 ? start : end;
      shown_[i] = std::make_unique<LiveRange>(document_);
      shown_[i]->set(p, p);
      shown_[i]->selection_ = this;
    }
  }
  if (!isSame) changed();
}

void Selection::moved() {
  const auto isHere = [&](const LiveRange& r) { return r.start().node && r.start().node->isConnected() && &r.start().node->document() == &document_; };
  if (range_ && (!isHere(*range_) || &range_->start().node->root() != &document_)) {
    range_->selection_ = nullptr;
    range_.reset();
    shown_[0].reset();
    shown_[1].reset();
    isBackwards_ = false;
  } else if (shown_[0] && (!isHere(*shown_[0]) || !isHere(*shown_[1]) || compareShown(shown_[0]->start(), shown_[1]->start()) > 0)) {
    shown_[0].reset();
    shown_[1].reset();
  }
  changed();
}

// ---- What changes do to them ----

void Document::moveRanges(Node& parent, size_t added, std::span<Node* const> removed, const Node* previous) {
  const uint32_t at = previous ? indexOf(*previous) + 1 : 0;
  const auto gone = static_cast<uint32_t>(removed.size()), come = static_cast<uint32_t>(added);
  std::vector<Selection*> moved;
  for (LiveRange* const r : ranges_) {
    bool isMoved = false;
    for (Position* p : {&r->start_, &r->end_}) {
      if (p->node == &parent) {
        if (p->offset <= at) continue;
        const uint32_t next = std::max(at, p->offset - std::min(p->offset, gone));
        const uint32_t to = next > at ? next + come : at;
        isMoved |= to != p->offset;
        p->offset = to;
      } else if (gone > 0 && std::find(removed.begin(), removed.end(), &p->node->root()) != removed.end()) {
        *p = {&parent, at};
        isMoved = true;
      }
    }
    if (isMoved && r->selection_ && std::find(moved.begin(), moved.end(), r->selection_) == moved.end()) moved.push_back(r->selection_);
  }
  for (Selection* s : moved) s->moved();
}

void Document::textChanged(Node& text, const std::string& old, size_t at, size_t removed, size_t added) {
  if (std::none_of(ranges_.begin(), ranges_.end(), [&](const LiveRange* r) { return r->start_.node == &text || r->end_.node == &text; })) return;
  const std::string_view before = old, now = *text.characterData();
  const auto from = static_cast<uint32_t>(utf16Length(before.substr(0, at)));
  const auto gone = static_cast<uint32_t>(utf16Length(before.substr(at, removed))), come = static_cast<uint32_t>(utf16Length(now.substr(at, added)));
  std::vector<Selection*> moved;
  for (LiveRange* const r : ranges_) {
    bool isMoved = false;
    for (Position* p : {&r->start_, &r->end_}) {
      if (p->node != &text || p->offset <= from) continue;
      const uint32_t to = p->offset <= from + gone ? from : p->offset - gone + come;
      isMoved |= to != p->offset;
      p->offset = to;
    }
    if (isMoved && r->selection_ && std::find(moved.begin(), moved.end(), r->selection_) == moved.end()) moved.push_back(r->selection_);
  }
  for (Selection* s : moved) s->moved();
}

// What was in the second text, from there on, is now in the first, or the other way round.
void Document::moveRangesBetween(Node& from, uint32_t fromOffset, Node& to, uint32_t toOffset, bool includesStart) {
  for (LiveRange* const r : ranges_) {
    for (Position* p : {&r->start_, &r->end_}) {
      if (p->node == &from && (p->offset > fromOffset || (includesStart && p->offset == fromOffset))) *p = {&to, p->offset - fromOffset + toOffset};
    }
  }
}

void Document::movePosition(const Position& from, const Position& to) {
  for (LiveRange* const r : ranges_) {
    for (Position* p : {&r->start_, &r->end_}) {
      if (*p == from) *p = to;
    }
  }
}

void Document::moveKeepingRanges(Node& node, Node& parent, Node* before) {
  if (before == &node) before = node.nextSibling();
  Node* const old = node.parent();
  if (!old) {
    parent.insertBefore(node, before);
    return;
  }
  // Without the node, as if it had been taken out already.
  const uint32_t from = indexOf(node), gap = before ? indexOf(*before) : lengthOf(parent);
  const uint32_t to = old == &parent && gap > from ? gap - 1 : gap;
  std::vector<std::pair<LiveRange*, std::pair<Position, Position>>> after;
  for (LiveRange* const r : ranges_) {
    const auto moved = [&](Position p) {
      if (p.node == old && (p.offset == from || p.offset == from + 1)) return Position{&parent, to + p.offset - from};
      if (p.node == old && p.offset > from) --p.offset;
      if (p.node == &parent && p.offset > to) ++p.offset;
      return p;
    };
    after.emplace_back(r, std::pair(moved(r->start_), moved(r->end_)));
  }
  parent.insertBefore(node, before);
  for (const auto& [r, positions] : after) {
    if (std::find(ranges_.begin(), ranges_.end(), r) == ranges_.end()) continue;
    const auto& [a, b] = positions;
    if (&a.node->root() != &b.node->root() || a.offset > lengthOf(*a.node) || b.offset > lengthOf(*b.node)) continue;
    if (compare(a, b) <= 0) r->set(a, b);
  }
}

Text& Text::split(size_t at) {
  Document& d = document();
  Text& t = d.createText(data.substr(at));
  if (parent()) {
    Node& around = *parent();
    around.insertBefore(t, nextSibling());
    d.moveRangesBetween(*this, static_cast<uint32_t>(utf16Length(std::string_view(data).substr(0, at))), t, 0, false);
    // Right after this text is now after both.
    if (!d.ranges_.empty()) d.movePosition({&around, indexOf(t)}, {&around, indexOf(t) + 1});
  }
  replaceData(at, data.size() - at, {});
  return t;
}

void Node::normalize() {
  for (Node* n = next(this); n;) {
    Node* following = n->next(this);
    if (Text* t = asText(n); t && !t->isCData) {
      if (t->data.empty()) {
        t->remove();
        n = following;
        continue;
      }
      std::string more;
      for (const Node* s = t->nextSibling(); asText(s) && !asText(s)->isCData; s = s->nextSibling()) more += asText(s)->data;
      auto length = static_cast<uint32_t>(utf16Length(t->data));
      if (!more.empty()) t->replaceData(t->data.size(), 0, more);
      for (Text* s; (s = asText(t->nextSibling())) && !s->isCData;) {
        if (!document_->ranges_.empty()) {
          document_->moveRangesBetween(*s, 0, *t, length, true);
          document_->movePosition({s->parent(), indexOf(*s)}, {t, length});
        }
        length += static_cast<uint32_t>(utf16Length(s->data));
        following = s->next(this);
        s->remove();
      }
    }
    n = following;
  }
}

}  // namespace twb::dom
