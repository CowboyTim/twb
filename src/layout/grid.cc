#include <cmath>
#include <limits>
#include <map>
#include <numeric>

#include "layout/layout.h"

// Grids: https://www.w3.org/TR/css-grid-2/, without subgrids. Everything is
// done twice, first for the columns and then for the rows, which need to know
// how wide the items are.

namespace twb::layout {

using namespace css;

namespace {

using Kind = Alignment::Kind;
using Breadth = TrackBreadth::Kind;

constexpr float kInfinite = std::numeric_limits<float>::infinity();
// Lines further out than this are moved here.
constexpr int kMaxLine = 10000;

enum Axis : size_t { kColumns, kRows };

// What the room for the tracks is: a size, or a question about them.
enum class Room { Known, Unknown, MinContent, MaxContent };

struct Track {
  Breadth min = Breadth::Auto, max = Breadth::Auto;
  float minLength = 0, maxLength = 0, flex = 0;
  float fitLimit = kInfinite;  // of fit-content()
  bool isRepeated = false;     // by auto-fit: goes away if nothing is in there
  bool isCollapsed = false;

  float base = 0, limit = kInfinite;
  bool growsForever = false, isTouched = false;
  float planned = 0, extra = 0;  // while sharing out space
  float position = 0;

  bool isFlexible() const { return max == Breadth::Fraction; }
  bool hasContentMin() const { return min != Breadth::Length; }
  bool hasContentMax() const { return max != Breadth::Length && max != Breadth::Fraction; }
};

struct Range {
  int start = 0, end = 0;
  int size() const { return end - start; }
};

struct Contribution {
  float least = 0, min = 0, max = 0;  // of the margin box
};

struct Item {
  Box* box = nullptr;
  Range at[2];  // lines, counted from the first of the explicit grid and later from that of the whole one
  Alignment align[2];
  std::optional<Contribution> needs[2];
  std::optional<float> baseline;
  float shim = 0;  // what goes above it to share a baseline
  bool isFixed[2] = {false, false};  // the place, before anything has been placed automatically
};

bool isPlainAuto(const Length& l) { return l.isAuto && l.intrinsic == Intrinsic::None; }

// One of the two axes, with its tracks and the names of its lines.
struct GridAxis {
  std::vector<Track> tracks;
  int before = 0;         // implicit tracks in front of the explicit ones
  int explicitCount = 0;
  std::vector<LineNames> lineNames;  // of the explicit lines
  std::map<std::string, std::vector<int>, std::less<>> named;
  float gap = 0;
  bool isRelative = false;  // to a size that is not known

  const std::vector<int>* linesOf(const std::string& name) const {
    const auto it = named.find(name);
    return it == named.end() ? nullptr : &it->second;
  }
  // The n-th line with a name; from the end if that is negative. All lines
  // outside the explicit grid are taken to have it.
  int lineNamed(const std::string& name, int n) const {
    const auto* lines = linesOf(name);
    const int count = lines ? static_cast<int>(lines->size()) : 0;
    if (n > 0) return n <= count ? (*lines)[static_cast<size_t>(n - 1)] : explicitCount + (n - count);
    n = -n;
    return n <= count ? (*lines)[static_cast<size_t>(count - n)] : -(n - count);
  }
  int lineOf(const GridLine& l, bool isStart) const {
    int line;
    if (l.name.empty()) {
      line = l.number > 0 ? l.number - 1 : explicitCount + 1 + l.number;
    } else {
      const auto* area = l.number == 0 ? linesOf(l.name + (isStart ? "-start" : "-end")) : nullptr;
      line = area ? area->front() : lineNamed(l.name, l.number == 0 ? 1 : l.number);
    }
    return std::clamp(line, -kMaxLine, kMaxLine);
  }
  // The other end of an item that spans a number of lines, perhaps only those with a name.
  int across(int from, const GridLine& span, bool isForward) const {
    const int n = std::clamp(span.number, 1, kMaxLine);
    if (span.name.empty()) return isForward ? from + n : from - n;
    const auto* lines = linesOf(span.name);
    int left = n;
    if (lines && isForward) {
      for (const int l : *lines) {
        if (l > from && --left == 0) return l;
      }
    } else if (lines) {
      for (auto it = lines->rbegin(); it != lines->rend(); ++it) {
        if (*it < from && --left == 0) return *it;
      }
    }
    return isForward ? std::max(from, explicitCount) + left : std::min(from, 0) - left;
  }

  float gapsIn(const Range& r) const {
    int shown = 0;
    for (int i = r.start; i < r.end; ++i) shown += !tracks[static_cast<size_t>(i)].isCollapsed;
    return shown > 1 ? gap * static_cast<float>(shown - 1) : 0;
  }
  Range all() const { return {0, static_cast<int>(tracks.size())}; }
  float sum() const {
    return std::accumulate(tracks.begin(), tracks.end(), gapsIn(all()), [](float a, const Track& t) { return a + t.base; });
  }
};

// Which cells are taken. "Major" is the axis along which the grid grows.
class Occupied {
 public:
  void add(const Range& major, const Range& minor) {
    if (rows_.size() < static_cast<size_t>(major.end)) rows_.resize(static_cast<size_t>(major.end));
    for (int i = major.start; i < major.end; ++i) rows_[static_cast<size_t>(i)].push_back(minor);
  }
  // Where `span` cells in a row are free in all of these rows, from `at` on.
  int firstFree(const Range& major, int at, int span) const {
    const auto end = std::min(static_cast<size_t>(major.end), rows_.size());
    for (bool moved = true; moved;) {
      moved = false;
      for (auto i = static_cast<size_t>(major.start); i < end; ++i) {
        for (const Range& r : rows_[i]) {
          if (r.start >= at + span || r.end <= at) continue;
          at = r.end;
          moved = true;
        }
      }
    }
    return at;
  }

 private:
  std::vector<std::vector<Range>> rows_;
};

}  // namespace

class GridLayout {
 public:
  GridLayout(BlockLayout& layout, Box& box)
      : layout_(layout), box_(box), style_(*box.style), grid_(style_.grid ? *style_.grid : kPlain),
        isRtl_(style_.direction == Direction::Rtl) {}

