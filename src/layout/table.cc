#include <charconv>
#include <cmath>
#include <numeric>

#include "layout/layout.h"

// Tables: https://www.w3.org/TR/css-tables-3/. The box of a table contains its
// captions as well, so what is called the grid here is only a part of it.

namespace twb::layout {

using namespace css;

namespace {

constexpr int kMaxColumns = 10000, kMaxColumnSpan = 1000, kMaxRowSpan = 65534;
// Above this, the borders are not shared.
constexpr size_t kMaxEdges = 4000000;
constexpr float kHuge = 1e6f;  // wide enough to take all there is

int spanAttribute(const Box& b, std::string_view name, int limit) {
  const dom::Element* e = b.anonymous ? nullptr : dom::asElement(b.node);
  const std::string* text = e && e->ns() == dom::Namespace::Html ? e->attribute(name) : nullptr;
  int n = 0;
  if (!text || std::from_chars(text->data(), text->data() + text->size(), n).ec != std::errc() || n < 0) return 1;
  return std::min(n, limit);
}

bool isFixedLayout(const Box& table) {
  const ComputedStyle& s = *table.style;
  return !table.anonymous && s.tableLayout == TableLayoutMode::Fixed && !(s.width.isAuto && s.width.intrinsic == Intrinsic::None);
}

Display displayOf(const Box& b) { return b.style->display; }

// ---- Which cell is where ----

class GridBuilder {
 public:
  explicit GridBuilder(const Box& table) : table_(table) {}

  TableGrid build() {
    // The first header is shown first and the first footer last, wherever they are.
    Box *header = nullptr, *footer = nullptr;
    std::vector<Box*> body;  // rows and groups
    for (const auto& child : table_.children) {
      if (child->isOutOfFlow()) continue;
      if (child->inside == Box::Inside::TableColumns) {
        addColumns(*child);
      } else if (displayOf(*child) == Display::TableCaption) {
        grid_.captions.push_back(child.get());
      } else if (displayOf(*child) == Display::TableHeaderGroup && !header) {
        header = child.get();
      } else if (displayOf(*child) == Display::TableFooterGroup && !footer) {
        footer = child.get();
      } else {
        body.push_back(child.get());
      }
    }
    if (header) body.insert(body.begin(), header);
    if (footer) body.push_back(footer);

    std::vector<Box*> loose;  // rows without a group follow each other as if they had one
    for (Box* b : body) {
      if (b->inside == Box::Inside::TableRow) {
        loose.push_back(b);
        continue;
      }
      addRows(loose, nullptr);
      loose.clear();
      std::vector<Box*> rows;
      for (const auto& row : b->children) {
        if (row->inside == Box::Inside::TableRow) rows.push_back(row.get());
      }
      const size_t begin = grid_.rows.size();
      addRows(rows, b);
      grid_.groups.push_back({b, begin, grid_.rows.size()});
    }
    addRows(loose, nullptr);
    if (grid_.rows.empty()) {
      grid_.columns.clear();
    } else if (!isFixedLayout(table_)) {
      removeUnused();
    }
    return std::move(grid_);
  }

 private:
  // What is inside cannot make itself visible again.
  static bool isCollapsed(const Box& box) {
    return box.style->visibility == Visibility::Collapse ||
           (box.parent->inside != Box::Inside::Table && box.parent->style->visibility == Visibility::Collapse);
  }

  static const Length& widthOf(const Box& column) {
    const Length& own = column.style->width;
    return own.isAuto && column.parent->inside == Box::Inside::TableColumns ? column.parent->style->width : own;
  }

  void addColumns(Box& box) {
    if (displayOf(box) == Display::TableColumnGroup && !box.children.empty()) {
      for (const auto& child : box.children) addColumns(*child);
      return;
    }
    const int n = spanAttribute(box, "span", kMaxColumnSpan);
    for (int i = 0; i < std::max(1, n) && grid_.columns.size() < static_cast<size_t>(kMaxColumns); ++i) {
      TableGrid::Column c;
      c.box = &box;
      c.isCollapsed = isCollapsed(box);
      grid_.columns.push_back(c);
      const Length& w = widthOf(box);
      isUsed_.push_back(!w.isAuto && (w.px > 0 || w.percent > 0));
      ++ownColumns_;
    }
  }

  void addRows(const std::vector<Box*>& rows, Box* group) {
    const int first = static_cast<int>(grid_.rows.size()), end = first + static_cast<int>(rows.size());
    std::vector<int> freeFrom;  // per column: the first row without a cell from above
    for (Box* row : rows) {
      const int r = static_cast<int>(grid_.rows.size());
      grid_.rows.push_back({row, group, 0, 0, 0, isCollapsed(*row)});
      size_t c = 0;
      for (const auto& child : row->children) {
        if (child->isOutOfFlow()) continue;
        while (c < freeFrom.size() && freeFrom[c] > r) ++c;
        c = std::min(c, static_cast<size_t>(kMaxColumns - 1));
        const int columnSpan = std::clamp(spanAttribute(*child, "colspan", kMaxColumnSpan), 1, kMaxColumns - static_cast<int>(c));
        const int wanted = spanAttribute(*child, "rowspan", kMaxRowSpan);
        const int rowSpan = wanted == 0 ? end - r : std::min(wanted, end - r);
        grid_.cells.push_back({child.get(), r, static_cast<int>(c), rowSpan, columnSpan});
        const size_t next = c + static_cast<size_t>(columnSpan);
        if (freeFrom.size() < next) freeFrom.resize(next);
        if (grid_.columns.size() < next) {
          grid_.columns.resize(next);
          isUsed_.resize(next);
        }
        isUsed_[c] = true;
        for (; c < next; ++c) {
          freeFrom[c] = r + rowSpan;
          if (c < ownColumns_) isUsed_[c] = true;
        }
      }
    }
  }

