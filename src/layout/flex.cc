#include <cmath>
#include <limits>

#include "layout/layout.h"

// Flexible boxes: https://www.w3.org/TR/css-flexbox-1/. "Main" is the axis in
// which the items follow each other, "cross" the other one. All sizes of items
// are those of their border boxes.

namespace twb::layout {

using namespace css;

namespace {

using Kind = Alignment::Kind;

constexpr float kInfinite = std::numeric_limits<float>::infinity();

struct Item {
  Box* box = nullptr;
  float base = 0;              // the size before growing and shrinking
  float least = 0, most = kInfinite;
  float main = 0, cross = 0;   // as used
  float mainMargins = 0, crossMargins = 0;
  float mainPosition = 0, crossPosition = 0;  // of the margin box, from the start of the container
  float ascent = 0;            // from where the cross axis starts to the baseline
  std::optional<float> baseline;  // from the top of the border box
  Kind align = Kind::Stretch;
  bool isSafe = false;
  bool isFrozen = false;

  float hypothetical() const { return std::max(least, std::min(base, most)); }
  float outerMain() const { return main + mainMargins; }
  float outerCross() const { return cross + crossMargins; }
};

struct FlexLine {
  size_t begin = 0, end = 0;
  float cross = 0, position = 0;
  float ascent = 0;  // of the items on a common baseline
};

// How much goes before the first of `n` things, and between them, to use up the free space.
struct Distribution {
  float before = 0, between = 0;
};

Distribution distribute(Alignment how, float free, size_t n, bool isReversed) {
  const auto count = static_cast<float>(n);
  Kind kind = how.kind;
  // With too little room, nothing goes in between; and "safe" content stays reachable.
  if (free < 0 && how.safety == Alignment::Safety::Safe) kind = Kind::Start;
  if (free < 0 || n < 2) {
    if (kind == Kind::SpaceBetween) kind = Kind::FlexStart;
    if (free < 0 && (kind == Kind::SpaceAround || kind == Kind::SpaceEvenly)) kind = Kind::Start;
  }
  const float start = isReversed ? free : 0, end = isReversed ? 0 : free;
  switch (kind) {
    case Kind::Center: return {free / 2, 0};
    case Kind::FlexEnd: return {free, 0};
    case Kind::Start:
    case Kind::Left:
    case Kind::SelfStart:
    case Kind::Baseline: return {start, 0};
    case Kind::End:
    case Kind::Right:
    case Kind::SelfEnd:
    case Kind::LastBaseline: return {end, 0};
    case Kind::SpaceBetween: return {0, free / (count - 1)};
    case Kind::SpaceAround: return {free / count / 2, free / count};
    case Kind::SpaceEvenly: return {free / (count + 1), free / (count + 1)};
    default: return {};
  }
}

std::vector<Box*> itemsOf(const Box& box) {
  std::vector<Box*> out;
  for (const auto& child : box.children) {
    if (!child->isOutOfFlow()) out.push_back(child.get());
  }
  const auto order = [](const Box* b) { return b->anonymous ? 0 : b->style->order; };
  std::stable_sort(out.begin(), out.end(), [&](const Box* a, const Box* b) { return order(a) < order(b); });
  return out;
}

}  // namespace

class FlexLayout {
 public:
  FlexLayout(BlockLayout& layout, Box& box)
      : layout_(layout), box_(box), style_(*box.style),
        isRow_(style_.flexDirection == FlexDirection::Row || style_.flexDirection == FlexDirection::RowReverse),
        isMultiLine_(style_.flexWrap != FlexWrap::Nowrap) {
    const bool isRtl = style_.direction == Direction::Rtl;
    const bool isBackward =
        style_.flexDirection == FlexDirection::RowReverse || style_.flexDirection == FlexDirection::ColumnReverse;
    // Whether the main axis starts at the right or at the bottom, and the cross axis likewise.
    isMainFlipped_ = isBackward != (isRow_ && isRtl);
    isMainReversed_ = isBackward;
    isCrossFlipped_ = (style_.flexWrap == FlexWrap::WrapReverse) != (!isRow_ && isRtl);
    isCrossReversed_ = style_.flexWrap == FlexWrap::WrapReverse;
  }