  float run(float containerHeight, float innerHeight) {
    containerHeight_ = containerHeight;
    layout_.usesHeight_ = true;
    width_ = box_.contentWidth();
    height_ = innerHeight;
    prepare(width_, innerHeight);
    sizeTracks(kColumns, Room::Known, width_);
    place(kColumns, width_);
    sizeTracks(kRows, innerHeight < 0 ? Room::Unknown : Room::Known, innerHeight);
    if (height_ < 0) {
      height_ = limitedHeight(axes_[kRows].sum());
      if (axes_[kRows].isRelative) {
        // Percentages are of what came out.
        startTracks(kRows, height_);
        sizeTracks(kRows, Room::Known, height_);
      }
    }
    place(kRows, height_);
    finish();
    noteSizes();
    return box_.contentY() + height_;
  }

  ContentSizes contentSizes() {
    prepare(kIndefinite, kIndefinite);
    ContentSizes out;
    sizeTracks(kColumns, Room::MinContent, kIndefinite);
    out.min = axes_[kColumns].sum();
    startTracks(kColumns, kIndefinite);
    sizeTracks(kColumns, Room::MaxContent, kIndefinite);
    out.max = std::max(out.min, axes_[kColumns].sum());
    return out;
  }

 private:
  static size_t index(int i) { return static_cast<size_t>(i); }

  float limitedHeight(float content) {
    const float edges = box_.verticalEdges();
    return std::max(0.f, layout_.constrainHeight(box_, content + edges, containerHeight_) - edges);
  }

  // ---- The tracks ----

  const TrackList& listOf(Axis a) const { return a == kColumns ? grid_.columns : grid_.rows; }

  // How often a part of the list has to be repeated to fill the container.
  int repetitions(Axis a, float room) const {
    const TrackList& list = listOf(a);
    if (list.repeat == TrackList::Repeat::None) return 0;
    bool isLeast = false;  // rather than the most that fits
    if (room < 0) {
      const auto limit = [&](const Length& l) -> std::optional<float> {
        const float container = a == kColumns ? kIndefinite : containerHeight_;
        if (l.isAuto || (l.percent != 0 && container < 0)) return std::nullopt;
        const float edges = a == kColumns ? box_.horizontalEdges() : box_.verticalEdges();
        return std::max(0.f, l.resolve(container) - (style_.boxSizing == BoxSizing::BorderBox ? edges : 0));
      };
      const auto least = limit(a == kColumns ? style_.minWidth : style_.minHeight);
      if (const auto most = limit(a == kColumns ? style_.maxWidth : style_.maxHeight)) {
        room = std::max(*most, least.value_or(0));
      } else if (least && *least > 0) {
        room = *least;
        isLeast = true;
      } else {
        return 1;
      }
    }
    const float gap = gapOf(a, room);
    const auto sizeOf = [&](const TrackSize& s) {
      const auto known = [&](const TrackBreadth& b) { return b.kind == Breadth::Length ? std::max(0.f, b.length.resolve(room)) : -1; };
      const float min = known(s.min), max = known(s.max);
      return max < 0 ? std::max(0.f, min) : std::max(min, max);
    };
    float once = 0, others = -gap;
    for (const TrackSize& s : list.repeated) once += std::max(1.f, sizeOf(s)) + gap;
    for (const TrackSize& s : list.tracks) others += sizeOf(s) + gap;
    const float n = (room - others) / once;
    const float whole = isLeast ? std::ceil(n - 0.001f) : std::floor(n + 0.001f);
    const auto most = static_cast<float>(kMaxLine) / static_cast<float>(list.repeated.size());
    return static_cast<int>(std::clamp(whole, 1.f, std::max(1.f, most)));
  }

  float gapOf(Axis a, float room) const {
    const Length& l = a == kColumns ? style_.columnGap : style_.rowGap;
    return l.isAuto ? 0 : std::max(0.f, l.resolve(std::max(0.f, room)));
  }

  // The tracks that the style lists, and the names of all lines.
  void prepareAxis(Axis a, float room) {
    GridAxis& axis = axes_[a];
    const TrackList& list = listOf(a);
    std::vector<TrackSize>& sizes = sizes_[a];
    repeats_[a] = {static_cast<int>(list.repeatAt), 0};
    if (list.repeat == TrackList::Repeat::None) {
      sizes = list.tracks;
      axis.lineNames = list.names;
    } else {
      const int n = repetitions(a, room);
      const auto at = static_cast<std::ptrdiff_t>(list.repeatAt);
      LineNames pending;
      const auto name = [&](const LineNames& names) { pending.insert(pending.end(), names.begin(), names.end()); };
      const auto add = [&](const TrackSize& s) {
        axis.lineNames.push_back(std::exchange(pending, {}));
        sizes.push_back(s);
      };
      for (std::ptrdiff_t i = 0; i < at; ++i) {
        name(list.names[index(static_cast<int>(i))]);
        add(list.tracks[index(static_cast<int>(i))]);
      }
      name(list.names[list.repeatAt]);
      for (int r = 0; r < n; ++r) {
        for (size_t i = 0; i < list.repeated.size(); ++i) {
          name(list.repeatedNames[i]);
          add(list.repeated[i]);
        }
        name(list.repeatedNames.back());
      }
      repeats_[a].end = repeats_[a].start + n * static_cast<int>(list.repeated.size());
      for (size_t i = list.repeatAt; i < list.tracks.size(); ++i) {
        name(list.names[i + 1]);
        add(list.tracks[i]);
      }
      name(list.names.back());
      axis.lineNames.push_back(std::move(pending));
    }
    const GridAreas& areas = grid_.areas;
    const size_t inAreas = a == kColumns ? areas.columns : areas.rows();
    axis.explicitCount = static_cast<int>(std::max(sizes.size(), inAreas));
    axis.lineNames.resize(index(axis.explicitCount) + 1);
    for (size_t i = 0; i < areas.cells.size(); ++i) {
      const std::string& cell = areas.cells[i];
      if (cell.empty()) continue;
      const size_t x = i % areas.columns, y = i / areas.columns;
      const auto isSame = [&](size_t cx, size_t cy) { return cx < areas.columns && cy < areas.rows() && areas.cells[cy * areas.columns + cx] == cell; };
      if ((x > 0 && isSame(x - 1, y)) || (y > 0 && isSame(x, y - 1))) continue;  // not its first cell
      size_t end = a == kColumns ? x : y;
      while (a == kColumns ? isSame(end, y) : isSame(x, end)) ++end;
      axis.named[cell + "-start"].push_back(static_cast<int>(a == kColumns ? x : y));
      axis.named[cell + "-end"].push_back(static_cast<int>(end));
    }
    for (size_t i = 0; i < axis.lineNames.size(); ++i) {
      for (const std::string& name : axis.lineNames[i]) axis.named[name].push_back(static_cast<int>(i));
    }
    for (auto& [name, lines] : axis.named) {
      std::sort(lines.begin(), lines.end());
      lines.erase(std::unique(lines.begin(), lines.end()), lines.end());
    }
  }