  // Columns in which nothing starts and that have no width take no room, as with colspan=1000.
  void removeUnused() {
    std::vector<int> before(isUsed_.size() + 1);
    for (size_t i = 0; i < isUsed_.size(); ++i) before[i + 1] = before[i] + isUsed_[i];
    if (before.back() == static_cast<int>(isUsed_.size())) return;
    for (TableGrid::Cell& cell : grid_.cells) {
      const auto begin = static_cast<size_t>(cell.column), end = begin + static_cast<size_t>(cell.columnSpan);
      cell.columnSpan = before[end] - before[begin];
      cell.column = before[begin];
    }
    size_t to = 0;
    for (size_t i = 0; i < isUsed_.size(); ++i) {
      if (isUsed_[i]) grid_.columns[to++] = grid_.columns[i];
    }
    grid_.columns.resize(to);
  }

  const Box& table_;
  TableGrid grid_;
  std::vector<bool> isUsed_;
  size_t ownColumns_ = 0;  // with an element
};

// ---- Shared borders ----

class BorderSharer {
 public:
  BorderSharer(Box& table, TableGrid& grid)
      : table_(table), grid_(grid), rows_(grid.rows.size()), columns_(grid.columns.size()) {}

  void run() {
    if ((rows_ + 1) * (columns_ + 1) > kMaxEdges) return;
    above_.resize((rows_ + 1) * columns_);
    before_.resize(rows_ * (columns_ + 1));
    const bool isRtl = table_.style->direction == Direction::Rtl;
    const auto start = [&](const ComputedStyle& s) { return isRtl ? s.border.right : s.border.left; };
    const auto end = [&](const ComputedStyle& s) { return isRtl ? s.border.left : s.border.right; };

    // In the order of who wins if two are the same.
    for (const auto& c : grid_.cells) {
      if (c.box->anonymous) continue;
      frame(c.row, c.row + c.rowSpan, c.column, c.column + c.columnSpan, *c.box->style, start(*c.box->style), end(*c.box->style));
    }
    const int rows = static_cast<int>(rows_), columns = static_cast<int>(columns_);
    for (int r = 0; r < rows; ++r) {
      const Box& b = *grid_.rows[static_cast<size_t>(r)].box;
      if (!b.anonymous) frame(r, r + 1, 0, columns, *b.style, start(*b.style), end(*b.style));
    }
    for (int r = 0; r < rows;) {
      const Box* group = grid_.rows[static_cast<size_t>(r)].group;
      int last = r + 1;
      while (last < rows && grid_.rows[static_cast<size_t>(last)].group == group) ++last;
      if (group && !group->anonymous) frame(r, last, 0, columns, *group->style, start(*group->style), end(*group->style));
      r = last;
    }
    for (int c = 0; c < columns; ++c) {
      const Box* b = grid_.columns[static_cast<size_t>(c)].box;
      if (b && !b->anonymous) frame(0, rows, c, c + 1, *b->style, start(*b->style), end(*b->style));
    }
    if (!table_.anonymous) frame(0, rows, 0, columns, *table_.style, start(*table_.style), end(*table_.style));
    clearSpanned();

    const auto widest = [](const std::vector<BorderSide>& edges, size_t from, size_t step, int n) {
      float width = 0;
      for (int i = 0; i < n; ++i) width = std::max(width, edges[from + static_cast<size_t>(i) * step].width);
      return width / 2;
    };
    const auto around = [&](int r0, int r1, int c0, int c1) {
      const auto top = static_cast<size_t>(r0), bottom = static_cast<size_t>(r1);
      const auto left = static_cast<size_t>(c0), right = static_cast<size_t>(c1);
      Edges<float> e{widest(above_, top * columns_ + left, 1, c1 - c0),
                     widest(before_, top * (columns_ + 1) + right, columns_ + 1, r1 - r0),
                     widest(above_, bottom * columns_ + left, 1, c1 - c0),
                     widest(before_, top * (columns_ + 1) + left, columns_ + 1, r1 - r0)};
      if (isRtl) std::swap(e.left, e.right);
      return e;
    };
    for (const auto& c : grid_.cells) {
      c.box->sharedBorder = around(c.row, c.row + c.rowSpan, c.column, c.column + c.columnSpan);
    }
    table_.sharedBorder = around(0, rows, 0, columns);
    collect(above_, rows_ + 1, columns_, true);
    collect(before_, rows_, columns_ + 1, false);
  }

