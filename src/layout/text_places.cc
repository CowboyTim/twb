// Where the text of the page is, for what users and scripts select.

#include <cmath>
#include <limits>

#include "css/terms.h"
#include "layout/control_text.h"
#include "layout/layout.h"

namespace twb::layout {

using namespace css;
using gfx::Rect;

namespace {

Rect mapped(const Rect& r, const gfx::Transform* t) { return t ? t->boundsOf(r).value_or(r) : r; }

}  // namespace

bool isSelectable(const Box& text) {
  for (const Box* b = &text; b; b = b->parent) {
    if (!b->hasOwnStyle() || isInitial(*b->style, Prop::UserSelect)) continue;
    return !isWord(*b->style, Prop::UserSelect, "none");
  }
  return true;
}

void Layout::indexText() const {
  if (std::exchange(isTextIndexed_, true) || !root_) return;
  index();
  struct Seen {
    bool isFixed = false;
    const gfx::Transform* transform = nullptr;
    Matrix total;
  };
  const std::function<void(const Placed&, Seen)> collect = [&](const Placed& p, Seen seen) {
    const Box& box = *p.box;
    seen.isFixed |= isInViewport(box);
    if (box.isLayer) {
      const Space space = spaceOf(p, seen.total);
      seen.total = space.total;
      if (space.isMoved) {
        transforms_.push_back(seen.transform ? *seen.transform * space.onto : space.onto);
        seen.transform = &transforms_.back();
      }
    }
    for (const Line& line : box.lines) {
      for (const Fragment& f : line.fragments) {
        const dom::Text* const t = f.kind == Fragment::Kind::Text && f.hasSource() ? dom::asText(f.box->node) : nullptr;
        if (!t) continue;
        textsOf_[t].push_back(texts_.size());
        texts_.push_back({t, &line, &f, p, seen.transform, seen.isFixed});
      }
      if (line.loneBreak && line.loneBreak->node) {
        textsOf_[line.loneBreak->node].push_back(texts_.size());
        texts_.push_back({line.loneBreak->node, &line, nullptr, p, seen.transform, seen.isFixed});
      }
    }
    eachPlaced(box, [&](const Box& child) { collect(p.child(child), seen); });
  };
  collect({root_.get(), root_->x, root_->y}, {});
}

bool Layout::shows(const dom::Node& text) const {
  indexText();
  return textsOf_.contains(&text);
}

Rect Layout::rectIn(const TextPart& part, size_t from, size_t to) {
  const Fragment& f = *part.fragment;
  const float a = distanceTo(f, static_cast<uint32_t>(from)), b = distanceTo(f, static_cast<uint32_t>(to));
  return mapped(Rect{part.block.x + f.rect.x + std::min(a, b), part.block.y + f.rect.y, std::abs(b - a), f.rect.h}, part.transform);
}

std::vector<Layout::TextRect> Layout::rectsOf(const dom::Text& text, size_t from, size_t to) const {
  indexText();
  std::vector<TextRect> out;
  const auto it = textsOf_.find(&text);
  if (it == textsOf_.end()) return out;
  for (const size_t i : it->second) {
    const TextPart& part = texts_[i];
    const size_t a = std::max(from, part.begin()), b = std::min(to, part.end());
    if (a < b) out.push_back({rectIn(part, a, b), part.isFixed});
  }
  return out;
}

const Layout::TextPart* Layout::partAt(const dom::Node& text, size_t offset, bool prefersBefore) const {
  indexText();
  const auto it = textsOf_.find(&text);
  if (it == textsOf_.end()) return nullptr;
  const TextPart* best = nullptr;
  for (const size_t i : it->second) {
    const TextPart& part = texts_[i];
    if (best && (prefersBefore ? part.begin() >= offset : part.begin() > offset)) break;
    best = &part;
  }
  return best;
}

std::optional<Layout::TextRect> Layout::caretAt(const dom::Node& text, size_t offset) const {
  const TextPart* const part = partAt(text, offset, false);
  if (!part) return std::nullopt;
  const float x = part->fragment ? distanceTo(*part->fragment, static_cast<uint32_t>(std::clamp(offset, part->begin(), part->end()))) : 0;
  const Rect r = part->rect();
  return TextRect{mapped({part->block.x + r.x + x, part->block.y + r.y, 0, r.h}, part->transform), part->isFixed};
}

std::optional<Layout::Spot> Layout::spotAt(float x, float y, float scrollX, float scrollY, const dom::Node* within) const {
  indexText();
  // What is hit goes first, as there may be several things in one place.
  const Box* around = nullptr;
  if (root_) {
    const Hit hit = nodeAt(x, y, scrollX, scrollY);
    for (const dom::Node* n = hit.node; n && !around; n = n->flatParent()) {
      const auto it = found_.find(n);
      around = it == found_.end() ? nullptr : it->second.box;
    }
    while (around && around->kind != Box::Kind::Block) around = around->parent;
  }
  const auto isAmong = [](const Box* outer, const Box* b) {
    while (b && b != outer) b = b->parent;
    return b != nullptr;
  };
  for (;; around = around->parent) {
    const TextPart* best = nullptr;
    float bestX = 0, nearest = std::numeric_limits<float>::max();
    for (const TextPart& part : texts_) {
      if (around && !isAmong(around, part.block.box)) continue;
      if (within && !dom::containsWithShadows(*within, *part.text)) continue;
      if (!isSelectable(part.fragment ? *part.fragment->box : *part.line->loneBreak)) continue;
      float px = x - (part.isFixed ? scrollX : 0), py = y - (part.isFixed ? scrollY : 0);
      if (part.transform) {
        const auto back = part.transform->inverse();
        if (!back || !back->map(px, py, px, py)) continue;
      }
      const Rect r = part.rect().translated(part.block.x, part.block.y);
      const float top = part.block.y + part.line->top, bottom = top + part.line->height;
      const float dy = py < top ? top - py : py >= bottom ? py - bottom : 0;
      const float dx = px < r.x ? r.x - px : px >= r.right() ? px - r.right() : 0;
      const float distance = dy * 10000 + dx;
      if (distance >= nearest) continue;
      nearest = distance;
      best = &part;
      bestX = px - r.x;
    }
    if (best) return Spot{best->text, best->fragment ? sourceNear(*best->fragment, bestX) : 0};
    if (!around) return std::nullopt;
    if (!around->parent) return std::nullopt;
  }
}

std::optional<std::pair<Layout::Spot, Layout::Spot>> Layout::lineAround(const dom::Node& text, size_t offset) const {
  const TextPart* const at = partAt(text, offset, false);
  if (!at) return std::nullopt;
  std::optional<std::pair<Spot, Spot>> out;
  for (const TextPart& part : texts_) {
    if (part.line != at->line) continue;
    if (!out) out.emplace(Spot{part.text, part.begin()}, Spot());
    out->second = {part.text, part.end()};
  }
  return out;
}

const Box* Layout::blockAround(const dom::Node& text) const {
  const TextPart* const part = partAt(text, 0, false);
  return part ? part->block.box : nullptr;
}

const dom::Node* Layout::textBeside(const dom::Node* text, bool isAfter) const {
  indexText();
  const auto it = textsOf_.find(text);
  if (it == textsOf_.end()) return nullptr;
  // In the order of the document, which is not always that of the boxes.
  for (dom::Node* n = const_cast<dom::Node*>(text);;) {
    if (isAfter) {
      n = n->nextWithShadows(nullptr);
    } else {
      dom::Node* const before = n->previous(nullptr);
      n = before ? before : n->parentOrHost();
    }
    if (!n) return nullptr;
    if (textsOf_.contains(n)) return n;
  }
}

}  // namespace twb::layout