  // The size in the style of a track, counted from the first explicit line.
  TrackSize styleOf(Axis a, int i) const {
    const auto& sizes = sizes_[a];
    if (i >= 0 && index(i) < sizes.size()) return sizes[index(i)];
    const auto& pattern = a == kColumns ? grid_.autoColumns : grid_.autoRows;
    if (pattern.empty()) return {};
    const int n = static_cast<int>(pattern.size());
    return i < 0 ? pattern[index(n - 1 - (-1 - i) % n)] : pattern[(index(i) - sizes.size()) % pattern.size()];
  }

  // Gives the tracks the sizes that they start with.
  void startTracks(Axis a, float room) {
    GridAxis& axis = axes_[a];
    axis.gap = gapOf(a, room);
    axis.isRelative = room < 0 && (a == kColumns ? style_.columnGap : style_.rowGap).percent != 0;
    for (size_t i = 0; i < axis.tracks.size(); ++i) {
      Track& t = axis.tracks[i];
      const int number = static_cast<int>(i) - axis.before;
      const TrackSize s = styleOf(a, number);
      const auto length = [&](const Length& l) -> std::optional<float> {
        if (l.percent != 0 && room < 0) {
          axis.isRelative = true;
          return std::nullopt;
        }
        return std::max(0.f, l.resolve(room));
      };
      const bool isCollapsed = t.isCollapsed;
      t = {};
      t.isCollapsed = isCollapsed;
      t.isRepeated = listOf(a).repeat == TrackList::Repeat::Fit && number >= repeats_[a].start && number < repeats_[a].end;
      if (isCollapsed) {
        t.min = t.max = Breadth::Length;
        t.limit = 0;
        continue;
      }
      t.min = s.min.kind == Breadth::Fraction ? Breadth::Auto : s.min.kind;
      t.max = s.max.kind;
      t.flex = s.max.fraction;
      if (t.min == Breadth::Length) {
        const auto v = length(s.min.length);
        v ? t.minLength = *v : (t.min = Breadth::Auto, 0.f);
      }
      if (t.max == Breadth::Length) {
        const auto v = length(s.max.length);
        v ? t.maxLength = *v : (t.max = Breadth::Auto, 0.f);
      }
      if (s.hasLimit) t.fitLimit = length(s.limit).value_or(kInfinite);
      t.base = t.minLength;
      if (t.max == Breadth::Length) {
        t.limit = std::max(t.base, t.maxLength);
      } else if (t.isFlexible()) {
        t.limit = t.base;
      }
    }
  }

  // ---- Which item goes where ----

  // Without a place, the range starts at 0.
  bool resolve(Axis a, const GridLine& start, const GridLine& end, Range& out) const {
    using LineKind = GridLine::Kind;
    const GridAxis& axis = axes_[a];
    if (start.kind == LineKind::Line && end.kind == LineKind::Line) {
      out = {axis.lineOf(start, true), axis.lineOf(end, false)};
      if (out.start > out.end) std::swap(out.start, out.end);
      if (out.start == out.end) ++out.end;
    } else if (start.kind == LineKind::Line) {
      out.start = axis.lineOf(start, true);
      out.end = end.kind == LineKind::Span ? axis.across(out.start, end, true) : out.start + 1;
    } else if (end.kind == LineKind::Line) {
      out.end = axis.lineOf(end, false);
      out.start = start.kind == LineKind::Span ? axis.across(out.end, start, false) : out.end - 1;
    } else {
      const GridLine& span = start.kind == LineKind::Span ? start : end;
      const bool isNumber = span.kind == LineKind::Span && span.name.empty();
      out = {0, isNumber ? std::clamp(span.number, 1, kMaxLine) : 1};
      return false;
    }
    out.start = std::clamp(out.start, -kMaxLine, kMaxLine - 1);
    out.end = std::clamp(out.end, out.start + 1, kMaxLine);
    return true;
  }

  bool resolve(Axis a, const Box& b, Range& out) const {
    static const auto* automatic = new GridPlacement();
    const GridPlacement& p = b.anonymous || !b.style->gridPlacement ? *automatic : *b.style->gridPlacement;
    return a == kColumns ? resolve(a, p.columnStart, p.columnEnd, out) : resolve(a, p.rowStart, p.rowEnd, out);
  }

  void collectItems() {
    for (const auto& child : box_.children) {
      if (child->isOutOfFlow()) continue;
      Item item;
      item.box = child.get();
      const ComputedStyle& s = *child->style;
      const bool isAnonymous = child->anonymous;
      item.align[kColumns] = isAnonymous || s.justifySelf.kind == Kind::Auto ? style_.justifyItems : s.justifySelf;
      item.align[kRows] = isAnonymous || s.alignSelf.kind == Kind::Auto ? style_.alignItems : s.alignSelf;
      for (const Axis a : {kColumns, kRows}) item.isFixed[a] = resolve(a, *child, item.at[a]);
      items_.push_back(std::move(item));
    }
    const auto order = [](const Item& i) { return i.box->anonymous ? 0 : i.box->style->order; };
    std::stable_sort(items_.begin(), items_.end(), [&](const Item& a, const Item& b) { return order(a) < order(b); });
  }