 private:
  static int rank(BorderStyle s) {
    switch (s) {
      case BorderStyle::None: return 0;
      case BorderStyle::Inset: return 1;
      case BorderStyle::Groove: return 2;
      case BorderStyle::Outset: return 3;
      case BorderStyle::Ridge: return 4;
      case BorderStyle::Dotted: return 5;
      case BorderStyle::Dashed: return 6;
      case BorderStyle::Solid: return 7;
      case BorderStyle::Double: return 8;
      case BorderStyle::Hidden: return 9;
    }
    return 0;
  }

  static void compete(BorderSide& winner, const BorderSide& other) {
    if (winner.style == BorderStyle::Hidden || other.style == BorderStyle::None) return;
    const bool wins = other.style == BorderStyle::Hidden || other.width > winner.width ||
                      (other.width == winner.width && rank(other.style) > rank(winner.style));
    if (wins) winner = other;
  }

  void frame(int r0, int r1, int c0, int c1, const ComputedStyle& s, const BorderSide& start, const BorderSide& end) {
    const auto top = static_cast<size_t>(r0), bottom = static_cast<size_t>(r1);
    const auto left = static_cast<size_t>(c0), right = static_cast<size_t>(c1);
    for (size_t c = left; c < right; ++c) {
      compete(above_[top * columns_ + c], s.border.top);
      compete(above_[bottom * columns_ + c], s.border.bottom);
    }
    for (size_t r = top; r < bottom; ++r) {
      compete(before_[r * (columns_ + 1) + left], start);
      compete(before_[r * (columns_ + 1) + right], end);
    }
  }

  // Rows and columns have no borders within a cell.
  void clearSpanned() {
    for (const auto& cell : grid_.cells) {
      const auto row = static_cast<size_t>(cell.row), column = static_cast<size_t>(cell.column);
      const auto rows = static_cast<size_t>(cell.rowSpan), columns = static_cast<size_t>(cell.columnSpan);
      for (size_t r = 0; r < rows; ++r) {
        for (size_t c = 0; c < columns; ++c) {
          if (r > 0) above_[(row + r) * columns_ + column + c] = {};
          if (c > 0) before_[(row + r) * (columns_ + 1) + column + c] = {};
        }
      }
    }
  }

  static bool isSame(const BorderSide& a, const BorderSide& b) {
    return a.width == b.width && a.style == b.style && a.color.r == b.color.r && a.color.g == b.color.g &&
           a.color.b == b.color.b && a.color.a == b.color.a;
  }

  // Neighbours that look the same are drawn as one.
  void collect(const std::vector<BorderSide>& edges, size_t rows, size_t columns, bool isHorizontal) {
    const size_t lines = isHorizontal ? rows : columns, length = isHorizontal ? columns : rows;
    for (size_t line = 0; line < lines; ++line) {
      TableGrid::Edge* last = nullptr;
      for (size_t i = 0; i < length; ++i) {
        const size_t r = isHorizontal ? line : i, c = isHorizontal ? i : line;
        const BorderSide& side = edges[r * columns + c];
        if (side.width <= 0) {
          last = nullptr;
        } else if (last && isSame(last->side, side)) {
          ++last->length;
        } else {
          grid_.edges.push_back({side, isHorizontal, static_cast<int>(r), static_cast<int>(c), 1, {}});
          last = &grid_.edges.back();
        }
      }
    }
  }

  Box& table_;
  TableGrid& grid_;
  const size_t rows_, columns_;
  std::vector<BorderSide> above_, before_;  // by row, then column
};

}  // namespace

void prepareTable(Box& box) {
  box.table = std::make_unique<TableGrid>(GridBuilder(box).build());
  if (box.style->borderCollapse == BorderCollapse::Collapse) BorderSharer(box, *box.table).run();
}

// ---- Sizes and positions ----

class TableLayout {
 public:
  TableLayout(BlockLayout& layout, Box& box)
      : layout_(layout), box_(box), style_(*box.style), grid_(*box.table) {
    const bool isShared = box.sharedBorder.has_value();
    spacingX_ = isShared || grid_.columns.empty() ? 0 : style_.borderSpacingX;
    spacingY_ = isShared || grid_.rows.empty() ? 0 : style_.borderSpacingY;
    isFixed_ = isFixedLayout(box);
  }

  ContentSizes contentSizes() {
    measureColumns();
    ContentSizes out;
    float percent = 0, others = 0, largest = 0;
    for (const auto& c : grid_.columns) {
      out.min += c.min;
      out.max += c.max;
      if (c.percent > 0) {
        percent += c.percent;
        largest = std::max(largest, c.max * 100 / c.percent);
      } else {
        others += c.max;
      }
    }
    // Wide enough for everything to have its share.
    if (percent > 0 && others > 0) largest = std::max(largest, percent < 100 ? others * 100 / (100 - percent) : kHuge);
    out.max = std::min(std::max(out.max, largest), std::max(kHuge, out.max));
    out.min += gapsX(grid_.columns.size() + 1);
    out.max += gapsX(grid_.columns.size() + 1);
    for (Box* caption : grid_.captions) {
      const float min = layout_.contentSizes(*caption).min + caption->margin.left + caption->margin.right;
      out.min = std::max(out.min, min - box_.horizontalEdges());
    }
    return out;
  }

