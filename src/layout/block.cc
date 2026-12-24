#include <cmath>
#include <limits>

#include "dom/forms.h"
#include "layout/control_text.h"
#include "layout/layout.h"

namespace twb::layout {

using namespace css;

namespace {

constexpr float kIndefinite = -1;  // for heights
// What browsers use for replaced elements without a size of their own.
constexpr float kDefaultWidth = 300, kDefaultHeight = 150;

// Controls with one line have it in the middle.
bool centersContents(const dom::Element& e) {
  return e.isHtml("input") || e.isHtml("button") || (e.isHtml("select") && dom::isDropDown(e));
}

bool isFlowChild(const Box& b) { return !b.isFloating() && !b.isOutOfFlow(); }

}  // namespace

// ---- Floats ----

Floats::Band Floats::bandAt(float y, float height, float left, float right) const {
  Band band{left, right};
  const float end = std::max(y + height, y + 0.01f);
  for (const Placed& p : placed_) {
    if (p.rect.bottom() <= y || p.rect.y >= end || p.rect.h <= 0) continue;
    if (p.side == css::Float::Left) {
      band.left = std::max(band.left, p.rect.right());
    } else {
      band.right = std::min(band.right, p.rect.x);
    }
  }
  return band;
}

float Floats::nextEdge(float y) const {
  float next = std::numeric_limits<float>::max();
  for (const Placed& p : placed_) {
    if (p.rect.bottom() > y) next = std::min(next, p.rect.bottom());
  }
  return next == std::numeric_limits<float>::max() ? y : next;
}

gfx::Rect Floats::place(css::Float side, float width, float height, float minY, float left,
                        float right) {
  float y = std::max(minY, lastTop_);
  Band band;
  for (;;) {
    band = bandAt(y, height, left, right);
    const bool isFree = band.left <= left && band.right >= right;
    if (band.right - band.left >= width || isFree) break;
    const float next = nextEdge(y);
    if (next <= y) break;
    y = next;
  }
  const float x = side == css::Float::Left ? band.left : band.right - width;
  placed_.push_back({side, {x, y, width, height}});
  lastTop_ = y;
  return placed_.back().rect;
}

float Floats::clearance(Clear clear) const {
  float y = std::numeric_limits<float>::lowest();
  for (const Placed& p : placed_) {
    const bool applies = clear == Clear::Both ||
                         (clear == Clear::Left && p.side == css::Float::Left) ||
                         (clear == Clear::Right && p.side == css::Float::Right);
    if (applies) y = std::max(y, p.rect.bottom());
  }
  return y;
}

// ---- Sizes ----

void BlockLayout::resolveEdges(Box& box, float containerWidth) {
  if (box.anonymous) return;
  const ComputedStyle& s = *box.style;
  const auto resolve = [&](const Edges<Length>& in) {
    const auto one = [&](const Length& l) { return l.isAuto ? 0.f : l.resolve(containerWidth); };
    return Edges<float>{one(in.top), one(in.right), one(in.bottom), one(in.left)};
  };
  box.margin = resolve(s.margin);
  box.padding = resolve(s.padding);
  box.borderWidth = {s.border.top.width, s.border.right.width, s.border.bottom.width,
                     s.border.left.width};
}

float BlockLayout::constrainWidth(const Box& box, float width, float containerWidth) const {
  const ComputedStyle& s = *box.style;
  const float extra = s.boxSizing == BoxSizing::BorderBox ? 0 : box.horizontalEdges();
  if (!s.maxWidth.isAuto) width = std::min(width, s.maxWidth.resolve(containerWidth) + extra);
  width = std::max(width, s.minWidth.resolve(containerWidth) + extra);
  return std::max(width, box.horizontalEdges());
}

std::optional<float> BlockLayout::definiteHeight(const Box& box, float containerHeight) const {
  const Length& h = box.style->height;
  if (box.anonymous || h.isAuto || (h.percent != 0 && containerHeight < 0)) return std::nullopt;
  const float extra = box.style->boxSizing == BoxSizing::BorderBox ? 0 : box.verticalEdges();
  return std::max(h.resolve(containerHeight) + extra, box.verticalEdges());
}

float BlockLayout::constrainHeight(const Box& box, float height, float containerHeight) const {
  if (box.anonymous) return height;
  const ComputedStyle& s = *box.style;
  const float extra = s.boxSizing == BoxSizing::BorderBox ? 0 : box.verticalEdges();
  const auto usable = [&](const Length& l) {
    return !l.isAuto && (l.percent == 0 || containerHeight >= 0);
  };
  if (usable(s.maxHeight)) height = std::min(height, s.maxHeight.resolve(containerHeight) + extra);
  if (usable(s.minHeight)) height = std::max(height, s.minHeight.resolve(containerHeight) + extra);
  return std::max(height, box.verticalEdges());
}

ContentSizes BlockLayout::contentSizes(Box& box) {
  // Percentages refer to a width that is not known here, and count as zero.
  resolveEdges(box, 0);
  const float edges = box.horizontalEdges();
  if (box.kind == Box::Kind::Replaced) {
    sizeReplaced(box, 0, kIndefinite);
    return {box.width, box.width};
  }
  const ComputedStyle& s = *box.style;
  if (!box.anonymous && !s.width.isAuto && s.width.percent == 0) {
    const float w = constrainWidth(
        box, s.width.px + (s.boxSizing == BoxSizing::BorderBox ? 0 : edges), 0);
    return {w, w};
  }
  ContentSizes out;
  if (hasInlineContent(box)) {
    out = inlineContentSizes(*this, box);
  } else {
    float floating = 0;  // floats may end up side by side
    for (const auto& child : box.children) {
      if (child->isOutOfFlow()) continue;
      ContentSizes c = contentSizes(*child);
      const float margins = child->margin.left + child->margin.right;
      c.min += margins;
      c.max += margins;
      out.min = std::max(out.min, c.min);
      if (child->isFloating()) {
        floating += c.max;
      } else {
        out.max = std::max(out.max, c.max);
        floating = 0;
      }
      out.max = std::max(out.max, floating);
    }
  }
  out.min += edges;
  out.max += edges;
  if (!box.anonymous) {
    const float extra = s.boxSizing == BoxSizing::BorderBox ? 0 : edges;
    if (!s.maxWidth.isAuto && s.maxWidth.percent == 0) {
      out.min = std::min(out.min, s.maxWidth.px + extra);
      out.max = std::min(out.max, s.maxWidth.px + extra);
    }
    if (s.minWidth.percent == 0) {
      out.min = std::max(out.min, s.minWidth.px + extra);
      out.max = std::max(out.max, s.minWidth.px + extra);
    }
  }
  out.max = std::max(out.max, out.min);
  return out;
}

float BlockLayout::shrinkToFit(Box& box, float available, float containerWidth) {
  const ContentSizes sizes = contentSizes(box);
  resolveEdges(box, containerWidth);  // contentSizes() overwrote them
  return std::min(std::max(sizes.min, available), sizes.max);
}

void BlockLayout::sizeReplaced(Box& box, float containerWidth, float containerHeight) {
  const ComputedStyle& s = *box.style;
  const dom::Element& e = *dom::asElement(box.node);
  float naturalWidth = kDefaultWidth, naturalHeight = kDefaultHeight;
  if (isImage(e)) {
    const ImageInfo info = images_.imageFor(e);
    naturalWidth = info.width;
    naturalHeight = info.height;
  }
  const float ratio = naturalHeight > 0 ? naturalWidth / naturalHeight : 0;
  const float extraW = s.boxSizing == BoxSizing::BorderBox ? box.horizontalEdges() : 0;
  const float extraH = s.boxSizing == BoxSizing::BorderBox ? box.verticalEdges() : 0;
  const auto usable = [&](const Length& l) {
    return !l.isAuto && (l.percent == 0 || containerHeight >= 0);
  };
  const auto clampW = [&](float w) {
    if (!s.maxWidth.isAuto) w = std::min(w, s.maxWidth.resolve(containerWidth) - extraW);
    return std::max({w, s.minWidth.resolve(containerWidth) - extraW, 0.f});
  };
  const auto clampH = [&](float h) {
    if (usable(s.maxHeight)) h = std::min(h, s.maxHeight.resolve(containerHeight) - extraH);
    if (usable(s.minHeight)) h = std::max(h, s.minHeight.resolve(containerHeight) - extraH);
    return std::max(h, 0.f);
  };
  std::optional<float> w, h;
  if (!s.width.isAuto) w = std::max(0.f, s.width.resolve(containerWidth) - extraW);
  if (usable(s.height)) h = std::max(0.f, s.height.resolve(containerHeight) - extraH);
  if (w) {
    w = clampW(*w);
    h = clampH(h ? *h : ratio > 0 ? *w / ratio : naturalHeight);
  } else if (h) {
    h = clampH(*h);
    w = clampW(ratio > 0 ? *h * ratio : naturalWidth);
  } else {
    // Neither is given: keep the proportions while obeying the limits.
    w = clampW(naturalWidth);
    h = ratio > 0 ? *w / ratio : naturalHeight;
    if (const float limited = clampH(*h); limited != *h) {
      h = limited;
      if (ratio > 0) w = clampW(*h * ratio);
    }
  }
  box.width = *w + box.horizontalEdges();
  box.height = *h + box.verticalEdges();
}

// ---- Margins ----

bool BlockLayout::collapsesWithFirstChild(const Box& b) {
  return !b.isFormattingRoot() && b.borderWidth.top == 0 && b.padding.top == 0;
}

bool BlockLayout::collapsesWithLastChild(const Box& b) {
  return !b.isFormattingRoot() && b.borderWidth.bottom == 0 && b.padding.bottom == 0 &&
         (b.anonymous || (b.style->height.isAuto && b.style->minHeight == Length()));
}

// Whether the margins above and below meet because there is nothing between.
bool BlockLayout::isCollapsedThrough(const Box& b) const {
  if (b.kind != Box::Kind::Block || b.isFormattingRoot() || hasInlineContent(b)) return false;
  if (!b.anonymous) {
    const ComputedStyle& s = *b.style;
    const bool noHeight = s.height.isAuto || (s.height.px == 0 && s.height.percent == 0);
    if (!noHeight || s.minHeight != Length() || s.border.top.width != 0 ||
        s.border.bottom.width != 0 || s.padding.top != Length() || s.padding.bottom != Length()) {
      return false;
    }
  }
  for (const auto& child : b.children) {
    if (isFlowChild(*child) && child->kind == Box::Kind::Block && !child->isInlineLevel() &&
        !isCollapsedThrough(*child)) {
      return false;
    }
    if (child->kind == Box::Kind::Replaced && isFlowChild(*child)) return false;
  }
  return true;
}

// The margins that adjoin the top of a box: its own, and those of its first
// descendants as long as nothing separates them. They have to be known before
// its content is laid out, to say where floats in there go.
BlockLayout::Margins BlockLayout::marginsAtTop(const Box& start, float containerWidth) const {
  Margins out;
  const Box* b = &start;
  while (b) {
    const auto margin = [&](const Box& box, const Length& l) {
      return box.anonymous || l.isAuto ? 0.f : l.resolve(containerWidth);
    };
    out.add(margin(*b, b->style->margin.top));
    const ComputedStyle& s = *b->style;
    const bool open = b->kind == Box::Kind::Block && !b->isFormattingRoot() &&
                      (b->anonymous || (s.border.top.width == 0 && s.padding.top == Length()));
    if (!open || hasInlineContent(*b)) break;
    const Box* first = nullptr;
    for (const auto& child : b->children) {
      if (!isFlowChild(*child)) continue;
      if (!child->anonymous && child->style->clear != Clear::None) break;
      if (!isCollapsedThrough(*child)) {
        first = child.get();
        break;
      }
      out.add(marginsAtTop(*child, containerWidth));
      out.add(margin(*child, child->style->margin.bottom));
    }
    b = first;
  }
  return out;
}

// ---- Block layout ----

void BlockLayout::layoutRoot(Box& root) {
  const float width = viewport_.width;
  resolveEdges(root, width);
  root.x = root.margin.left;
  root.y = root.margin.top;
  root.width = root.style->width.isAuto
                   ? std::max(0.f, width - root.margin.left - root.margin.right)
                   : root.style->width.resolve(width) + root.horizontalEdges();
  root.width = constrainWidth(root, root.width, width);
  layoutAsRoot(root, viewport_.height);
  // What is left is positioned relative to the page.
  layoutPositioned(root, 0);
}

void BlockLayout::layoutAsRoot(Box& box, float containerHeight) {
  Floats floats;
  layoutContents(box, containerHeight, floats, 0, 0);
}

BlockLayout::Margins BlockLayout::layoutContents(Box& box, float containerHeight, Floats& floats,
                                                 float originX, float originY) {
  if (box.kind == Box::Kind::Replaced) return {};
  const size_t firstPending = pending_.size();
  const auto definite = definiteHeight(box, containerHeight);
  // Anonymous boxes are transparent for percentages.
  const float innerHeight = box.anonymous ? containerHeight
                            : definite    ? std::max(0.f, *definite - box.verticalEdges())
                                          : kIndefinite;
  box.lines.clear();
  box.blocks.clear();
  box.floats.clear();
  box.positioned.clear();

  float bottom = box.contentY();
  Margins below;
  if (hasInlineContent(box)) {
    bottom = layoutLines(*this, box, innerHeight, floats, originX, originY);
  } else {
    below = layoutBlockChildren(box, innerHeight, floats, originX, originY, bottom);
  }
  if (!collapsesWithLastChild(box)) {
    bottom += below.sum();
    below = {};
  }
  if (box.isFormattingRoot() && !floats.empty()) {
    bottom = std::max(bottom, floats.bottom() - originY);
  }
  float height = bottom + box.padding.bottom + box.borderWidth.bottom;
  if (definite) height = *definite;
  box.height = constrainHeight(box, height, containerHeight);
  if (const dom::Element* e = dom::asElement(box.node); e && !box.anonymous && centersContents(*e)) {
    const float free = box.height - box.padding.bottom - box.borderWidth.bottom - bottom;
    // Fields show the middle of a line that is too high, but the start of other things.
    if (free > 0 || e->isHtml("input")) shiftContents(box, 0, free / 2);
  }

  if (box.isPositioned()) layoutPositioned(box, firstPending);
  return below;
}

BlockLayout::Margins BlockLayout::layoutBlockChildren(Box& box, float innerHeight, Floats& floats,
                                                      float originX, float originY,
                                                      float& contentBottom) {
  const float left = box.contentX();
  const float width = box.contentWidth();
  float y = box.contentY();
  Margins margins;  // below the last child, still open to be joined
  // The first margins were already applied to this box from the outside.
  bool atStart = collapsesWithFirstChild(box);

  for (const auto& owned : box.children) {
    Box& child = *owned;
    if (child.isOutOfFlow()) {
      addOutOfFlow(child, box, left, y + (atStart ? 0 : margins.sum()));
      continue;
    }
    if (child.isFloating()) {
      placeFloat(child, box, floats, originX, originY, y + (atStart ? 0 : margins.sum()));
      continue;
    }

    if (child.isInlineLevel()) continue;  // only white space, or it would be on a line

    resolveEdges(child, width);
    const bool clears = !child.anonymous && child.style->clear != Clear::None;
    if (clears) atStart = false;
    Margins above = margins;
    above.add(marginsAtTop(child, width));
    float top = atStart ? y : y + above.sum();
    if (clears && !floats.empty()) {
      top = std::max(top, floats.clearance(child.style->clear) - originY);
    }

    // Width and horizontal position.
    const ComputedStyle& s = *child.style;
    float slotLeft = left, slotRight = left + width;
    if (child.kind == Box::Kind::Replaced) {
      sizeReplaced(child, width, innerHeight);
    } else if (child.anonymous || s.width.isAuto) {
      // Boxes whose floats are their own do not overlap floats from outside.
      if (!child.anonymous && child.isFormattingRoot() && !floats.empty()) {
        const ContentSizes sizes = contentSizes(child);
        resolveEdges(child, width);
        for (;;) {
          const auto band = floats.bandAt(originY + top, 1, originX + left, originX + left + width);
          slotLeft = band.left - originX;
          slotRight = band.right - originX;
          if (slotRight - slotLeft >= std::min(sizes.min, width)) break;
          const float next = floats.nextEdge(originY + top) - originY;
          if (next <= top) break;
          top = next;
        }
      }
      child.width = std::max(0.f, slotRight - slotLeft - child.margin.left - child.margin.right);
      const bool isTable = !child.anonymous && s.display == Display::Table;
      if (isTable) child.width = shrinkToFit(child, child.width, width);
      if (!child.anonymous) child.width = constrainWidth(child, child.width, width);
    } else {
      child.width = constrainWidth(
          child,
          s.width.resolve(width) + (s.boxSizing == BoxSizing::BorderBox ? 0 : child.horizontalEdges()),
          width);
    }
    child.x = slotLeft + child.margin.left;
    if (!child.anonymous) {
      const float free = slotRight - slotLeft - child.width - child.margin.left - child.margin.right;
      if (free > 0) {
        if (s.margin.left.isAuto && s.margin.right.isAuto) {
          child.x += free / 2;
        } else if (s.margin.left.isAuto || (box.style->direction == Direction::Rtl &&
                                            !s.margin.right.isAuto)) {
          child.x += free;
        }
      }
    }
    child.y = top;

    const bool through = isCollapsedThrough(child);
    Margins inner;
    if (child.isFormattingRoot()) {
      layoutAsRoot(child, innerHeight);
    } else {
      inner = layoutContents(child, innerHeight, floats, originX + child.x, originY + child.y);
    }
    box.blocks.push_back(&child);

    if (through) {
      // Nothing separates what is above from what is below.
      if (!atStart) margins = above;
      margins.add(child.margin.bottom);
      if (atStart) margins = {};
      continue;
    }
    atStart = false;
    y = top + child.height;
    margins = inner;
    margins.add(child.margin.bottom);
  }
  contentBottom = y;
  return margins;
}

void BlockLayout::layoutAtomic(Box& box, float containerWidth, float containerHeight) {
  resolveEdges(box, containerWidth);
  if (box.kind == Box::Kind::Replaced) return sizeReplaced(box, containerWidth, containerHeight);
  const ComputedStyle& s = *box.style;
  if (s.width.isAuto) {
    const float available = containerWidth - box.margin.left - box.margin.right;
    box.width = shrinkToFit(box, available, containerWidth);
  } else {
    box.width = s.width.resolve(containerWidth) +
                (s.boxSizing == BoxSizing::BorderBox ? 0 : box.horizontalEdges());
  }
  box.width = constrainWidth(box, box.width, containerWidth);
  layoutAsRoot(box, containerHeight);
}

void BlockLayout::placeFloat(Box& box, Box& container, Floats& floats, float originX,
                             float originY, float y) {
  layoutAtomic(box, container.contentWidth(), kIndefinite);
  float minY = originY + y;
  if (box.style->clear != Clear::None && !floats.empty()) {
    minY = std::max(minY, floats.clearance(box.style->clear));
  }
  const float left = originX + container.contentX();
  const gfx::Rect r = floats.place(
      box.style->floating, box.width + box.margin.left + box.margin.right,
      box.height + box.margin.top + box.margin.bottom, minY, left, left + container.contentWidth());
  box.x = r.x - originX + box.margin.left;
  box.y = r.y - originY + box.margin.top;
  container.floats.push_back(&box);
}

// ---- Positioning ----

void BlockLayout::addOutOfFlow(Box& box, Box& container, float staticX, float staticY) {
  pending_.push_back({&box, &container, staticX, staticY});
}

// Lays out the waiting boxes for which this one is the containing block.
void BlockLayout::layoutPositioned(Box& container, size_t firstPending) {
  const bool isRoot = !container.parent;
  // Laying one out may add more, which then belong to the same container or to
  // one further out.
  for (size_t i = firstPending; i < pending_.size();) {
    const OutOfFlow item = pending_[i];
    Box& box = *item.box;
    const bool fixed = box.style->position == Position::Fixed;
    if (fixed && !isRoot) {
      ++i;
      continue;
    }
    pending_.erase(pending_.begin() + static_cast<std::ptrdiff_t>(i));

    // The static position, relative to the container.
    float staticX = item.x, staticY = item.y;
    for (const Box* b = item.container; b && b != &container;) {
      staticX += b->x;
      staticY += b->y;
      // Skip inline boxes, which have no position of their own.
      do b = b->parent;
      while (b && b->kind == Box::Kind::Inline);
    }

    gfx::Rect area{container.borderWidth.left, container.borderWidth.top,
                   container.width - container.borderWidth.left - container.borderWidth.right,
                   container.height - container.borderWidth.top - container.borderWidth.bottom};
    if (isRoot && (fixed || !container.isPositioned())) {
      area = {-container.x, -container.y, viewport_.width, viewport_.height};
    }

    const ComputedStyle& s = *box.style;
    resolveEdges(box, area.w);
    const auto offset = [](const Length& l, float base) {
      return l.isAuto ? std::nullopt : std::optional(l.resolve(base));
    };
    const auto left = offset(s.inset.left, area.w), right = offset(s.inset.right, area.w);
    const auto top = offset(s.inset.top, area.h), bottom = offset(s.inset.bottom, area.h);
    const float marginsX = box.margin.left + box.margin.right;
    const float marginsY = box.margin.top + box.margin.bottom;

    if (box.kind == Box::Kind::Replaced) {
      sizeReplaced(box, area.w, area.h);
    } else {
      const float available = area.w - marginsX -
                              (left ? *left : right ? 0 : std::max(0.f, staticX - area.x)) -
                              right.value_or(0);
      if (!s.width.isAuto) {
        box.width = s.width.resolve(area.w) +
                    (s.boxSizing == BoxSizing::BorderBox ? 0 : box.horizontalEdges());
      } else if (left && right) {
        box.width = std::max(0.f, available);
      } else {
        box.width = shrinkToFit(box, available, area.w);
      }
      box.width = constrainWidth(box, box.width, area.w);
      layoutAsRoot(box, area.h);
      if (s.height.isAuto && top && bottom) {
        box.height = constrainHeight(box, area.h - *top - *bottom - marginsY, area.h);
      }
    }

    const float freeX = area.w - box.width - marginsX;
    const float freeY = area.h - box.height - marginsY;
    const auto position = [](std::optional<float> start, std::optional<float> end, float free,
                             bool autoStart, bool autoEnd, float fallback) {
      if (start && end && autoStart && autoEnd) return *start + std::max(0.f, free - *start - *end) / 2;
      if (start && end && autoStart) return free - *end;
      if (start) return *start;
      if (end) return free - *end;
      return fallback;
    };
    box.x = area.x + box.margin.left +
            position(left, right, freeX, s.margin.left.isAuto, s.margin.right.isAuto, staticX - area.x);
    box.y = area.y + box.margin.top +
            position(top, bottom, freeY, s.margin.top.isAuto, s.margin.bottom.isAuto, staticY - area.y);
    container.positioned.push_back(&box);
  }
}

}  // namespace twb::layout