  void placeItems() {
    const Axis major = grid_.isColumnFlow ? kColumns : kRows, minor = grid_.isColumnFlow ? kRows : kColumns;
    // The grid as far as it is known: with everything that says where it is.
    Range extent[2];
    for (const Axis a : {kColumns, kRows}) {
      extent[a] = {0, axes_[a].explicitCount};
      for (const Item& item : items_) {
        if (!item.isFixed[a]) continue;
        extent[a] = {std::min(extent[a].start, item.at[a].start), std::max(extent[a].end, item.at[a].end)};
      }
      axes_[a].before = -extent[a].start;
      extent[a].end -= extent[a].start;
      extent[a].start = 0;
    }
    for (Item& item : items_) {
      for (const Axis a : {kColumns, kRows}) {
        if (!item.isFixed[a]) continue;
        item.at[a].start += axes_[a].before;
        item.at[a].end += axes_[a].before;
      }
    }
    Occupied occupied;
    const auto settle = [&](Item& item) {
      occupied.add(item.at[major], item.at[minor]);
      for (const Axis a : {kColumns, kRows}) extent[a].end = std::max(extent[a].end, item.at[a].end);
    };
    const auto moveTo = [](Range& r, int start) { r = {start, start + r.size()}; };

    for (Item& item : items_) {
      if (item.isFixed[major] && item.isFixed[minor]) settle(item);
    }
    std::map<int, int> next;  // per major track, for items of which only that is given
    for (Item& item : items_) {
      if (!item.isFixed[major] || item.isFixed[minor]) continue;
      int& from = next[item.at[major].start];
      moveTo(item.at[minor], occupied.firstFree(item.at[major], grid_.isDense ? 0 : from, item.at[minor].size()));
      if (!grid_.isDense) from = item.at[minor].end;
      settle(item);
    }
    for (const Item& item : items_) {
      if (!item.isFixed[minor]) extent[minor].end = std::max(extent[minor].end, item.at[minor].size());
    }

    int atMajor = 0, atMinor = 0;
    // With "dense", where the last item with the same spans went. Before that, there was no room.
    std::map<std::pair<int, int>, std::pair<int, int>> lastOf;
    std::map<std::pair<int, int>, int> lastIn;
    for (Item& item : items_) {
      if (item.isFixed[major]) continue;
      const int span = item.at[minor].size(), depth = item.at[major].size();
      if (item.isFixed[minor]) {
        const int column = item.at[minor].start;
        if (grid_.isDense) {
          atMajor = lastIn[{column, span * kMaxLine * 2 + depth}];
        } else if (column < atMinor) {
          ++atMajor;
        }
        while (occupied.firstFree({atMajor, atMajor + depth}, column, span) != column) ++atMajor;
        if (grid_.isDense) lastIn[{column, span * kMaxLine * 2 + depth}] = atMajor;
        atMinor = column;
      } else {
        if (grid_.isDense) std::tie(atMajor, atMinor) = lastOf[{span, depth}];
        while (true) {
          atMinor = occupied.firstFree({atMajor, atMajor + depth}, atMinor, span);
          if (atMinor + span <= extent[minor].end) break;
          atMinor = 0;
          ++atMajor;
        }
        if (grid_.isDense) lastOf[{span, depth}] = {atMajor, atMinor};
        moveTo(item.at[minor], atMinor);
      }
      moveTo(item.at[major], atMajor);
      settle(item);
    }
    for (const Axis a : {kColumns, kRows}) axes_[a].tracks.resize(index(extent[a].end));
  }

  void prepare(float width, float height) {
    prepareAxis(kColumns, width);
    prepareAxis(kRows, height);
    collectItems();
    placeItems();
    for (const Axis a : {kColumns, kRows}) {
      startTracks(a, a == kColumns ? width : height);
      GridAxis& axis = axes_[a];
      if (listOf(a).repeat != TrackList::Repeat::Fit) continue;
      std::vector<int> change(axis.tracks.size() + 1);
      for (const Item& item : items_) {
        ++change[index(item.at[a].start)];
        --change[index(item.at[a].end)];
      }
      int inside = 0;
      for (size_t i = 0; i < axis.tracks.size(); ++i) {
        inside += change[i];
        axis.tracks[i].isCollapsed = inside == 0 && axis.tracks[i].isRepeated;
      }
      startTracks(a, a == kColumns ? width : height);
    }
  }

  // ---- What the items need ----

  float marginsOf(Axis a, const Box& b) const {
    return a == kColumns ? b.margin.left + b.margin.right : b.margin.top + b.margin.bottom;
  }

  static std::pair<bool, bool> autoMargins(Axis a, const Box& b) {
    if (b.anonymous) return {false, false};
    const auto& m = b.style->margin;
    return a == kColumns ? std::pair(m.left.isAuto, m.right.isAuto) : std::pair(m.top.isAuto, m.bottom.isAuto);
  }

  // Whether the item gets as large as its area.
  bool isStretched(Axis a, const Item& item) const {
    const Box& b = *item.box;
    const Kind kind = item.align[a].kind;
    if (kind != Kind::Normal && kind != Kind::Stretch) return false;
    const auto [start, end] = autoMargins(a, b);
    if (start || end) return false;
    if (kind == Kind::Normal && b.kind == Box::Kind::Replaced) return false;
    if (b.anonymous) return true;
    const ComputedStyle& s = *b.style;
    if (!isPlainAuto(a == kColumns ? s.width : s.height)) return false;
    return kind == Kind::Stretch || a == kColumns || s.aspectRatio <= 0;
  }

  // The size of the tracks that an item is in.
  float areaOf(Axis a, const Item& item) const {
    const GridAxis& axis = axes_[a];
    const Track &first = axis.tracks[index(item.at[a].start)], &last = axis.tracks[index(item.at[a].end - 1)];
    return last.position + last.base - first.position;
  }