  void run(float containerHeight) {
    isRtl_ = style_.direction == Direction::Rtl;
    sizeColumns(std::max(0.f, box_.contentWidth() - gapsX(grid_.columns.size() + 1)));
    placeCaptions();
    sizeRows(containerHeight);
    placeRows();
    placeEdges();
    for (Box* caption : grid_.captions) {
      if (caption->style->captionSide == CaptionSide::Bottom) caption->y += box_.naturalHeight - box_.captionBelow;
    }
    for (const auto& child : box_.children) {
      if (child->isOutOfFlow()) layout_.addOutOfFlow(*child, box_, box_.contentX(), box_.captionAbove + box_.contentY());
    }
    box_.height = box_.naturalHeight;
  }

 private:
  float gapsX(size_t n) const { return spacingX_ * static_cast<float>(n); }
  float gapsY(size_t n) const { return spacingY_ * static_cast<float>(n); }
  static size_t index(int i) { return static_cast<size_t>(i); }

  // ---- Captions ----

  void placeCaptions() {
    float above = 0, below = 0;
    for (Box* caption : grid_.captions) {
      layout_.resolveEdges(*caption, box_.width);
      caption->width = layout_.constrainWidth(
          *caption,
          layout_.ownWidth(*caption, caption->style->width, box_.width)
              .value_or(std::max(0.f, box_.width - caption->margin.left - caption->margin.right)),
          box_.width);
      caption->x = caption->margin.left;
      if (caption->style->margin.left.isAuto && caption->style->margin.right.isAuto) {
        caption->x = (box_.width - caption->width) / 2;
      }
      layout_.layoutAsRoot(*caption, kIndefinite);
      float& total = caption->style->captionSide == CaptionSide::Bottom ? below : above;
      caption->y = total + caption->margin.top;
      total += caption->margin.top + caption->height + caption->margin.bottom;
      box_.blocks.push_back(caption);
    }
    box_.captionAbove = std::max(0.f, above);
    box_.captionBelow = std::max(0.f, below);
  }

  // ---- Columns ----

  // What a width in the style of a column or cell asks for.
  void include(TableGrid::Column& c, const Box& b, float extra) const {
    const Length& w = b.style->width;
    if (b.anonymous || w.isAuto || (w.percent != 0 && w.px != 0)) return;
    if (w.percent != 0) {
      c.percent = std::max(c.percent, w.percent);
    } else if (w.px > 0) {
      c.max = std::max({c.isFixed ? c.max : 0, c.min, w.px + extra});
      c.isFixed = true;
    }
  }

  float extraFor(const Box& cell) const {
    return cell.style->boxSizing == BoxSizing::BorderBox ? 0 : cell.horizontalEdges();
  }

  void measureColumns() {
    if (std::exchange(grid_.isMeasured, true)) return;
    for (auto& c : grid_.columns) {
      if (!c.box) continue;
      const bool usesGroup = c.box->style->width.isAuto && c.box->parent->inside == Box::Inside::TableColumns;
      include(c, usesGroup ? *c.box->parent : *c.box, 0);
    }
    if (isFixed_) {
      // Only the first row counts, and not what is in there.
      for (const auto& cell : grid_.cells) {
        if (cell.row > 0) break;
        layout_.resolveEdges(*cell.box, 0);
        const Length& w = cell.box->style->width;
        if (cell.box->anonymous || w.isAuto || (w.percent != 0 && w.px != 0)) continue;
        const auto n = static_cast<float>(cell.columnSpan);
        for (int i = 0; i < cell.columnSpan; ++i) {
          auto& c = grid_.columns[index(cell.column + i)];
          if (c.isFixed || c.percent > 0) continue;
          if (w.percent != 0) {
            c.percent = w.percent / n;
          } else {
            c.max = std::max(0.f, w.px + extraFor(*cell.box) - gapsX(index(cell.columnSpan - 1))) / n;
            c.isFixed = true;
          }
        }
      }
      for (auto& c : grid_.columns) c.min = c.isFixed ? c.max : 0;
      limitPercentages();
      return;
    }

    struct Need {
      const TableGrid::Cell* cell;
      float min, max;
    };
    std::vector<Need> spanning;
    for (const auto& cell : grid_.cells) {
      const ContentSizes inner = layout_.innerContentSizes(*cell.box);
      Need need{&cell, inner.min, inner.max};
      const ComputedStyle& s = *cell.box->style;
      const float extra = extraFor(*cell.box);
      bool isFixed = false;
      if (!cell.box->anonymous) {
        const auto isKnown = [](const Length& l) { return !l.isAuto && l.percent == 0; };
        if (isKnown(s.maxWidth)) {
          need.min = std::min(need.min, s.maxWidth.px + extra);
          need.max = std::min(need.max, s.maxWidth.px + extra);
        }
        if (isKnown(s.minWidth)) {
          need.min = std::max(need.min, s.minWidth.px + extra);
          need.max = std::max(need.max, need.min);
        }
        if (isKnown(s.width) && s.width.px > 0) {
          float width = s.width.px;
          if (isKnown(s.maxWidth)) width = std::min(width, s.maxWidth.px);
          if (isKnown(s.minWidth)) width = std::max(width, s.minWidth.px);
          need.max = std::max(need.min, width + extra);
          isFixed = true;
        }
      }
      if (cell.columnSpan > 1) {
        spanning.push_back(need);
        continue;
      }
      auto& c = grid_.columns[index(cell.column)];
      c.min = std::max(c.min, need.min);
      // Widths that are asked for go before those of what is inside.
      if (isFixed == c.isFixed) {
        c.max = std::max(c.max, need.max);
      } else if (isFixed) {
        c.max = need.max;
        c.isFixed = true;
      }
      if (!isFixed) include(c, *cell.box, extra);
      c.max = std::max(c.max, c.min);
    }
    std::stable_sort(spanning.begin(), spanning.end(),
                     [](const Need& a, const Need& b) { return a.cell->columnSpan < b.cell->columnSpan; });
    for (const Need& need : spanning) spread(*need.cell, need.min, need.max);
    limitPercentages();
  }