  float run(float containerHeight, float innerHeight) {
    containerHeight_ = containerHeight;
    width_ = box_.contentWidth();
    innerHeight_ = innerHeight;
    // The height of what is around, or its limits, may decide everything.
    layout_.usesHeight_ = true;
    mainSize_ = isRow_ ? width_ : innerHeight;
    crossSize_ = isRow_ ? innerHeight : width_;
    mainGap_ = gap(isRow_ ? style_.columnGap : style_.rowGap, isRow_ ? width_ : innerHeight);
    crossGap_ = gap(isRow_ ? style_.rowGap : style_.columnGap, isRow_ ? innerHeight : width_);

    for (Box* b : itemsOf(box_)) prepare(*b);
    breakLines();
    if (mainSize_ < 0) {
      float longest = 0;
      for (const FlexLine& line : lines_) longest = std::max(longest, hypotheticalMain(line));
      mainSize_ = limitedHeight(longest);
    }
    for (FlexLine& line : lines_) {
      resolveFlexibleLengths(line);
      for (size_t i = line.begin; i < line.end; ++i) sizeAcross(items_[i]);
      sizeLine(line);
    }
    placeLines();
    for (FlexLine& line : lines_) {
      for (size_t i = line.begin; i < line.end; ++i) alignAcross(items_[i], line);
      alignAlong(line);
    }
    finish();
    return box_.contentY() + (isRow_ ? crossSize_ : mainSize_);
  }

  ContentSizes contentSizes() {
    ContentSizes out;
    size_t n = 0;
    for (Box* b : itemsOf(box_)) {
      ContentSizes c = layout_.contentSizes(*b);
      if (isRow_ && !b->anonymous) {
        const ComputedStyle& s = *b->style;
        if (const Length& basis = s.flexBasis; !basis.isAuto && basis.percent == 0) {
          const float size = std::max(
              basis.px + (s.boxSizing == BoxSizing::BorderBox ? 0 : b->horizontalEdges()), b->horizontalEdges());
          if (s.flexGrow == 0) c.max = std::max(c.min, std::min(c.max, size));
          if (s.flexShrink == 0) c = {std::max(c.min, size), std::max(c.max, size)};
        }
      }
      const float margins = b->margin.left + b->margin.right;
      c.min += margins;
      c.max += margins;
      if (!isRow_) {
        out = {std::max(out.min, c.min), std::max(out.max, c.max)};
        continue;
      }
      out.max += c.max;
      out.min = isMultiLine_ ? std::max(out.min, c.min) : out.min + c.min;
      ++n;
    }
    if (n > 1) {
      const float gaps = gap(style_.columnGap, 0) * static_cast<float>(n - 1);
      out.max += gaps;
      if (!isMultiLine_) out.min += gaps;
    }
    return out;
  }

 private:
  // ---- The two axes ----

  float gap(const Length& l, float base) const { return l.isAuto ? 0 : std::max(0.f, l.resolve(std::max(0.f, base))); }
  float mainEdges(const Box& b) const { return isRow_ ? b.horizontalEdges() : b.verticalEdges(); }
  float crossEdges(const Box& b) const { return isRow_ ? b.verticalEdges() : b.horizontalEdges(); }
  // The style's edges at the start and end of an axis, as far as they are auto.
  std::pair<bool, bool> autoMargins(const Box& b, bool isMain) const {
    if (b.anonymous) return {false, false};
    const auto& m = b.style->margin;
    const bool isHorizontal = isMain == isRow_;
    std::pair<bool, bool> out = isHorizontal ? std::pair(m.left.isAuto, m.right.isAuto)
                                             : std::pair(m.top.isAuto, m.bottom.isAuto);
    if (isMain ? isMainFlipped_ : isCrossFlipped_) std::swap(out.first, out.second);
    return out;
  }
  // A height of contents within the limits of the container.
  float limitedHeight(float content) {
    const float edges = box_.verticalEdges();
    return std::max(0.f, layout_.constrainHeight(box_, content + edges, containerHeight_) - edges);
  }
  static bool isPlainAuto(const Length& l) { return l.isAuto && l.intrinsic == Intrinsic::None; }

  // Whether the item takes the size of its line.
  bool isStretched(const Item& item) const {
    const Box& b = *item.box;
    if (item.align != Kind::Stretch) return false;
    const auto [start, end] = autoMargins(b, false);
    if (start || end) return false;
    return b.anonymous || isPlainAuto(isRow_ ? b.style->height : b.style->width);
  }