  // Lays the item out in an area of this size. The height may be unknown.
  void layoutItem(Item& item, float width, float height, bool isFinal) {
    Box& b = *item.box;
    b.givenHeight = -1;
    layout_.resolveEdges(b, width);
    const float marginsX = marginsOf(kColumns, b), marginsY = marginsOf(kRows, b);
    std::optional<float> wide, high;
    if (isStretched(kColumns, item)) wide = std::max(0.f, width - marginsX);
    if (height >= 0 && isStretched(kRows, item)) high = std::max(0.f, height - marginsY - item.shim);
    if (high) high = layout_.constrainHeight(b, *high, height);
    if (b.kind == Box::Kind::Replaced) {
      if (wide) wide = layout_.constrainWidth(b, *wide, width);
      layout_.sizeReplaced(b, width, height, wide, high);
      return;
    }
    if (const auto own = b.anonymous ? std::nullopt : layout_.ownWidth(b, b.style->width, width)) {
      b.width = *own;
    } else if (wide) {
      b.width = *wide;
    } else if (const auto other = b.anonymous ? std::nullopt : layout_.widthFromHeight(b, height)) {
      b.width = *other;
    } else {
      b.width = layout_.shrinkToFit(b, width - marginsX, width);
    }
    b.width = layout_.constrainWidth(b, b.width, width);
    if (high) b.givenHeight = *high;
    if (isFinal) {
      layout_.layoutAsRoot(b, height);
    } else {
      item.baseline = layout_.measure(b, height);
    }
  }

  // What is certain about the room that the item will get, for the size that it
  // takes of its own accord.
  std::optional<float> cap(Axis a, const Item& item) const {
    float sum = axes_[a].gapsIn(item.at[a]);
    for (int i = item.at[a].start; i < item.at[a].end; ++i) {
      const Track& t = axes_[a].tracks[index(i)];
      if (t.max != Breadth::Length) return std::nullopt;
      sum += t.maxLength;
    }
    return sum;
  }

  const Contribution& needsOf(Axis a, Item& item) {
    if (item.needs[a]) return *item.needs[a];
    Box& b = *item.box;
    const ComputedStyle& s = *b.style;
    Contribution c;
    float margins = 0, edges = 0;
    if (a == kColumns) {
      const ContentSizes sizes = layout_.contentSizes(b);
      margins = marginsOf(a, b);
      edges = b.horizontalEdges();
      c.min = sizes.min + margins;
      c.max = sizes.max + margins;
    } else {
      layoutItem(item, areaOf(kColumns, item), kIndefinite, false);
      margins = marginsOf(a, b) + item.shim;
      edges = b.verticalEdges();
      c.min = c.max = b.height + margins;
    }
    c.least = c.min;
    const Length& size = a == kColumns ? s.width : s.height;
    const Length& least = a == kColumns ? s.minWidth : s.minHeight;
    if (b.anonymous || isPlainAuto(size) || size.percent != 0) {
      const Overflow overflow = a == kColumns ? s.overflowX : s.overflowY;
      bool hasAuto = false, hasFlexible = false;
      for (int i = item.at[a].start; i < item.at[a].end; ++i) {
        const Track& t = axes_[a].tracks[index(i)];
        hasAuto |= t.min == Breadth::Auto;
        hasFlexible |= t.isFlexible();
      }
      if (!b.anonymous && !isPlainAuto(least)) {
        const float extra = s.boxSizing == BoxSizing::BorderBox ? 0 : edges;
        if (least.intrinsic == Intrinsic::None) c.least = std::max(edges, least.percent == 0 ? least.px + extra : 0) + margins;
      } else if (!b.anonymous && overflow != Overflow::Visible && overflow != Overflow::Clip) {
        c.least = edges + margins;
      } else if (!hasAuto || (hasFlexible && item.at[a].size() > 1)) {
        c.least = edges + margins;
      } else if (const auto most = cap(a, item)) {
        c.least = std::max(edges + margins, std::min(c.least, *most));
      }
      c.least = std::min(c.least, std::max(c.min, edges + margins));
    }
    item.needs[a] = c;
    return *item.needs[a];
  }

  // ---- Sizing tracks ----

  // Shares out space equally, or by a weight, but none gets more than it has room for.
  template <typename RoomOf, typename WeightOf>
  static float share(const std::vector<Track*>& tracks, float space, RoomOf roomOf, WeightOf weightOf) {
    std::vector<Track*> open;
    for (Track* t : tracks) {
      if (roomOf(*t) - t->extra > 0) open.push_back(t);
    }
    while (space > 0.001f && !open.empty()) {
      float weights = 0;
      for (const Track* t : open) weights += weightOf(*t);
      if (weights <= 0) break;
      const float each = space / weights;
      bool isAnyFull = false;
      std::erase_if(open, [&](Track* t) {
        const float wanted = each * weightOf(*t), room = roomOf(*t) - t->extra;
        if (wanted < room) return false;
        isAnyFull = true;
        t->extra += room;
        space -= room;
        return true;
      });
      if (isAnyFull) continue;
      for (Track* t : open) t->extra += each * weightOf(*t);
      space = 0;
    }
    return std::max(0.f, space);
  }