  // Makes the columns under a cell wide enough for it.
  void spread(const TableGrid::Cell& cell, float min, float max) {
    const std::span<TableGrid::Column> columns(grid_.columns.data() + cell.column, index(cell.columnSpan));
    const float gaps = gapsX(columns.size() - 1);
    float hasMin = gaps, hasMax = gaps, percent = 0, flexible = 0;
    size_t flexibleCount = 0, withoutPercent = 0;
    for (const auto& c : columns) {
      hasMin += c.min;
      hasMax += c.max;
      percent += c.percent;
      withoutPercent += c.percent == 0;
      if (!c.isFixed && c.percent == 0) {
        flexible += c.max;
        ++flexibleCount;
      }
    }
    const Length& w = cell.box->style->width;
    if (!cell.box->anonymous && !w.isAuto && w.percent > percent && withoutPercent > 0) {
      for (auto& c : columns) {
        if (c.percent == 0) c.percent = (w.percent - percent) / static_cast<float>(withoutPercent);
      }
    }
    // Columns without a width of their own take what is missing, if there are any.
    const auto shareOf = [&](const TableGrid::Column& c) {
      if (flexibleCount > 0) {
        if (c.isFixed || c.percent > 0) return 0.f;
        return flexible > 0 ? c.max / flexible : 1 / static_cast<float>(flexibleCount);
      }
      return hasMax > gaps ? c.max / (hasMax - gaps) : 1 / static_cast<float>(columns.size());
    };
    std::vector<float> shares;
    for (const auto& c : columns) shares.push_back(shareOf(c));
    if (min > hasMin) {
      // Up to their preferred widths first.
      const float room = hasMax - hasMin, wanted = min - hasMin;
      const float part = room > 0 ? std::min(1.f, wanted / room) : 0;
      const float rest = std::max(0.f, wanted - std::max(0.f, room));
      for (size_t i = 0; i < columns.size(); ++i) {
        columns[i].min += part * std::max(0.f, columns[i].max - columns[i].min) + rest * shares[i];
      }
    }
    if (max > hasMax) {
      for (size_t i = 0; i < columns.size(); ++i) columns[i].max += (max - hasMax) * shares[i];
    }
    for (auto& c : columns) c.max = std::max(c.max, c.min);
  }

  void limitPercentages() {
    float left = 100;
    for (auto& c : grid_.columns) {
      c.percent = std::clamp(c.percent, 0.f, left);
      left -= c.percent;
    }
  }

  void sizeColumns(float available) {
    measureColumns();
    auto& columns = grid_.columns;
    if (columns.empty()) return;
    if (isFixed_) {
      sizeFixedColumns(available);
    } else {
      // Four ways to share, each of which gives more to some. The result is between two of them.
      std::vector<float> less(columns.size()), more(columns.size());
      const auto wish = [&](const TableGrid::Column& c, int step) {
        if (c.percent > 0) return step >= 1 ? std::max(c.min, c.percent * available / 100) : c.min;
        return step >= (c.isFixed ? 2 : 3) ? c.max : c.min;
      };
      const auto fill = [&](std::vector<float>& sizes, int step) {
        float sum = 0;
        for (size_t i = 0; i < columns.size(); ++i) sum += sizes[i] = wish(columns[i], step);
        return sum;
      };
      float lessSum = fill(less, 0), moreSum = lessSum;
      for (int step = 1; step <= 3; ++step) {
        moreSum = fill(more, step);
        if (moreSum >= available) break;
        less = more;
        lessSum = moreSum;
      }
      if (moreSum >= available) {
        const float part = moreSum > lessSum ? std::clamp((available - lessSum) / (moreSum - lessSum), 0.f, 1.f) : 0;
        for (size_t i = 0; i < columns.size(); ++i) columns[i].width = less[i] + part * (more[i] - less[i]);
      } else {
        for (size_t i = 0; i < columns.size(); ++i) columns[i].width = more[i];
        widen(available - moreSum);
      }
    }
    // Columns that are not shown count for the widths of the others.
    float x = spacingX_;
    for (auto& c : columns) {
      c.x = x;
      if (c.isCollapsed) {
        box_.width -= std::exchange(c.width, 0.f) + spacingX_;
      } else {
        x += c.width + spacingX_;
      }
    }
    if (isRtl_) {
      for (auto& c : columns) c.x = x - c.x - c.width;
    }
  }