  // The cross size of an item as far as it is known before its line is.
  std::optional<float> definiteCross(const Item& item) {
    Box& b = *item.box;
    if (!b.anonymous) {
      if (isRow_) {
        const ComputedStyle& s = *b.style;
        if (layout_.isUsable(s.height, innerHeight_)) {
          const float extra = s.boxSizing == BoxSizing::BorderBox ? 0 : b.verticalEdges();
          return layout_.constrainHeight(b, s.height.resolve(innerHeight_) + extra, innerHeight_);
        }
      } else if (const auto w = layout_.ownWidth(b, b.style->width, width_)) {
        return layout_.constrainWidth(b, *w, width_);
      }
    }
    if (crossSize_ >= 0 && !isMultiLine_ && isStretched(item)) return limitedCross(b, crossSize_ - item.crossMargins);
    return std::nullopt;
  }

  float limitedCross(Box& b, float size) {
    size = std::max(size, crossEdges(b));
    return isRow_ ? layout_.constrainHeight(b, size, innerHeight_) : layout_.constrainWidth(b, size, width_);
  }

  // ---- Sizes along the main axis ----

  // What the item needs for its contents.
  float contentMain(Item& item, const std::optional<float>& cross, bool isLeast) {
    Box& b = *item.box;
    if (b.kind == Box::Kind::Replaced) {
      if (isRow_) {
        layout_.sizeReplaced(b, width_, innerHeight_, std::nullopt, cross, {false, true});
        return b.width;
      }
      layout_.sizeReplaced(b, width_, innerHeight_, cross, std::nullopt, {true, false});
      return b.height;
    }
    const float ratio = b.anonymous ? 0 : b.style->aspectRatio;
    if (cross && ratio > 0 && !isLeast) {
      const bool isBorderBox = b.style->boxSizing == BoxSizing::BorderBox;
      const float across = isBorderBox ? *cross : std::max(0.f, *cross - crossEdges(b));
      return (isRow_ ? across * ratio : across / ratio) + (isBorderBox ? 0 : mainEdges(b));
    }
    if (isRow_) {
      const ContentSizes sizes = layout_.innerContentSizes(b);
      layout_.resolveEdges(b, width_);
      return isLeast ? sizes.min : sizes.max;
    }
    b.width = cross ? *cross : widthAcross(item);
    b.givenHeight = -1;
    layout_.measure(b, innerHeight_);
    return b.naturalHeight;
  }

  // For columns: the width of an item that is not stretched, or not yet.
  float widthAcross(Item& item) {
    Box& b = *item.box;
    return layout_.constrainWidth(b, layout_.shrinkToFit(b, width_ - item.crossMargins, width_), width_);
  }

  std::optional<float> ownMain(Box& b, const Length& l) {
    if (isRow_) return l.isAuto && l.intrinsic == Intrinsic::None ? std::nullopt : layout_.ownWidth(b, l, width_);
    if (!layout_.isUsable(l, mainSize_)) return std::nullopt;
    const float extra = b.style->boxSizing == BoxSizing::BorderBox ? 0 : b.verticalEdges();
    return std::max(l.resolve(mainSize_) + extra, b.verticalEdges());
  }

  void prepare(Box& b) {
    Item item;
    item.box = &b;
    b.givenHeight = -1;
    layout_.resolveEdges(b, width_);
    const ComputedStyle& s = *b.style;
    const float horizontal = b.margin.left + b.margin.right, vertical = b.margin.top + b.margin.bottom;
    item.mainMargins = isRow_ ? horizontal : vertical;
    item.crossMargins = isRow_ ? vertical : horizontal;
    const Alignment align = b.anonymous || s.alignSelf.kind == Kind::Auto ? style_.alignItems : s.alignSelf;
    item.align = align.kind == Kind::Normal ? Kind::Stretch : align.kind;
    item.isSafe = align.safety == Alignment::Safety::Safe;

    const auto cross = definiteCross(item);
    std::optional<float> base;
    if (!b.anonymous) {
      const Length& own = isRow_ ? s.width : s.height;
      if (!isPlainAuto(s.flexBasis)) {
        if (s.flexBasis.intrinsic != Intrinsic::Content) base = ownMain(b, s.flexBasis);
      } else {
        base = ownMain(b, own);
      }
      if (const auto most = ownMain(b, isRow_ ? s.maxWidth : s.maxHeight)) item.most = *most;
      const Length& least = isRow_ ? s.minWidth : s.minHeight;
      const Overflow overflow = isRow_ ? s.overflowX : s.overflowY;
      if (!isPlainAuto(least)) {
        const bool isContent = !isRow_ && least.intrinsic != Intrinsic::None;
        item.least = isContent ? contentMain(item, cross, true) : ownMain(b, least).value_or(0);
      } else if (overflow == Overflow::Visible || overflow == Overflow::Clip) {
        // Items do not get smaller than their contents, unless they are told to.
        item.least = std::min(contentMain(item, cross, true), item.most);
        if (const auto size = ownMain(b, own)) item.least = std::min(item.least, *size);
      }
    } else {
      item.least = contentMain(item, cross, true);
    }
    item.base = base ? *base : contentMain(item, cross, false);
    item.least = std::max(item.least, mainEdges(b));
    items_.push_back(item);
  }