  // Raises the sizes of the tracks that `isAffected` picks, until each of the
  // items has what it wants. Space that does not fit within the limits goes to
  // those that `takesMore` picks.
  template <typename IsAffected, typename Wanted, typename TakesMore>
  void raise(Axis a, std::span<Item*> items, bool isLimit, bool isFlexible, IsAffected isAffected, Wanted wanted, TakesMore takesMore) {
    GridAxis& axis = axes_[a];
    for (Track& t : axis.tracks) {
      t.planned = 0;
      t.isTouched = false;
    }
    std::vector<Track*> affected;
    for (Item* item : items) {
      affected.clear();
      float space = -axis.gapsIn(item->at[a]);
      float weights = 0;
      for (int i = item->at[a].start; i < item->at[a].end; ++i) {
        Track& t = axis.tracks[index(i)];
        space -= isLimit && t.limit != kInfinite ? t.limit : t.base;
        if ((isFlexible && !t.isFlexible()) || !isAffected(t)) continue;
        affected.push_back(&t);
        weights += t.flex;
        t.extra = 0;
        t.isTouched = true;
      }
      if (affected.empty()) continue;
      space += wanted(needsOf(a, *item), *item);
      if (space <= 0) continue;
      const auto weight = [&](const Track& t) { return isFlexible && weights > 0 ? t.flex : 1.f; };
      const auto room = [&](const Track& t) {
        if (isLimit) return t.limit == kInfinite || t.growsForever ? std::max(0.f, t.fitLimit - (t.limit == kInfinite ? t.base : t.limit)) : 0.f;
        return isFlexible ? kInfinite : std::max(0.f, std::min(t.limit, std::max(t.base, t.fitLimit)) - t.base);
      };
      space = share(affected, space, room, weight);
      if (space > 0) {
        std::vector<Track*> more;
        std::copy_if(affected.begin(), affected.end(), std::back_inserter(more), [&](const Track* t) { return takesMore(*t); });
        share(more.empty() ? affected : more, space, [](const Track&) { return kInfinite; }, weight);
      }
      for (Track* t : affected) t->planned = std::max(t->planned, t->extra);
    }
    for (Track& t : axis.tracks) {
      if (!isLimit) {
        t.base += t.planned;
      } else if (t.isTouched) {
        if (t.limit == kInfinite) {
          t.limit = t.base;
          t.growsForever = true;
        }
        t.limit += t.planned;
      }
    }
  }

  void raiseFor(Axis a, std::span<Item*> items, bool isFlexible, Room room) {
    if (items.empty()) return;
    const bool isQuestion = room == Room::MinContent || room == Room::MaxContent;
    const auto contentMax = [](const Track& t) { return t.hasContentMax(); };
    const auto limited = [&](float size, const Contribution& c, const Item& item) {
      const auto most = cap(a, item);
      return std::max(c.least, most ? std::min(size, *most) : size);
    };
    raise(a, items, false, isFlexible, [](const Track& t) { return t.hasContentMin(); },
          [&](const Contribution& c, const Item& item) { return isQuestion ? limited(c.min, c, item) : c.least; }, contentMax);
    raise(a, items, false, isFlexible, [](const Track& t) { return t.min == Breadth::MinContent || t.min == Breadth::MaxContent; },
          [](const Contribution& c, const Item&) { return c.min; }, contentMax);
    if (room == Room::MaxContent) {
      raise(a, items, false, isFlexible, [](const Track& t) { return t.min == Breadth::Auto; },
            [&](const Contribution& c, const Item& item) { return limited(c.max, c, item); },
            [](const Track& t) { return t.max == Breadth::MaxContent || t.max == Breadth::Auto; });
    }
    raise(a, items, false, isFlexible, [](const Track& t) { return t.min == Breadth::MaxContent; },
          [](const Contribution& c, const Item&) { return c.max; },
          [](const Track& t) { return t.max == Breadth::MaxContent || t.max == Breadth::Auto; });
    for (Track& t : axes_[a].tracks) t.limit = std::max(t.limit, t.base);
    if (isFlexible) return;
    raise(a, items, true, false, contentMax, [](const Contribution& c, const Item&) { return c.min; }, contentMax);
    raise(a, items, true, false, [](const Track& t) { return t.max == Breadth::MaxContent || t.max == Breadth::Auto; },
          [](const Contribution& c, const Item&) { return c.max; },
          [](const Track& t) { return t.max == Breadth::MaxContent || t.max == Breadth::Auto; });
    for (Track& t : axes_[a].tracks) {
      t.growsForever = false;
      if (t.fitLimit != kInfinite && t.limit != kInfinite) t.limit = std::max(t.base, std::min(t.limit, t.fitLimit));
    }
  }

  // Items in the same row that share a baseline are moved down to it.
  void alignBaselines() {
    std::map<int, float> lowest;
    const auto isShared = [](const Item& i) { return i.align[kRows].kind == Kind::Baseline; };
    const auto ascentOf = [](const Item& i) { return i.box->margin.top + i.baseline.value_or(i.box->height); };
    if (std::count_if(items_.begin(), items_.end(), isShared) < 2) return;
    for (Item& item : items_) {
      if (!isShared(item)) continue;
      layoutItem(item, areaOf(kColumns, item), kIndefinite, false);
      float& y = lowest.try_emplace(item.at[kRows].start, 0.f).first->second;
      y = std::max(y, ascentOf(item));
    }
    for (Item& item : items_) {
      if (isShared(item)) item.shim = std::max(0.f, lowest[item.at[kRows].start] - ascentOf(item));
    }
  }

  void sizeByContents(Axis a, Room room) {
    std::vector<Item*> plain, flexible;
    const auto& tracks = axes_[a].tracks;
    for (Item& item : items_) {
      bool hasFlexible = false, hasContent = false;
      for (int i = item.at[a].start; i < item.at[a].end; ++i) {
        const Track& t = tracks[index(i)];
        hasFlexible |= t.isFlexible();
        hasContent |= t.hasContentMin() || t.hasContentMax();
      }
      if (hasContent) (hasFlexible ? flexible : plain).push_back(&item);
    }
    std::stable_sort(plain.begin(), plain.end(), [&](const Item* x, const Item* y) { return x->at[a].size() < y->at[a].size(); });
    for (size_t begin = 0; begin < plain.size();) {
      size_t end = begin + 1;
      while (end < plain.size() && plain[end]->at[a].size() == plain[begin]->at[a].size()) ++end;
      raiseFor(a, std::span(plain).subspan(begin, end - begin), false, room);
      begin = end;
    }
    raiseFor(a, flexible, true, room);
    for (Track& t : axes_[a].tracks) {
      if (t.limit == kInfinite) t.limit = t.base;
    }
  }

  void maximize(Axis a, float space) {
    GridAxis& axis = axes_[a];
    std::vector<Track*> all;
    for (Track& t : axis.tracks) {
      t.extra = 0;
      if (!t.isCollapsed) all.push_back(&t);
    }
    if (space == kInfinite) {
      for (Track* t : all) t->base = t->limit;
      return;
    }
    share(all, space, [](const Track& t) { return t.limit - t.base; }, [](const Track&) { return 1.f; });
    for (Track* t : all) t->base += t->extra;
  }