  // Gives all of the columns' preferred widths have been met and there is still room.
  void widen(float excess) {
    auto& columns = grid_.columns;
    const auto kindOf = [](const TableGrid::Column& c) { return c.percent > 0 ? 2 : c.isFixed ? 1 : 0; };
    for (int kind = 0; kind < 3; ++kind) {
      float sum = 0;
      for (const auto& c : columns) {
        if (kindOf(c) == kind) sum += kind == 2 ? c.percent : c.max;
      }
      if (sum <= 0) continue;
      for (auto& c : columns) {
        if (kindOf(c) == kind) c.width += excess * (kind == 2 ? c.percent : c.max) / sum;
      }
      return;
    }
    for (auto& c : columns) c.width += excess / static_cast<float>(columns.size());
  }

  void sizeFixedColumns(float available) {
    float used = 0, fixed = 0, percent = 0;
    size_t others = 0;
    for (auto& c : grid_.columns) {
      c.width = c.isFixed ? c.max : c.percent * available / 100;
      used += c.width;
      fixed += c.isFixed ? c.width : 0;
      percent += c.isFixed ? 0 : c.width;
      others += !c.isFixed && c.percent == 0;
    }
    const float excess = available - used;
    if (excess <= 0) return;
    for (auto& c : grid_.columns) {
      if (others > 0) {
        if (!c.isFixed && c.percent == 0) c.width = excess / static_cast<float>(others);
      } else if (fixed > 0) {
        c.width += c.isFixed ? excess * c.width / fixed : 0;
      } else {
        c.width += percent > 0 ? excess * c.width / percent : excess / static_cast<float>(grid_.columns.size());
      }
    }
  }

  float widthOf(const TableGrid::Cell& cell) const {
    float sum = 0;
    size_t shown = 0;
    for (int i = 0; i < cell.columnSpan; ++i) {
      const auto& c = grid_.columns[index(cell.column + i)];
      sum += c.width;
      shown += !c.isCollapsed;
    }
    return sum + (shown > 0 ? gapsX(shown - 1) : 0);
  }

  // ---- Rows ----

  static VerticalAlign alignmentOf(const Box& cell) {
    if (cell.anonymous) return VerticalAlign::Baseline;
    const VerticalAlign v = cell.style->verticalAlign;
    return v == VerticalAlign::Top || v == VerticalAlign::Middle || v == VerticalAlign::Bottom ? v : VerticalAlign::Baseline;
  }

  struct Content {
    float height = 0;  // that the cell needs
    float baseline = 0;
  };