  float hypotheticalMain(const FlexLine& line) const {
    float sum = mainGap_ * static_cast<float>(line.end - line.begin - 1);
    for (size_t i = line.begin; i < line.end; ++i) sum += items_[i].hypothetical() + items_[i].mainMargins;
    return sum;
  }

  void breakLines() {
    if (items_.empty()) return;
    float limit = isMultiLine_ ? mainSize_ : kInfinite;
    if (limit < 0) {  // a column that may grow, but perhaps not forever
      const bool isLimited = layout_.isUsable(style_.maxHeight, containerHeight_);
      limit = isLimited ? limitedHeight(kInfinite) : kInfinite;
    }
    FlexLine line;
    float used = 0;
    for (size_t i = 0; i < items_.size(); ++i) {
      const float size = items_[i].hypothetical() + items_[i].mainMargins;
      // Rounding must not break what was measured to fit exactly.
      if (i > line.begin && used + mainGap_ + size > limit + 0.01f) {
        line.end = i;
        lines_.push_back(line);
        line.begin = i;
        used = 0;
      }
      used += size + (i > line.begin ? mainGap_ : 0);
    }
    line.end = items_.size();
    lines_.push_back(line);
  }

  void resolveFlexibleLengths(const FlexLine& line) {
    const float available = mainSize_ - mainGap_ * static_cast<float>(line.end - line.begin - 1);
    float sum = 0;
    for (size_t i = line.begin; i < line.end; ++i) sum += items_[i].hypothetical() + items_[i].mainMargins;
    const bool grows = sum < available;
    const auto factor = [&](const Item& item) {
      if (item.box->anonymous) return grows ? 0.f : 1.f;
      return grows ? item.box->style->flexGrow : item.box->style->flexShrink;
    };
    const auto inner = [&](const Item& item) { return std::max(0.f, item.base - mainEdges(*item.box)); };
    for (size_t i = line.begin; i < line.end; ++i) {
      Item& item = items_[i];
      item.main = item.hypothetical();
      item.isFrozen = factor(item) == 0 || (grows ? item.base > item.main : item.base < item.main);
    }
    const auto freeSpace = [&] {
      float free = available;
      for (size_t i = line.begin; i < line.end; ++i) {
        free -= (items_[i].isFrozen ? items_[i].main : items_[i].base) + items_[i].mainMargins;
      }
      return free;
    };
    const float initial = freeSpace();
    // Every round freezes at least one item.
    for (size_t round = line.begin; round < line.end; ++round) {
      double factors = 0, scaled = 0;
      for (size_t i = line.begin; i < line.end; ++i) {
        if (items_[i].isFrozen) continue;
        factors += static_cast<double>(factor(items_[i]));
        scaled += static_cast<double>(factor(items_[i]) * inner(items_[i]));
      }
      if (factors == 0) break;
      double free = static_cast<double>(freeSpace());
      if (factors < 1) {
        const double part = static_cast<double>(initial) * factors;
        if (std::abs(part) < std::abs(free)) free = part;
      }
      double violation = 0;
      for (size_t i = line.begin; i < line.end; ++i) {
        Item& item = items_[i];
        if (item.isFrozen) continue;
        double size = static_cast<double>(item.base);
        if (grows) {
          size += free * static_cast<double>(factor(item)) / factors;
        } else if (scaled > 0) {
          size += free * static_cast<double>(factor(item) * inner(item)) / scaled;
        }
        const float target = finiteSize(size);
        item.main = std::max(item.least, std::min(target, item.most));
        violation += static_cast<double>(item.main - target);
      }
      for (size_t i = line.begin; i < line.end; ++i) {
        Item& item = items_[i];
        if (item.isFrozen) continue;
        const bool isAtLeast = item.main <= item.least, isAtMost = item.main >= item.most;
        item.isFrozen = violation == 0 || (violation > 0 ? isAtLeast : isAtMost);
      }
    }
  }