  // The size of 1fr with which these tracks fill the space.
  float fraction(Axis a, const Range& r, float space) const {
    const auto& tracks = axes_[a].tracks;
    std::vector<bool> isRigid(index(r.size()));
    space -= axes_[a].gapsIn(r);
    while (true) {
      float left = space, flex = 0;
      for (int i = r.start; i < r.end; ++i) {
        const Track& t = tracks[index(i)];
        if (t.isFlexible() && !isRigid[index(i - r.start)]) {
          flex += t.flex;
        } else {
          left -= t.base;
        }
      }
      const float size = std::max(0.f, left) / std::max(1.f, flex);
      bool isDone = true;
      for (int i = r.start; i < r.end; ++i) {
        const Track& t = tracks[index(i)];
        if (!t.isFlexible() || isRigid[index(i - r.start)] || size * t.flex >= t.base - 0.001f) continue;
        isRigid[index(i - r.start)] = true;
        isDone = false;
      }
      if (isDone) return size;
    }
  }

  void expandFlexible(Axis a, Room room, float available) {
    GridAxis& axis = axes_[a];
    if (std::none_of(axis.tracks.begin(), axis.tracks.end(), [](const Track& t) { return t.isFlexible(); })) return;
    float size = 0;
    if (room == Room::Known) {
      size = fraction(a, axis.all(), available);
    } else if (room != Room::MinContent) {
      for (const Track& t : axis.tracks) {
        if (t.isFlexible()) size = std::max(size, t.base / std::max(1.f, t.flex));
      }
      for (Item& item : items_) {
        bool isIn = false;
        for (int i = item.at[a].start; i < item.at[a].end; ++i) isIn |= axis.tracks[index(i)].isFlexible();
        if (isIn) size = std::max(size, fraction(a, item.at[a], needsOf(a, item).max));
      }
      if (room == Room::Unknown) {
        // Within the limits of the container, the size is known after all.
        float sum = axis.gapsIn(axis.all());
        for (const Track& t : axis.tracks) sum += t.isFlexible() ? std::max(t.base, size * t.flex) : t.base;
        if (const float limited = limitedHeight(sum); std::abs(limited - sum) > 0.01f) size = fraction(a, axis.all(), limited);
      }
    }
    for (Track& t : axis.tracks) {
      if (t.isFlexible()) t.base = std::max(t.base, size * t.flex);
    }
  }

  void sizeTracks(Axis a, Room room, float available) {
    GridAxis& axis = axes_[a];
    if (axis.tracks.empty()) return;
    if (a == kRows) alignBaselines();
    sizeByContents(a, room);

    if (room == Room::Known) {
      maximize(a, std::max(0.f, available - axis.sum()));
    } else if (room == Room::MaxContent) {
      maximize(a, kInfinite);
    } else if (room == Room::Unknown) {
      std::vector<float> before;
      for (const Track& t : axis.tracks) before.push_back(t.base);
      maximize(a, kInfinite);
      const float sum = axis.sum(), most = limitedHeight(sum);
      if (most < sum) {
        for (size_t i = 0; i < before.size(); ++i) axis.tracks[i].base = before[i];
        maximize(a, std::max(0.f, most - axis.sum()));
      }
    }
    expandFlexible(a, room, available);

    const Kind content = (a == kColumns ? style_.justifyContent : style_.alignContent).kind;
    if (content != Kind::Normal && content != Kind::Stretch) return;
    if (room == Room::MinContent || room == Room::MaxContent) return;
    const float free = (room == Room::Known ? available : limitedHeight(axis.sum())) - axis.sum();
    const auto isAuto = [](const Track& t) { return t.max == Breadth::Auto && t.fitLimit == kInfinite && !t.isCollapsed; };
    const auto n = std::count_if(axis.tracks.begin(), axis.tracks.end(), isAuto);
    if (free <= 0 || n == 0) return;
    for (Track& t : axis.tracks) {
      if (isAuto(t)) t.base += free / static_cast<float>(n);
    }
  }

  // ---- Positions ----

  void place(Axis a, float size) {
    GridAxis& axis = axes_[a];
    const auto n = static_cast<size_t>(std::count_if(axis.tracks.begin(), axis.tracks.end(), [](const Track& t) { return !t.isCollapsed; }));
    Alignment how = a == kColumns ? style_.justifyContent : style_.alignContent;
    if (how.kind == Kind::Left) how.kind = isRtl_ ? Kind::End : Kind::Start;
    if (how.kind == Kind::Right) how.kind = isRtl_ ? Kind::Start : Kind::End;
    const Distribution d = distribute(how, size - axis.sum(), n, false);
    float at = d.before;
    bool isFirst = true;
    for (Track& t : axis.tracks) {
      if (!t.isCollapsed && !std::exchange(isFirst, false)) at += axis.gap + d.between;
      t.position = at;
      at += t.base;
    }
  }

  // Where the item goes in the free space next to it, from the start of the axis.
  float offsetIn(Axis a, const Item& item, float free) const {
    const auto [start, end] = physicalToLogical(a, autoMargins(a, *item.box));
    if (start || end) return free > 0 ? start ? end ? free / 2 : free : 0 : 0;
    Alignment how = item.align[a];
    if (a == kRows && how.kind == Kind::Baseline) return item.shim;
    if (free < 0 && how.safety == Alignment::Safety::Safe) return 0;
    const bool isOther = a == kColumns && !item.box->anonymous && item.box->style->direction != style_.direction;
    switch (how.kind) {
      case Kind::Center: return free / 2;
      case Kind::End:
      case Kind::FlexEnd:
      case Kind::LastBaseline: return free;
      case Kind::SelfStart: return isOther ? free : 0;
      case Kind::SelfEnd: return isOther ? 0 : free;
      case Kind::Left: return a == kColumns && isRtl_ ? free : 0;
      case Kind::Right: return a == kColumns && !isRtl_ ? free : 0;
      default: return 0;
    }
  }

  std::pair<bool, bool> physicalToLogical(Axis a, std::pair<bool, bool> sides) const {
    if (a == kColumns && isRtl_) std::swap(sides.first, sides.second);
    return sides;
  }