  void sizeRows(float containerHeight) {
    auto& rows = grid_.rows;
    // The height of the grid's content box that the style asks for.
    layout_.usesHeight_ = true;
    const float captions = box_.givenHeight >= 0 ? box_.captionAbove + box_.captionBelow : 0;
    const auto own = layout_.definiteHeight(box_, containerHeight);
    const float edges = box_.verticalEdges();
    const float wanted = layout_.constrainHeight(box_, own ? *own - captions : 0, containerHeight) - edges - gapsY(rows.size() + 1);

    std::vector<float> percents(rows.size()), below(rows.size());
    std::vector<bool> hasHeight(rows.size());
    const auto include = [&](size_t r, const Box& b) {
      if (b.anonymous || b.style->height.isAuto) return;
      const Length& h = b.style->height;
      if (h.percent != 0) {
        percents[r] = std::max(percents[r], h.percent);
      } else if (h.px > 0) {
        hasHeight[r] = true;
      }
    };
    for (size_t r = 0; r < rows.size(); ++r) {
      rows[r].height = rows[r].ascent = 0;
      include(r, *rows[r].box);
      if (const Length& h = rows[r].box->style->height; !rows[r].box->anonymous && !h.isAuto && h.percent == 0) rows[r].height = h.px;
    }
    contents_.assign(grid_.cells.size(), {});
    std::vector<size_t> spanning;
    for (size_t i = 0; i < grid_.cells.size(); ++i) {
      const auto& cell = grid_.cells[i];
      Box& b = *cell.box;
      layout_.resolveEdges(b, box_.contentWidth());
      b.width = widthOf(cell);
      b.givenHeight = -1;
      b.freeAbove = b.contentOffset = 0;
      const auto baseline = layout_.measure(b, kIndefinite);
      contents_[i] = {std::max(b.height, b.naturalHeight), baseline.value_or(b.naturalHeight - b.padding.bottom - b.borderWidth.bottom)};
      const size_t r = index(cell.row);
      if (alignmentOf(b) == VerticalAlign::Baseline) {
        rows[r].ascent = std::max(rows[r].ascent, contents_[i].baseline);
        if (cell.rowSpan == 1) below[r] = std::max(below[r], contents_[i].height - contents_[i].baseline);
      }
      if (cell.rowSpan > 1) {
        spanning.push_back(i);
        continue;
      }
      include(r, b);
      rows[r].height = std::max(rows[r].height, contents_[i].height);
    }
    for (size_t r = 0; r < rows.size(); ++r) rows[r].height = std::max(rows[r].height, rows[r].ascent + below[r]);

    std::stable_sort(spanning.begin(), spanning.end(),
                     [&](size_t a, size_t b) { return grid_.cells[a].rowSpan < grid_.cells[b].rowSpan; });
    for (const size_t i : spanning) {
      const auto& cell = grid_.cells[i];
      const size_t begin = index(cell.row), end = begin + index(cell.rowSpan);
      float missing = contents_[i].height - gapsY(index(cell.rowSpan - 1));
      if (alignmentOf(*cell.box) == VerticalAlign::Baseline) missing += rows[begin].ascent - contents_[i].baseline;
      for (size_t r = begin; r < end; ++r) missing -= rows[r].height;
      if (missing > 0) grow(begin, end, missing, hasHeight);
    }

    for (const auto& [group, begin, end] : grid_.groups) {
      const Length& h = group->style->height;
      if (group->anonymous || h.isAuto || h.percent != 0) continue;
      float missing = h.px + spacingY_;
      for (size_t r = begin; r < end; ++r) missing -= rows[r].height + spacingY_;
      if (missing > 0 && begin < end) grow(begin, end, missing, hasHeight);
    }

    const auto sum = [&] {
      return std::accumulate(rows.begin(), rows.end(), 0.f, [](float a, const auto& r) { return a + r.height; });
    };
    if (own) {
      for (size_t r = 0; r < rows.size(); ++r) {
        const float more = percents[r] * wanted / 100 - rows[r].height;
        if (percents[r] <= 0 || more <= 0) continue;
        rows[r].height += std::min(more, std::max(0.f, wanted - sum()));
        hasHeight[r] = true;
      }
    }
    if (const float missing = wanted - sum(); missing > 0 && !rows.empty()) grow(0, rows.size(), missing, hasHeight);
    size_t shown = 0;
    for (auto& row : rows) {
      if (row.isCollapsed) row.height = 0;
      shown += !row.isCollapsed;
    }
    contentHeight_ = std::max(sum(), rows.empty() ? wanted : 0) + gapsY(shown + 1);
  }

  // Shares out more height, preferably to rows that have none of their own.
  void grow(size_t begin, size_t end, float more, const std::vector<bool>& hasHeight) {
    auto& rows = grid_.rows;
    for (const bool any : {false, true}) {
      float sum = 0;
      size_t n = 0;
      for (size_t r = begin; r < end; ++r) {
        if (!any && hasHeight[r]) continue;
        sum += rows[r].height;
        ++n;
      }
      if (n == 0) continue;
      for (size_t r = begin; r < end; ++r) {
        if (!any && hasHeight[r]) continue;
        rows[r].height += sum > 0 ? more * rows[r].height / sum : more / static_cast<float>(n);
      }
      return;
    }
  }

  // ---- Positions ----