  static float finiteSize(double v) { return static_cast<float>(std::clamp(v, 0.0, 1e9)); }

  // ---- Sizes along the cross axis ----

  // Lays the item out with the sizes it has now.
  void layoutItem(Item& item, std::optional<float> cross) {
    Box& b = *item.box;
    if (b.kind == Box::Kind::Replaced) {
      layout_.sizeReplaced(b, width_, innerHeight_, isRow_ ? item.main : cross, isRow_ ? cross : item.main);
    } else {
      b.width = isRow_ ? item.main : cross ? *cross : widthAcross(item);
      b.givenHeight = isRow_ ? cross.value_or(kIndefinite) : item.main;
      item.baseline = layout_.measure(b, innerHeight_);
    }
    item.cross = isRow_ ? b.height : b.width;
  }

  void sizeAcross(Item& item) {
    layoutItem(item, definiteCross(item));
    if (sharesBaseline(item)) {
      item.ascent = item.box->margin.top + item.baseline.value_or(item.box->height);
      if (isCrossFlipped_) item.ascent = item.outerCross() - item.ascent;
    }
  }

  bool sharesBaseline(const Item& item) const { return isRow_ && item.align == Kind::Baseline; }

  void sizeLine(FlexLine& line) {
    if (crossSize_ >= 0 && !isMultiLine_) {
      line.cross = crossSize_;
    } else {
      float below = 0;
      for (size_t i = line.begin; i < line.end; ++i) {
        const Item& item = items_[i];
        if (sharesBaseline(item)) {
          line.ascent = std::max(line.ascent, item.ascent);
          below = std::max(below, item.outerCross() - item.ascent);
        } else {
          line.cross = std::max(line.cross, item.outerCross());
        }
      }
      line.cross = std::max(line.cross, line.ascent + below);
      if (!isMultiLine_ && isRow_) line.cross = limitedHeight(line.cross);
      return;
    }
    for (size_t i = line.begin; i < line.end; ++i) line.ascent = std::max(line.ascent, items_[i].ascent);
  }

  void placeLines() {
    float sum = lines_.empty() ? 0 : crossGap_ * static_cast<float>(lines_.size() - 1);
    for (const FlexLine& line : lines_) sum += line.cross;
    if (crossSize_ < 0) crossSize_ = limitedHeight(sum);
    if (!isMultiLine_) return;
    const float free = crossSize_ - sum;
    const Kind kind = style_.alignContent.kind;
    float at = 0, between = crossGap_;
    if (kind == Kind::Normal || kind == Kind::Stretch) {
      for (FlexLine& line : lines_) line.cross += std::max(0.f, free) / static_cast<float>(lines_.size());
    } else {
      const Distribution d = distribute(style_.alignContent, free, lines_.size(), isCrossReversed_);
      at = d.before;
      between += d.between;
    }
    for (FlexLine& line : lines_) {
      line.position = at;
      at += line.cross + between;
    }
  }

  void alignAcross(Item& item, const FlexLine& line) {
    if (isStretched(item)) {
      const float size = limitedCross(*item.box, line.cross - item.crossMargins);
      if (size != item.cross || (item.box->givenHeight < 0 && isRow_)) layoutItem(item, size);
    }
    const float free = line.cross - item.outerCross();
    const auto [startsAuto, endsAuto] = autoMargins(*item.box, false);
    float offset = 0;
    if (startsAuto || endsAuto) {
      if (free > 0) offset = startsAuto ? endsAuto ? free / 2 : free : 0;
      // What does not fit sticks out at the end.
    } else if (sharesBaseline(item)) {
      offset = line.ascent - item.ascent;
    } else {
      offset = offsetFor(item, free);
    }
    item.crossPosition = line.position + offset;
  }