  void finish() {
    const size_t firstPending = layout_.pending_.size();
    for (Item& item : items_) {
      Box& b = *item.box;
      const float width = areaOf(kColumns, item), height = areaOf(kRows, item);
      layoutItem(item, width, height, true);
      const float outerWidth = b.width + marginsOf(kColumns, b), outerHeight = b.height + marginsOf(kRows, b);
      float x = axes_[kColumns].tracks[index(item.at[kColumns].start)].position + offsetIn(kColumns, item, width - outerWidth);
      if (isRtl_) x = width_ - x - outerWidth;
      const float y = axes_[kRows].tracks[index(item.at[kRows].start)].position + offsetIn(kRows, item, height - outerHeight);
      b.x = box_.contentX() + x + b.margin.left;
      b.y = box_.contentY() + y + b.margin.top;
      box_.blocks.push_back(&b);
    }
    for (const auto& child : box_.children) {
      if (child->isOutOfFlow()) placeOutOfFlow(*child);
    }
    if (!box_.holdsPositioned()) return;
    // Also those deeper inside are positioned by lines of this grid.
    for (size_t i = firstPending; i < layout_.pending_.size(); ++i) layout_.pending_[i].area = areaFor(*layout_.pending_[i].box);
  }

  // What the box is positioned by, relative to the grid.
  gfx::Rect areaFor(const Box& b) const {
    auto [left, right] = between(kColumns, b);
    const auto [top, bottom] = between(kRows, b);
    if (isRtl_) std::tie(left, right) = std::pair(width_ - right, width_ - left);
    return {box_.contentX() + left, box_.contentY() + top, std::max(0.f, right - left), std::max(0.f, bottom - top)};
  }

  // The part of the padding box between the lines that the style names.
  std::pair<float, float> between(Axis a, const Box& b) const {
    const GridAxis& axis = axes_[a];
    const float before = a == kColumns ? isRtl_ ? box_.padding.right : box_.padding.left : box_.padding.top;
    const float after = a == kColumns ? isRtl_ ? box_.padding.left : box_.padding.right : box_.padding.bottom;
    float start = -before, end = (a == kColumns ? width_ : height_) + after;
    if (!b.style->gridPlacement) return {start, end};
    const GridPlacement& p = *b.style->gridPlacement;
    const GridLine &from = a == kColumns ? p.columnStart : p.rowStart, &to = a == kColumns ? p.columnEnd : p.rowEnd;
    Range r;
    if (!resolve(a, from, to, r)) return {start, end};
    const int n = static_cast<int>(axis.tracks.size());
    // A line that does not exist counts as if it had not been given.
    const int first = r.start + axis.before, last = r.end + axis.before;
    if (from.kind != GridLine::Kind::Auto && first >= 0 && first <= n && n > 0) {
      const Track& t = axis.tracks[index(std::min(first, n - 1))];
      start = first < n ? t.position : t.position + t.base;
    }
    if (to.kind != GridLine::Kind::Auto && last >= 0 && last <= n && n > 0) {
      const Track& t = axis.tracks[index(std::max(last - 1, 0))];
      end = last > 0 ? t.position + t.base : t.position;
    }
    return {start, end};
  }

  void placeOutOfFlow(Box& b) {
    Item item;
    item.box = &b;
    item.align[kColumns] = b.style->justifySelf.kind == Kind::Auto ? style_.justifyItems : b.style->justifySelf;
    item.align[kRows] = b.style->alignSelf.kind == Kind::Auto ? style_.alignItems : b.style->alignSelf;
    const auto fractionOf = [&](Axis a) { return item.align[a].kind == Kind::Baseline ? 0 : std::clamp(offsetWithoutMargins(a, item), 0.f, 1.f); };
    float x = fractionOf(kColumns);
    const float y = fractionOf(kRows);
    if (isRtl_) x = 1 - x;
    const bool hasPlace = b.style->gridPlacement != nullptr && box_.holdsPositioned();
    const gfx::Rect at = hasPlace ? areaFor(b) : gfx::Rect{box_.contentX(), box_.contentY(), width_, height_};
    layout_.pending_.push_back({&b, &box_, at.x + x * at.w, at.y + y * at.h, x, y});
  }

  float offsetWithoutMargins(Axis a, const Item& item) const {
    const auto [start, end] = autoMargins(a, *item.box);
    return start || end ? 0 : offsetIn(a, item, 1);
  }

  // For scripts that ask for the tracks.
  void noteSizes() {
    if (box_.anonymous) return;
    auto used = std::make_shared<GridContainer>(grid_);
    for (const Axis a : {kColumns, kRows}) {
      TrackList& list = a == kColumns ? used->columns : used->rows;
      const GridAxis& axis = axes_[a];
      list = {};
      for (size_t i = 0; i < axis.tracks.size(); ++i) {
        TrackBreadth b;
        b.kind = Breadth::Length;
        b.length = Length::pixels(axis.tracks[i].base);
        list.tracks.push_back({b, b, false, {}});
      }
      if (list.tracks.empty()) continue;
      list.names.resize(list.tracks.size() + 1);
      for (size_t i = 0; i < axis.lineNames.size(); ++i) {
        if (i + index(axis.before) < list.names.size()) list.names[i + index(axis.before)] = axis.lineNames[i];
      }
    }
    box_.usedGrid = std::move(used);
  }

  static inline const GridContainer kPlain;

  BlockLayout& layout_;
  Box& box_;
  const ComputedStyle& style_;
  const GridContainer& grid_;
  const bool isRtl_;
  float containerHeight_ = kIndefinite, width_ = 0, height_ = 0;  // of the content box
  GridAxis axes_[2];
  std::vector<TrackSize> sizes_[2];  // of the explicit tracks
  Range repeats_[2];                 // which of these come from auto-fill or auto-fit
  std::vector<Item> items_;
};

float layoutGrid(BlockLayout& layout, Box& box, float containerHeight, float innerHeight) {
  return GridLayout(layout, box).run(containerHeight, innerHeight);
}

ContentSizes gridContentSizes(BlockLayout& layout, Box& box) { return GridLayout(layout, box).contentSizes(); }

}  // namespace twb::layout