  void placeRows() {
    const float left = box_.contentX(), top = box_.captionAbove + box_.contentY();
    float y = spacingY_;
    for (auto& row : grid_.rows) {
      row.y = y;
      if (!row.isCollapsed) y += row.height + spacingY_;
    }
    float gridLeft = 0, gridRight = 0;
    if (!grid_.columns.empty()) {
      const auto &first = grid_.columns.front(), &last = grid_.columns.back();
      gridLeft = std::min(first.x, last.x);
      gridRight = std::max(first.x + first.width, last.x + last.width);
    }
    const bool hasGaps = spacingX_ > 0 || spacingY_ > 0;
    placeColumns(left, top);

    for (const auto& [group, begin, end] : grid_.groups) {
      group->blocks.clear();
      group->hasGaps = hasGaps;
      group->x = left + gridLeft;
      group->y = top + (begin < grid_.rows.size() ? grid_.rows[begin].y : contentHeight_);
      group->width = begin == end ? 0 : gridRight - gridLeft;
      group->height = 0;
    }
    for (size_t r = 0; r < grid_.rows.size(); ++r) {
      auto& row = grid_.rows[r];
      Box& b = *row.box;
      b.blocks.clear();
      b.hasGaps = hasGaps;
      b.width = gridRight - gridLeft;
      b.height = row.height;
      if (Box* group = row.group) {
        if (group->blocks.empty()) group->y = top + row.y;
        b.x = 0;
        b.y = top + row.y - group->y;
        if (!row.isCollapsed) group->height = b.y + b.height;
        group->blocks.push_back(&b);
      } else {
        b.x = left + gridLeft;
        b.y = top + row.y;
        box_.blocks.push_back(&b);
      }
      // Groups are listed where their first row is.
      if (row.group && row.group->blocks.size() == 1) box_.blocks.push_back(row.group);
      for (const auto& child : b.children) {
        if (child->isOutOfFlow()) layout_.addOutOfFlow(*child, b, 0, 0);
      }
    }
    for (const auto& [group, begin, end] : grid_.groups) {
      if (begin == end) box_.blocks.push_back(group);
      for (const auto& child : group->children) {
        if (child->isOutOfFlow()) layout_.addOutOfFlow(*child, *group, 0, 0);
      }
    }

    for (size_t i = 0; i < grid_.cells.size(); ++i) {
      const auto& cell = grid_.cells[i];
      const auto& row = grid_.rows[index(cell.row)];
      const auto& column = grid_.columns[index(isRtl_ ? cell.column + cell.columnSpan - 1 : cell.column)];
      Box& b = *cell.box;
      b.x = column.x - gridLeft;
      b.y = 0;
      float height = 0;
      size_t shown = 0;
      for (int r = 0; r < cell.rowSpan; ++r) {
        height += grid_.rows[index(cell.row + r)].height;
        shown += !grid_.rows[index(cell.row + r)].isCollapsed;
      }
      b.givenHeight = height + (shown > 0 ? gapsY(shown - 1) : 0);
      b.isCut = shown < index(cell.rowSpan);
      for (int c = 0; c < cell.columnSpan; ++c) b.isCut |= grid_.columns[index(cell.column + c)].isCollapsed;
      const VerticalAlign align = alignmentOf(b);
      b.freeAbove = align == VerticalAlign::Middle ? 0.5f : align == VerticalAlign::Bottom ? 1.f : 0.f;
      b.contentOffset = align == VerticalAlign::Baseline ? row.ascent - contents_[i].baseline : 0;
      layout_.layoutAsRoot(b, kIndefinite);
      row.box->blocks.push_back(&b);
      row.box->hasGaps |= cell.rowSpan > 1;
    }
    box_.naturalHeight = top + contentHeight_ + box_.padding.bottom + box_.borderWidth.bottom + box_.captionBelow;
  }

  // Behind everything else, so that their backgrounds are.
  void placeColumns(float left, float top) {
    const float height = std::max(0.f, contentHeight_ - gapsY(2));
    for (const auto& child : box_.children) {
      if (child->inside != Box::Inside::TableColumns) continue;
      child->blocks.clear();
      float x0 = kHuge, x1 = 0;
      for (const auto& c : grid_.columns) {
        if (!c.box || (c.box != child.get() && c.box->parent != child.get())) continue;
        x0 = std::min(x0, c.x);
        x1 = std::max(x1, c.x + c.width);
        if (c.box == child.get()) continue;
        Box& b = *c.box;
        const bool isFirst = std::find(child->blocks.begin(), child->blocks.end(), &b) == child->blocks.end();
        const float begin = isFirst ? c.x : std::min(b.x, c.x), end = std::max(isFirst ? 0 : b.x + b.width, c.x + c.width);
        b.x = begin;
        b.y = 0;
        b.width = end - begin;
        b.height = height;
        if (isFirst) child->blocks.push_back(&b);
      }
      x0 = std::min(x0, x1);
      child->x = left + x0;
      child->y = top + spacingY_;
      child->width = x1 - x0;
      child->height = height;
      for (Box* b : child->blocks) b->x -= x0;
      box_.blocks.push_back(child.get());
    }
  }

  // Shared borders are centered on the lines between the cells.
  void placeEdges() {
    if (grid_.edges.empty()) return;
    const float left = box_.contentX(), top = box_.captionAbove + box_.contentY();
    const auto rowLine = [&](size_t r) {
      return top + (r < grid_.rows.size() ? grid_.rows[r].y : contentHeight_);
    };
    const auto columnLine = [&](size_t c) {
      if (c < grid_.columns.size()) return left + grid_.columns[c].x + (isRtl_ ? grid_.columns[c].width : 0);
      const auto& last = grid_.columns.back();
      return left + last.x + (isRtl_ ? 0 : last.width);
    };
    for (auto& e : grid_.edges) {
      const auto r = index(e.row), c = index(e.column), n = index(e.length);
      const float half = e.side.width / 2;
      if (e.isHorizontal) {
        const float a = columnLine(c), b = columnLine(c + n), y = rowLine(r);
        e.rect = {std::min(a, b) - half, y - half, std::abs(b - a) + e.side.width, e.side.width};
      } else {
        const float x = columnLine(c), y = rowLine(r);
        e.rect = {x - half, y - half, e.side.width, rowLine(r + n) - y + e.side.width};
      }
    }
  }

  BlockLayout& layout_;
  Box& box_;
  const ComputedStyle& style_;
  TableGrid& grid_;
  bool isFixed_ = false, isRtl_ = false;
  float spacingX_ = 0, spacingY_ = 0;
  float contentHeight_ = 0;         // of the grid, with the gaps around it
  std::vector<Content> contents_;  // of the cells
};

void layoutTable(BlockLayout& layout, Box& box, float containerHeight) {
  TableLayout(layout, box).run(containerHeight);
}

ContentSizes tableContentSizes(BlockLayout& layout, Box& box) { return TableLayout(layout, box).contentSizes(); }

}  // namespace twb::layout