  float offsetFor(const Item& item, float free) const {
    // The physical sides: self-start follows the direction of the item.
    const float start = isCrossReversed_ ? free : 0, end = isCrossReversed_ ? 0 : free;
    if (free < 0 && item.isSafe) return start;
    const bool isSelfFlipped =
        !isRow_ && !item.box->anonymous && item.box->style->direction != style_.direction;
    switch (item.align) {
      case Kind::Center: return free / 2;
      case Kind::FlexEnd: return free;
      case Kind::Baseline:
      case Kind::Start: return start;
      case Kind::End:
      case Kind::LastBaseline: return end;
      case Kind::SelfStart: return isSelfFlipped ? end : start;
      case Kind::SelfEnd: return isSelfFlipped ? start : end;
      default: return 0;
    }
  }

  // ---- Positions along the main axis ----

  void alignAlong(const FlexLine& line) {
    const size_t n = line.end - line.begin;
    float free = mainSize_ - mainGap_ * static_cast<float>(n - 1);
    int autos = 0;
    for (size_t i = line.begin; i < line.end; ++i) {
      free -= items_[i].outerMain();
      const auto [start, end] = autoMargins(*items_[i].box, true);
      autos += start + end;
    }
    Distribution d;
    if (autos == 0 || free <= 0) d = distribute(justification(), free, n, isMainReversed_);
    const float share = autos > 0 && free > 0 ? free / static_cast<float>(autos) : 0;
    float at = d.before;
    for (size_t i = line.begin; i < line.end; ++i) {
      Item& item = items_[i];
      const auto [start, end] = autoMargins(*item.box, true);
      if (start) at += share;
      item.mainPosition = at;
      at += item.outerMain() + (end ? share : 0) + mainGap_ + d.between;
    }
  }

  // With "left" and "right" as the side that they are on.
  Alignment justification() const {
    Alignment a = style_.justifyContent;
    const bool isRtl = isRow_ && style_.direction == Direction::Rtl;
    if (a.kind == Kind::Left) a.kind = isRtl ? Kind::End : Kind::Start;
    if (a.kind == Kind::Right) a.kind = isRow_ && !isRtl ? Kind::End : Kind::Start;
    return a;
  }

  void finish() {
    for (Item& item : items_) {
      Box& b = *item.box;
      float main = item.mainPosition, cross = item.crossPosition;
      if (isMainFlipped_) main = mainSize_ - main - item.outerMain();
      if (isCrossFlipped_) cross = crossSize_ - cross - item.outerCross();
      b.x = box_.contentX() + (isRow_ ? main : cross) + b.margin.left;
      b.y = box_.contentY() + (isRow_ ? cross : main) + b.margin.top;
      // The sizes are final now; this notes what is still to be positioned.
      if (b.kind != Box::Kind::Replaced) layout_.layoutAsRoot(b, innerHeight_);
      box_.blocks.push_back(&b);
    }
    for (const auto& child : box_.children) {
      if (child->isOutOfFlow()) placeOutOfFlow(*child);
    }
  }

  // As if the box were the only item.
  void placeOutOfFlow(Box& b) {
    const Alignment own = b.style->alignSelf.kind == Kind::Auto ? style_.alignItems : b.style->alignSelf;
    const auto fraction = [](Alignment how, bool isReversed, bool isFlipped) {
      const float at = distribute(how, 1, 1, isReversed).before;
      return isFlipped ? 1 - at : at;
    };
    const float main = fraction(justification(), isMainReversed_, isMainFlipped_);
    const float cross = fraction(own, isCrossReversed_, isCrossFlipped_);
    const float x = isRow_ ? main : cross, y = isRow_ ? cross : main;
    const float height = isRow_ ? crossSize_ : mainSize_;
    layout_.pending_.push_back({&b, &box_, box_.contentX() + x * width_, box_.contentY() + y * height, x, y});
  }

  BlockLayout& layout_;
  Box& box_;
  const ComputedStyle& style_;
  const bool isRow_, isMultiLine_;
  bool isMainFlipped_ = false, isMainReversed_ = false, isCrossFlipped_ = false, isCrossReversed_ = false;
  float containerHeight_ = 0, innerHeight_ = 0, width_ = 0;
  float mainSize_ = 0, crossSize_ = 0;  // of the content box; negative: not known yet
  float mainGap_ = 0, crossGap_ = 0;
  std::vector<Item> items_;
  std::vector<FlexLine> lines_;
};

float layoutFlex(BlockLayout& layout, Box& box, float containerHeight, float innerHeight) {
  return FlexLayout(layout, box).run(containerHeight, innerHeight);
}

ContentSizes flexContentSizes(BlockLayout& layout, Box& box) { return FlexLayout(layout, box).contentSizes(); }

}  // namespace twb::layout
