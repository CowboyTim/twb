#include <charconv>
#include <cmath>
#include <limits>

#include "dom/editing.h"
#include "dom/forms.h"
#include "layout/control_text.h"
#include "css/properties.h"
#include "css/terms.h"
#include "layout/layout.h"
#include "layout/svg.h"

namespace twb::layout {

using namespace css;

namespace {

// What browsers use for replaced elements without a size of their own.
constexpr float kDefaultWidth = kUsualWidth, kDefaultHeight = kUsualHeight;

// Controls with one line have it in the middle.
bool centersContents(const dom::Element& e) {
  return e.isHtml("input") || e.isHtml("button") || (e.isHtml("select") && dom::isDropDown(e));
}

float numberAttribute(const dom::Element& e, std::string_view name, float fallback) {
  const std::string* text = e.attribute(name);
  if (!text) return fallback;
  std::string_view s = *text;
  s.remove_prefix(std::min(s.find_first_not_of(" \t\n\f\r"), s.size()));
  if (s.starts_with('+')) s.remove_prefix(1);
  unsigned n = 0;
  if (std::from_chars(s.data(), s.data() + s.size(), n).ec != std::errc()) return fallback;
  return std::min(static_cast<float>(n), 32767.f);
}

bool hasNoLeast(const ComputedStyle& s) { return s.minHeight.isAuto || s.minHeight == Length(); }

// Whether the contents of a block may be moved as a whole.
bool hasAlignedContent(const Box& b) {
  return !b.anonymous && b.inside == Box::Inside::Flow && b.style->alignContent.kind != Alignment::Kind::Normal &&
         b.style->display != Display::TableCell;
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
  if (box.inside == Box::Inside::Table && !box.table) prepareTable(box);
  if (box.sharedBorder) box.borderWidth = *box.sharedBorder;
  if (box.anonymous) return;
  const ComputedStyle& s = *box.style;
  const auto resolve = [&](const Edges<Length>& in) {
    const auto one = [&](const Length& l) { return l.isAuto ? 0.f : l.resolve(containerWidth); };
    return Edges<float>{one(in.top), one(in.right), one(in.bottom), one(in.left)};
  };
  box.margin = resolve(s.margin);
  box.padding = resolve(s.padding);
  if (box.sharedBorder) {
    if (box.inside == Box::Inside::Table) box.padding = {};
  } else {
    box.borderWidth = {s.border.top.width, s.border.right.width, s.border.bottom.width, s.border.left.width};
  }
  if (s.display == Display::TableCell) box.margin = {};
}

float BlockLayout::intrinsicWidth(Box& box, Intrinsic kind, float containerWidth) {
  const float available = std::max(0.f, containerWidth - box.margin.left - box.margin.right);
  if (kind == Intrinsic::Stretch) return available;
  const ContentSizes sizes = innerContentSizes(box);
  resolveEdges(box, containerWidth);
  switch (kind) {
    case Intrinsic::MinContent: return sizes.min;
    case Intrinsic::FitContent: return std::min(std::max(sizes.min, available), sizes.max);
    default: return sizes.max;
  }
}

std::optional<float> BlockLayout::ownWidth(Box& box, const Length& width, float containerWidth) {
  if (width.intrinsic != Intrinsic::None) return intrinsicWidth(box, width.intrinsic, containerWidth);
  if (width.isAuto) return std::nullopt;
  const float extra = box.style->boxSizing == BoxSizing::BorderBox ? 0 : box.horizontalEdges();
  return std::max(width.resolve(containerWidth) + extra, box.horizontalEdges());
}

std::optional<float> BlockLayout::widthFromHeight(Box& box, float containerHeight) {
  const ComputedStyle& s = *box.style;
  if (box.anonymous || s.aspectRatio <= 0 || !s.width.isAuto || s.width.intrinsic != Intrinsic::None) return std::nullopt;
  const bool isBorderBox = s.boxSizing == BoxSizing::BorderBox;
  float height = box.givenHeight;
  if (height < 0) {
    if (!isUsable(s.height, containerHeight)) return std::nullopt;
    height = constrainHeight(box, s.height.resolve(containerHeight) + (isBorderBox ? 0 : box.verticalEdges()), containerHeight);
  }
  if (isBorderBox) return std::max(height * s.aspectRatio, box.horizontalEdges());
  return std::max(0.f, height - box.verticalEdges()) * s.aspectRatio + box.horizontalEdges();
}

float BlockLayout::constrainWidth(Box& box, float width, float containerWidth) {
  if (!box.anonymous) {
    const ComputedStyle& s = *box.style;
    if (const auto most = ownWidth(box, s.maxWidth, containerWidth)) width = std::min(width, *most);
    if (const auto least = ownWidth(box, s.minWidth, containerWidth)) width = std::max(width, *least);
  }
  if (box.inside == Box::Inside::Table) {
    width = std::max(width, innerContentSizes(box).min);
    resolveEdges(box, containerWidth);
  }
  return std::max(width, box.horizontalEdges());
}

bool BlockLayout::isUsable(const Length& l, float containerHeight) {
  if (l.isAuto) return false;
  if (l.percent == 0) return true;
  usesHeight_ = true;
  return containerHeight >= 0;
}

std::optional<float> BlockLayout::definiteHeight(const Box& box, float containerHeight) {
  if (box.givenHeight >= 0) return box.givenHeight;
  if (box.anonymous) return std::nullopt;
  const ComputedStyle& s = *box.style;
  const bool isBorderBox = s.boxSizing == BoxSizing::BorderBox;
  const float extra = isBorderBox ? 0 : box.verticalEdges();
  if (isUsable(s.height, containerHeight)) {
    return std::max(s.height.resolve(containerHeight) + extra, box.verticalEdges());
  }
  if (s.height.intrinsic == Intrinsic::Stretch) {
    usesHeight_ = true;
    if (containerHeight >= 0) return std::max(containerHeight - box.margin.top - box.margin.bottom, box.verticalEdges());
  }
  if (s.aspectRatio > 0 && box.kind == Box::Kind::Block) {
    const float width = isBorderBox ? box.width : box.contentWidth();
    return std::max(width / s.aspectRatio + extra, box.verticalEdges());
  }
  return std::nullopt;
}

float BlockLayout::constrainHeight(const Box& box, float height, float containerHeight) {
  if (box.anonymous) return height;
  const ComputedStyle& s = *box.style;
  const float extra = s.boxSizing == BoxSizing::BorderBox ? 0 : box.verticalEdges();
  if (isUsable(s.maxHeight, containerHeight)) height = std::min(height, s.maxHeight.resolve(containerHeight) + extra);
  if (isUsable(s.minHeight, containerHeight)) height = std::max(height, s.minHeight.resolve(containerHeight) + extra);
  return std::max(height, box.verticalEdges());
}

// The height of a box whose contents have been laid out.
void BlockLayout::setHeight(Box& box, float containerHeight) {
  if (box.inside == Box::Inside::Table) {  // has taken everything into account
    box.height = box.naturalHeight;
    return;
  }
  if (box.givenHeight >= 0) {
    box.height = box.givenHeight;
    return;
  }
  const auto definite = definiteHeight(box, containerHeight);
  float height = definite.value_or(box.naturalHeight);
  // Proportions do not cut off what is inside.
  const ComputedStyle& s = *box.style;
  if (!box.anonymous && s.aspectRatio > 0 && s.height.isAuto && s.minHeight.isAuto && s.overflowY == Overflow::Visible) {
    height = std::max(height, box.naturalHeight);
  }
  box.height = constrainHeight(box, height, containerHeight);
}

ContentSizes BlockLayout::innerContentSizes(Box& box) {
  resolveEdges(box, 0);
  if (box.contentSizes) return *box.contentSizes;
  box.laidOut.reset();  // changes the edges of what is inside
  ContentSizes out;
  if (box.kind == Box::Kind::Replaced) {
    sizeReplaced(box, kIndefinite, kIndefinite);
    out = {box.width, box.width};
    // One that adapts to its container may become as small as that.
    if (box.style->width.percent != 0 || box.style->maxWidth.percent != 0) out.min = box.horizontalEdges();
    box.contentSizes = out;
    return out;
  }
  if (box.inside == Box::Inside::Flex) {
    out = flexContentSizes(*this, box);
  } else if (box.inside == Box::Inside::Grid) {
    out = gridContentSizes(*this, box);
  } else if (box.inside == Box::Inside::Table) {
    out = tableContentSizes(*this, box);
  } else if (hasInlineContent(box)) {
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
  out.min += box.horizontalEdges();
  out.max = std::max(out.min, out.max + box.horizontalEdges());
  box.contentSizes = out;
  return out;
}

ContentSizes BlockLayout::contentSizes(Box& box) {
  const ContentSizes inner = innerContentSizes(box);
  if (box.anonymous || box.kind == Box::Kind::Replaced) return inner;
  const ComputedStyle& s = *box.style;
  const bool isBorderBox = s.boxSizing == BoxSizing::BorderBox;
  const float extra = isBorderBox ? 0 : box.horizontalEdges();
  const auto known = [&](const Length& l) -> std::optional<float> {
    if (l.intrinsic == Intrinsic::MinContent) return inner.min;
    if (l.intrinsic == Intrinsic::MaxContent) return inner.max;
    if (l.isAuto || l.percent != 0) return std::nullopt;
    return std::max(l.px + extra, box.horizontalEdges());
  };
  ContentSizes out = inner;
  if (const auto w = known(s.width)) {
    out = {*w, *w};
  } else if (s.aspectRatio > 0 && s.width.isAuto && !s.height.isAuto && s.height.percent == 0) {
    const float fromHeight = s.height.px * s.aspectRatio + extra;
    out = {fromHeight, fromHeight};
  }
  if (const auto most = known(s.maxWidth)) out = {std::min(out.min, *most), std::min(out.max, *most)};
  if (const auto least = known(s.minWidth)) out = {std::max(out.min, *least), std::max(out.max, *least)};
  if (box.inside == Box::Inside::Table) out.min = std::max(out.min, inner.min);
  out.max = std::max(out.max, out.min);
  return out;
}

float BlockLayout::shrinkToFit(Box& box, float available, float containerWidth) {
  const ContentSizes sizes = contentSizes(box);
  resolveEdges(box, containerWidth);  // contentSizes() overwrote them
  return std::min(std::max(sizes.min, available), sizes.max);
}

void BlockLayout::sizeReplaced(Box& box, float containerWidth, float containerHeight, std::optional<float> givenWidth,
                               std::optional<float> givenHeight, Limits limits) {
  const ComputedStyle& s = *box.style;
  const dom::Element& e = *dom::asElement(box.node);
  float naturalWidth = kDefaultWidth, naturalHeight = kDefaultHeight, ratio = 0;
  // Without a size of its own, a picture is as wide as it can be, if that says how high.
  const auto asWideAsPossible = [&](float otherwise) {
    return containerWidth >= 0 ? std::max(0.f, containerWidth - box.margin.left - box.margin.right - box.horizontalEdges()) : otherwise;
  };
  if (isImage(e) || !box.image.empty()) {
    const ImageInfo info = box.image.empty() ? images_.imageFor(e) : images_.backgroundFor(box.image);
    naturalWidth = info.width;
    naturalHeight = info.height;
    ratio = info.proportions();
    if (ratio > 0 && !info.hasWidth && !info.hasHeight) naturalWidth = asWideAsPossible(naturalWidth);
  } else if (e.isHtml("canvas")) {
    naturalWidth = numberAttribute(e, "width", kDefaultWidth);
    naturalHeight = numberAttribute(e, "height", kDefaultHeight);
    ratio = naturalHeight > 0 ? naturalWidth / naturalHeight : 0;
  } else if (e.ns() == dom::Namespace::Svg) {
    ratio = sizeOfSvg(e).ratio;
    if (ratio > 0) naturalWidth = asWideAsPossible(naturalWidth);
  } else if (e.isHtml("video")) {
    ratio = kDefaultWidth / kDefaultHeight;
  }
  if (s.aspectRatio > 0 && (ratio <= 0 || !s.aspectRatioAuto)) ratio = s.aspectRatio;
  const float extraW = s.boxSizing == BoxSizing::BorderBox ? box.horizontalEdges() : 0;
  const float extraH = s.boxSizing == BoxSizing::BorderBox ? box.verticalEdges() : 0;
  const auto isKnown = [&](const Length& l) { return !l.isAuto && (l.percent == 0 || containerWidth >= 0); };
  const auto clampW = [&](float w) {
    if (!limits.width) return std::max(w, 0.f);
    if (isKnown(s.maxWidth)) w = std::min(w, s.maxWidth.resolve(containerWidth) - extraW);
    if (isKnown(s.minWidth)) w = std::max(w, s.minWidth.resolve(containerWidth) - extraW);
    return std::max(w, 0.f);
  };
  const auto clampH = [&](float h) {
    if (!limits.height) return std::max(h, 0.f);
    if (isUsable(s.maxHeight, containerHeight)) h = std::min(h, s.maxHeight.resolve(containerHeight) - extraH);
    if (isUsable(s.minHeight, containerHeight)) h = std::max(h, s.minHeight.resolve(containerHeight) - extraH);
    return std::max(h, 0.f);
  };
  std::optional<float> w, h;
  if (givenWidth) {
    w = std::max(0.f, *givenWidth - box.horizontalEdges());
  } else if (isKnown(s.width)) {
    w = clampW(std::max(0.f, s.width.resolve(containerWidth) - extraW));
  }
  if (givenHeight) {
    h = std::max(0.f, *givenHeight - box.verticalEdges());
  } else if (isUsable(s.height, containerHeight)) {
    h = clampH(std::max(0.f, s.height.resolve(containerHeight) - extraH));
  }
  if (w && !h) {
    h = clampH(ratio > 0 ? *w / ratio : naturalHeight);
  } else if (h && !w) {
    w = clampW(ratio > 0 ? *h * ratio : naturalWidth);
  } else if (!w) {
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

// A block that is edited has a line even while nothing is in it.
bool BlockLayout::holdsEditing(const Box& b) { return !b.anonymous && b.inside == Box::Inside::Flow && dom::isEditingHost(b.node); }

bool BlockLayout::collapsesWithLastChild(const Box& b) {
  return !b.isFormattingRoot() && b.borderWidth.bottom == 0 && b.padding.bottom == 0 &&
         (b.anonymous || (b.style->height.isAuto && hasNoLeast(*b.style)));
}

// Whether the margins above and below meet because there is nothing between.
bool BlockLayout::isCollapsedThrough(const Box& b) const {
  if (b.kind != Box::Kind::Block || b.isFormattingRoot() || hasInlineContent(b) || holdsEditing(b)) return false;
  if (!b.anonymous) {
    const ComputedStyle& s = *b.style;
    const bool noHeight = s.height.isAuto || (s.height.px == 0 && s.height.percent == 0);
    if (!noHeight || !hasNoLeast(s) || s.aspectRatio > 0 || s.border.top.width != 0 ||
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
  root.width = ownWidth(root, root.style->width, width)
                   .value_or(std::max(0.f, width - root.margin.left - root.margin.right));
  root.width = constrainWidth(root, root.width, width);
  layoutAsRoot(root, viewport_.height);
  // What is left is positioned relative to the page.
  layoutPositioned(root, 0);
}

void BlockLayout::layoutAsRoot(Box& box, float containerHeight) {
  if (box.kind == Box::Kind::Replaced) return;
  if (box.laidOut && isSame(box, *box.laidOut, containerHeight)) {
    usesHeight_ |= box.laidOut->usesHeight;
    setHeight(box, containerHeight);
    return;
  }
  const bool before = std::exchange(usesHeight_, false);
  const size_t pending = pending_.size();
  Floats floats;
  layoutContents(box, containerHeight, floats, 0, 0);
  const Box::LaidOut result{box.width, containerHeight, box.givenHeight, box.padding,
                            box.freeAbove, box.contentOffset, usesHeight_ || !box.positioned.empty(), box.naturalHeight, firstBaseline(box)};
  if (box.isItem) box.measured.push_back(result);
  // What is still to be positioned has to be put on the list every time.
  box.laidOut = pending_.size() == pending ? std::optional(result) : std::nullopt;
  usesHeight_ |= before;
}

bool BlockLayout::isSame(const Box& box, const Box::LaidOut& l, float containerHeight) {
  return l.width == box.width && l.padding == box.padding && l.freeAbove == box.freeAbove &&
         l.contentOffset == box.contentOffset &&
         (!l.usesHeight || (l.containerHeight == containerHeight && l.givenHeight == box.givenHeight));
}

std::optional<float> BlockLayout::measure(Box& box, float containerHeight) {
  for (const Box::LaidOut& l : box.measured) {
    if (!isSame(box, l, containerHeight)) continue;
    usesHeight_ |= l.usesHeight;
    box.naturalHeight = l.naturalHeight;
    setHeight(box, containerHeight);
    // The contents may still be as another attempt left them.
    if (box.laidOut && !isSame(box, *box.laidOut, containerHeight)) box.laidOut.reset();
    return l.baseline;
  }
  const size_t pending = pending_.size();
  layoutAsRoot(box, containerHeight);
  pending_.resize(pending, OutOfFlow{});
  return firstBaseline(box);
}

BlockLayout::Margins BlockLayout::layoutContents(Box& box, float containerHeight, Floats& floats,
                                                 float originX, float originY) {
  if (box.kind == Box::Kind::Replaced) return {};
  const size_t firstPending = pending_.size();
  const auto definite = definiteHeight(box, containerHeight);
  // Anonymous boxes are transparent for percentages.
  const float innerHeight = definite ? std::max(0.f, constrainHeight(box, *definite, containerHeight) - box.verticalEdges())
                            : box.anonymous && !box.isItem ? containerHeight
                                                           : kIndefinite;
  box.lines.clear();
  box.blocks.clear();
  box.floats.clear();
  box.positioned.clear();

  if (box.inside == Box::Inside::Table) {
    layoutTable(*this, box, containerHeight);
    if (box.holdsPositioned()) layoutPositioned(box, firstPending);
    return {};
  }

  float bottom = box.contentY();
  Margins below;
  if (box.inside == Box::Inside::Flex) {
    bottom = layoutFlex(*this, box, containerHeight, innerHeight);
  } else if (box.inside == Box::Inside::Grid) {
    bottom = layoutGrid(*this, box, containerHeight, innerHeight);
  } else if (hasInlineContent(box)) {
    bottom = layoutLines(*this, box, innerHeight, floats, originX, originY);
    const ComputedStyle& limiting = box.anonymous && box.parent ? *box.parent->style : *box.style;
    if (!isInitial(limiting, Prop::LineClamp)) {
      const double most = termsOf(limiting, Prop::LineClamp)[0].number;
      if (most >= 1 && static_cast<double>(box.lines.size()) > most) {
        box.lines.resize(static_cast<size_t>(most));
        Line& last = box.lines.back();
        last.hasMore = true;
        bottom = last.top + last.height;
      }
    }
  } else {
    below = layoutBlockChildren(box, innerHeight, floats, originX, originY, bottom);
  }
  // There is room for what will be written.
  if (bottom == box.contentY() && holdsEditing(box)) bottom += emptyLineHeight(*this, *box.style);
  if (!collapsesWithLastChild(box)) {
    bottom += below.sum();
    below = {};
  }
  if (box.isFormattingRoot() && !floats.empty()) {
    bottom = std::max(bottom, floats.bottom() - originY);
  }
  box.naturalHeight = bottom + box.padding.bottom + box.borderWidth.bottom;
  setHeight(box, containerHeight);
  if (const dom::Element* e = dom::asElement(box.node);
      e && !box.anonymous && box.inside == Box::Inside::Flow && centersContents(*e)) {
    usesHeight_ = true;
    const float free = box.height - box.padding.bottom - box.borderWidth.bottom - bottom;
    // Fields show the middle of a line that is too high, but the start of other things.
    if (free > 0 || e->isHtml("input")) shiftContents(box, 0, free / 2);
  }

  if (box.freeAbove != 0 || box.contentOffset != 0) {
    shiftContents(box, 0, box.contentOffset + box.freeAbove * std::max(0.f, box.height - box.naturalHeight));
    usesHeight_ = true;
  }
  if (hasAlignedContent(box)) {
    const float free = box.height - box.naturalHeight;
    const Alignment a = box.style->alignContent;
    const bool isEnd = a.kind == Alignment::Kind::End || a.kind == Alignment::Kind::FlexEnd;
    const float share = isEnd ? 1 : a.kind == Alignment::Kind::Center ? 0.5f : 0;
    if (free > 0 || a.safety == Alignment::Safety::Unsafe) shiftContents(box, 0, free * share);
    usesHeight_ = true;
  }

  if (box.holdsPositioned()) layoutPositioned(box, firstPending);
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
    const dom::Element* e = child.anonymous ? nullptr : dom::asElement(child.node);
    if (child.kind == Box::Kind::Replaced) {
      sizeReplaced(child, width, innerHeight);
    } else if (const auto w = widthFromHeight(child, innerHeight)) {
      child.width = constrainWidth(child, *w, width);
    } else if (child.anonymous || child.inside == Box::Inside::Table || (s.width.isAuto && s.width.intrinsic == Intrinsic::None)) {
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
      const bool isTable = child.inside == Box::Inside::Table;
      const auto own = child.anonymous ? std::nullopt : ownWidth(child, s.width, width);
      if (own) {
        child.width = *own;
      } else if (isTable || (e && centersContents(*e))) {
        child.width = shrinkToFit(child, child.width, width);
      }
      if (!child.anonymous || isTable) child.width = constrainWidth(child, child.width, width);
    } else {
      child.width = constrainWidth(child, *ownWidth(child, s.width, width), width);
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
      } else if (free < 0 && box.style->direction == Direction::Rtl) {
        child.x += free;  // sticks out where lines end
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
  if (const auto w = ownWidth(box, s.width, containerWidth)) {
    box.width = *w;
  } else if (const auto other = widthFromHeight(box, containerHeight)) {
    box.width = *other;
  } else {
    const float available = containerWidth - box.margin.left - box.margin.right;
    box.width = shrinkToFit(box, available, containerWidth);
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
    if (fixed && !isRoot && !container.holdsFixed) {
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
    if (isRoot && (fixed || !container.holdsPositioned())) {
      area = {-container.x, -container.y, viewport_.width, viewport_.height};
    } else if (item.area) {
      area = *item.area;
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
                              (left ? *left : right || item.alignX > 0 ? 0 : std::max(0.f, staticX - area.x)) -
                              right.value_or(0);
      box.givenHeight = -1;
      if (s.height.isAuto && s.height.intrinsic == Intrinsic::None && top && bottom &&
          (s.aspectRatio <= 0 || (s.width.isAuto && !(left && right)))) {
        box.givenHeight = constrainHeight(box, area.h - *top - *bottom - marginsY, area.h);
      }
      if (const auto w = ownWidth(box, s.width, area.w)) {
        box.width = *w;
      } else if (const auto other = left && right ? std::nullopt : widthFromHeight(box, area.h)) {
        box.width = *other;
      } else if (left && right) {
        box.width = std::max(0.f, available);
      } else {
        box.width = shrinkToFit(box, available, area.w);
      }
      box.width = constrainWidth(box, box.width, area.w);
      layoutAsRoot(box, area.h);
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
            position(left, right, freeX, s.margin.left.isAuto, s.margin.right.isAuto,
                     staticX - area.x - item.alignX * (box.width + marginsX));
    box.y = area.y + box.margin.top +
            position(top, bottom, freeY, s.margin.top.isAuto, s.margin.bottom.isAuto,
                     staticY - area.y - item.alignY * (box.height + marginsY));
    box.insetArea = {box.x - area.x - box.margin.left, box.y - area.y - box.margin.top, area.w, area.h};
    container.positioned.push_back(&box);
  }
}

}  // namespace twb::layout
