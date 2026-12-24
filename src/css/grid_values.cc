#include "css/grid_values.h"

#include <algorithm>
#include <cmath>
#include <unordered_map>
#include <utility>

#include "base/strings.h"
#include "css/properties.h"
#include "css/serialize.h"

namespace twb::css {
namespace {

using BreadthKind = TrackBreadth::Kind;
using Tracks = TrackListOf<TrackSizeValue>;

// More are left out. Pages that ask for this many want to see what happens.
constexpr size_t kMaxTracks = 10000;
constexpr size_t kMaxAreaCells = 100000;
constexpr int kMaxNumber = 1000000;

enum : uint8_t { kFlowColumn = 1, kFlowDense = 2 };

// Whether something can be the name of a line.
bool isLineName(const Token& t) {
  if (!t.is(TokenType::Ident)) return false;
  for (const char* s : {"span", "auto", "inherit", "initial", "unset", "revert", "revert-layer", "default"}) {
    if (equalsIgnoreAsciiCase(t.text, s)) return false;
  }
  return true;
}

// "[a b]", if it is there. False if there is something wrong with it.
bool parseNames(Reader& c, LineNames& out, bool& found) {
  found = !c.done() && c.peek()->is(TokenType::OpenSquare);
  if (!found) return true;
  for (Reader inside(c.contents()); !inside.done(); inside.next()) {
    if (!isLineName(*inside.peek())) return false;
    out.emplace_back(inside.peek()->text);
  }
  c.next();
  return true;
}

bool parseBreadth(Reader& c, ParseContext& context, TrackBreadthValue& out, bool allowFraction) {
  if (c.done()) return false;
  if (c.consumeIdent("auto")) {
    out.kind = BreadthKind::Auto;
  } else if (c.consumeIdent("min-content")) {
    out.kind = BreadthKind::MinContent;
  } else if (c.consumeIdent("max-content")) {
    out.kind = BreadthKind::MaxContent;
  } else if (c.peek()->is(TokenType::Dimension) && equalsIgnoreAsciiCase(c.peek()->text, "fr")) {
    if (!allowFraction || c.peek()->number < 0) return false;
    out.kind = BreadthKind::Fraction;
    out.fraction = finite(c.peek()->number);
    c.next();
  } else {
    out.kind = BreadthKind::Length;
    return parseNumeric(c, kLength | kPercent | kNonNegative, context, out.length);
  }
  return true;
}

bool parseTrackSize(Reader& c, ParseContext& context, TrackSizeValue& out) {
  out = {};
  if (c.done()) return false;
  if (isFunction(*c.peek(), "minmax")) {
    const auto parts = splitCommas(c.contents());
    if (parts.size() != 2) return false;
    Reader min(parts[0]), max(parts[1]);
    if (!parseBreadth(min, context, out.min, false) || !min.done()) return false;
    if (!parseBreadth(max, context, out.max, true) || !max.done()) return false;
    c.next();
    return true;
  }
  if (isFunction(*c.peek(), "fit-content")) {
    Reader inside(c.contents());
    if (!parseNumeric(inside, kLength | kPercent | kNonNegative, context, out.limit) || !inside.done()) return false;
    out.hasLimit = true;
    c.next();
    return true;
  }
  if (!parseBreadth(c, context, out.min, true)) return false;
  out.max = out.min;
  return true;
}

// Whether the size does not depend on what is inside, at least at one end.
bool isFixed(const TrackSizeValue& s) {
  return !s.hasLimit && (s.min.kind == BreadthKind::Length || s.max.kind == BreadthKind::Length);
}

void append(LineNames& to, const LineNames& from) { to.insert(to.end(), from.begin(), from.end()); }

// Tracks with names in between, without repetitions. `names` gets one more entry.
bool parseRun(Reader& c, ParseContext& context, std::vector<TrackSizeValue>& tracks, std::vector<LineNames>& names) {
  while (true) {
    bool found = false;
    names.emplace_back();
    if (!parseNames(c, names.back(), found)) return false;
    if (c.done()) return !tracks.empty();
    TrackSizeValue size;
    if (!parseTrackSize(c, context, size)) return false;
    tracks.push_back(std::move(size));
  }
}

// `end` is where the list may stop, apart from the end of the input.
bool parseTracks(Reader& c, ParseContext& context, Tracks& out, bool allowRepeat = true) {
  LineNames pending;  // of the line that comes next
  bool allFixed = true;
  size_t count = 0;
  const auto add = [&](const TrackSizeValue& s) {
    allFixed &= isFixed(s);
    ++count;
    if (out.tracks.size() >= kMaxTracks) return;
    out.names.push_back(std::exchange(pending, {}));
    out.tracks.push_back(s);
  };
  while (true) {
    bool hasNames = false;
    if (!parseNames(c, pending, hasNames)) return false;
    if (c.done() || c.peek()->isDelim('/')) break;
    if (!isFunction(*c.peek(), "repeat")) {
      TrackSizeValue size;
      if (!parseTrackSize(c, context, size)) return false;
      add(size);
      continue;
    }
    if (!allowRepeat) return false;
    const auto parts = splitCommas(c.contents());
    if (parts.size() != 2) return false;
    Reader times(parts[0]), what(parts[1]);
    std::vector<TrackSizeValue> tracks;
    std::vector<LineNames> names;
    if (!parseRun(what, context, tracks, names)) return false;
    ++count;
    const bool isFill = times.consumeIdent("auto-fill");
    if (isFill || times.consumeIdent("auto-fit")) {
      if (out.repeat != Tracks::Repeat::None || !times.done()) return false;
      for (const auto& t : tracks) allFixed &= isFixed(t);
      out.repeat = isFill ? Tracks::Repeat::Fill : Tracks::Repeat::Fit;
      out.repeatAt = out.tracks.size();
      out.names.push_back(std::exchange(pending, {}));
      out.repeated = std::move(tracks);
      out.repeatedNames = std::move(names);
    } else {
      Value n;
      const bool isLiteral = !times.done() && times.peek()->is(TokenType::Number);
      if (isLiteral && !times.peek()->isInteger) return false;
      if (!parseNumeric(times, kNumber, context, n) || !times.done()) return false;
      if (isLiteral && toNumber(n) < 1) return false;
      const double repetitions = std::max(1.0, std::round(toNumber(n)));
      for (double i = 0; i < repetitions && out.tracks.size() < kMaxTracks; ++i) {
        for (size_t t = 0; t < tracks.size(); ++t) {
          append(pending, names[t]);
          add(tracks[t]);
        }
        append(pending, names.back());
      }
    }
    c.next();
  }
  out.names.push_back(std::move(pending));
  return count > 0 && (out.repeat == Tracks::Repeat::None || allFixed);
}

Value ofData(GridData data) {
  auto all = std::make_shared<ValueData>();
  all->grid = std::make_shared<GridData>(std::move(data));
  Value v;
  v.kind = Value::Kind::Data;
  v.data = std::move(all);
  return v;
}

Value none() { return Value::ofKeyword(uint8_t{0}); }

// Adds one row, as in "head head . main".
bool addRow(GridAreas& areas, std::string_view row) {
  size_t n = 0;
  for (size_t i = 0; i < row.size();) {
    if (dom::isHtmlSpace(row[i])) {
      ++i;
      continue;
    }
    size_t end = i;
    if (row[i] == '.') {
      while (end < row.size() && row[end] == '.') ++end;
      areas.cells.emplace_back();
    } else {
      const auto isPart = [](char ch) {
        return isAsciiAlnum(ch) || ch == '-' || ch == '_' || static_cast<uint8_t>(ch) >= 0x80;
      };
      while (end < row.size() && isPart(row[end])) ++end;
      if (end == i) return false;
      areas.cells.emplace_back(row.substr(i, end - i));
    }
    i = end;
    ++n;
    if (areas.cells.size() > kMaxAreaCells) return false;
  }
  if (n == 0 || (areas.columns != 0 && areas.columns != n)) return false;
  areas.columns = n;
  return true;
}

// Whether every area is a rectangle.
bool isValid(const GridAreas& a) {
  struct Extent {
    size_t left, right, top, bottom, cells;
  };
  std::unordered_map<std::string_view, Extent> extents;
  for (size_t i = 0; i < a.cells.size(); ++i) {
    if (a.cells[i].empty()) continue;
    const size_t x = i % a.columns, y = i / a.columns;
    const auto [it, isNew] = extents.try_emplace(a.cells[i], Extent{x, x, y, y, 0});
    Extent& e = it->second;
    e = {std::min(e.left, x), std::max(e.right, x), std::min(e.top, y), std::max(e.bottom, y), e.cells + 1};
  }
  return std::all_of(extents.begin(), extents.end(), [](const auto& entry) {
    const Extent& e = entry.second;
    return (e.right - e.left + 1) * (e.bottom - e.top + 1) == e.cells;
  });
}

bool parseTemplateSide(Reader& c, ParseContext& context, Value& out) {
  if (c.consumeIdent("none")) {
    out = none();
    return true;
  }
  return parseGridTracks(c, context, out);
}

// "auto-flow", perhaps with "dense" on either side.
bool parseAutoFlowKeyword(Reader& c, uint8_t& flow) {
  bool dense = c.consumeIdent("dense");
  if (!c.consumeIdent("auto-flow")) return false;
  if (!dense) dense = c.consumeIdent("dense");
  if (dense) flow |= kFlowDense;
  return true;
}

// ---- Computed values ----

TrackBreadth computed(const TrackBreadthValue& v, const LengthContext& lengths) {
  TrackBreadth out;
  out.kind = v.kind;
  out.fraction = v.fraction;
  if (v.kind == BreadthKind::Length) out.length = toLength(v.length, lengths);
  return out;
}

TrackSize computed(const TrackSizeValue& v, const LengthContext& lengths) {
  TrackSize out{computed(v.min, lengths), computed(v.max, lengths), v.hasLimit, {}};
  if (v.hasLimit) out.limit = toLength(v.limit, lengths);
  return out;
}

std::vector<TrackSize> computed(const std::vector<TrackSizeValue>& list, const LengthContext& lengths) {
  std::vector<TrackSize> out;
  out.reserve(list.size());
  for (const auto& t : list) out.push_back(computed(t, lengths));
  return out;
}

TrackList computed(const Tracks& t, const LengthContext& lengths) {
  TrackList out;
  out.tracks = computed(t.tracks, lengths);
  out.names = t.names;
  out.repeat = static_cast<TrackList::Repeat>(t.repeat);
  out.repeatAt = t.repeatAt;
  out.repeated = computed(t.repeated, lengths);
  out.repeatedNames = t.repeatedNames;
  return out;
}

const GridContainer& containerOf(const ComputedStyle& s) {
  static const auto* initial = new GridContainer();
  return s.grid ? *s.grid : *initial;
}
const GridPlacement& placementOf(const ComputedStyle& s) {
  static const auto* initial = new GridPlacement();
  return s.gridPlacement ? *s.gridPlacement : *initial;
}

// Styles share these, so whoever changes one gets a copy.
template <typename T, typename Change>
void edit(std::shared_ptr<const T>& p, Change change) {
  auto copy = p ? std::make_shared<T>(*p) : std::make_shared<T>();
  change(*copy);
  p = std::move(copy);
}

// ---- Text ----

std::string text(const TrackBreadth& b) {
  switch (b.kind) {
    case BreadthKind::Auto: return "auto";
    case BreadthKind::MinContent: return "min-content";
    case BreadthKind::MaxContent: return "max-content";
    case BreadthKind::Fraction: return serialize(static_cast<double>(b.fraction)) + "fr";
    case BreadthKind::Length: return serialize(b.length);
  }
  return "";
}

std::string text(const TrackSize& s) {
  if (s.hasLimit) return "fit-content(" + serialize(s.limit) + ")";
  if (s.min == s.max) return text(s.min);
  return "minmax(" + text(s.min) + ", " + text(s.max) + ")";
}

std::string text(const LineNames& names) {
  std::string out;
  for (const std::string& n : names) out += (out.empty() ? "" : " ") + n;
  return "[" + out + "]";
}

void add(std::string& out, const std::string& more) {
  if (!out.empty() && !more.empty()) out += ' ';
  out += more;
}

std::string text(const std::vector<TrackSize>& tracks, const std::vector<LineNames>& names) {
  std::string out;
  for (size_t i = 0; i < std::max(tracks.size(), names.size()); ++i) {
    if (i < names.size() && !names[i].empty()) add(out, text(names[i]));
    if (i < tracks.size()) add(out, text(tracks[i]));
  }
  return out;
}

std::string text(const TrackList& list) {
  if (list.isNone()) return "none";
  if (list.repeat == TrackList::Repeat::None) return text(list.tracks, list.names);
  const auto at = static_cast<std::ptrdiff_t>(list.repeatAt);
  std::string out = text({list.tracks.begin(), list.tracks.begin() + at}, {list.names.begin(), list.names.begin() + at + 1});
  add(out, std::string("repeat(") + (list.repeat == TrackList::Repeat::Fill ? "auto-fill, " : "auto-fit, ") +
               text(list.repeated, list.repeatedNames) + ")");
  add(out, text({list.tracks.begin() + at, list.tracks.end()}, {list.names.begin() + at + 1, list.names.end()}));
  return out;
}

std::string rowText(const GridAreas& a, size_t row) {
  std::string out;
  for (size_t i = row * a.columns; i < (row + 1) * a.columns; ++i) add(out, a.cells[i].empty() ? "." : a.cells[i]);
  return '"' + out + '"';
}

std::string text(const GridAreas& a) {
  std::string out;
  for (size_t row = 0; row < a.rows(); ++row) add(out, rowText(a, row));
  return out.empty() ? "none" : out;
}

std::string flowText(const GridContainer& g) {
  return std::string(g.isColumnFlow ? "column" : g.isDense ? "" : "row") + (g.isDense ? g.isColumnFlow ? " dense" : "dense" : "");
}

std::string text(const GridLine& l) {
  if (l.kind == GridLine::Kind::Auto) return "auto";
  std::string out = l.kind == GridLine::Kind::Span ? "span" : "";
  const bool isPlain = l.kind == GridLine::Kind::Span && l.number <= 1 && !l.name.empty();
  if (l.number != 0 && !isPlain) add(out, std::to_string(l.number));
  add(out, l.name);
  return out;
}

std::string templateText(const GridContainer& g) {
  if (g.areas.cells.empty()) {
    if (g.rows.isNone() && g.columns.isNone()) return "none";
    return text(g.rows) + " / " + text(g.columns);
  }
  // Only possible with one size for every row of areas.
  if (g.rows.repeat != TrackList::Repeat::None || g.columns.repeat != TrackList::Repeat::None) return "";
  if (g.rows.tracks.size() != g.areas.rows()) return "";
  std::string out;
  for (size_t row = 0; row < g.areas.rows(); ++row) {
    if (!g.rows.names[row].empty()) add(out, text(g.rows.names[row]));
    add(out, rowText(g.areas, row));
    const std::string size = text(g.rows.tracks[row]);
    if (size != "auto") add(out, size);
  }
  if (!g.rows.names.back().empty()) add(out, text(g.rows.names.back()));
  if (!g.columns.isNone()) out += " / " + text(g.columns);
  return out;
}

std::string autoText(const std::vector<TrackSize>& tracks) { return tracks.empty() ? "auto" : text(tracks, {}); }

std::string gridText(const GridContainer& g) {
  const std::string rows = autoText(g.autoRows), columns = autoText(g.autoColumns);
  if (rows == "auto" && columns == "auto" && !g.isColumnFlow && !g.isDense) return templateText(g);
  if (!g.areas.cells.empty()) return "";
  const std::string flow = g.isDense ? "auto-flow dense" : "auto-flow";
  const auto with = [&](const std::string& size) { return size == "auto" ? flow : flow + " " + size; };
  if (g.isColumnFlow) return rows == "auto" && g.columns.isNone() ? text(g.rows) + " / " + with(columns) : "";
  return columns == "auto" && g.rows.isNone() ? with(rows) + " / " + text(g.columns) : "";
}

}  // namespace

// ---- Parsing ----

bool parseGridTracks(Reader& c, ParseContext& context, Value& out) {
  GridData data;
  if (!parseTracks(c, context, data.tracks)) return false;
  out = ofData(std::move(data));
  return true;
}

bool parseGridAreas(Reader& c, Value& out) {
  GridData data;
  while (!c.done() && c.peek()->is(TokenType::String)) {
    if (!addRow(data.areas, c.peek()->text)) return false;
    c.next();
  }
  if (data.areas.cells.empty() || !isValid(data.areas)) return false;
  out = ofData(std::move(data));
  return true;
}

bool parseGridAutoTracks(Reader& c, ParseContext& context, Value& out) {
  GridData data;
  while (!c.done() && !c.peek()->isDelim('/')) {
    TrackSizeValue size;
    if (!parseTrackSize(c, context, size)) return false;
    if (data.tracks.tracks.size() < kMaxTracks) data.tracks.tracks.push_back(std::move(size));
  }
  if (data.tracks.tracks.empty()) return false;
  out = ofData(std::move(data));
  return true;
}

bool parseGridAutoFlow(Reader& c, Value& out) {
  bool hasAxis = false, isDense = false, isColumn = false;
  while (!c.done()) {
    if (!isDense && c.consumeIdent("dense")) {
      isDense = true;
    } else if (!hasAxis && (c.consumeIdent("row") || (isColumn = c.consumeIdent("column")))) {
      hasAxis = true;
    } else {
      return false;
    }
  }
  if (!hasAxis && !isDense) return false;
  out = Value::ofKeyword(static_cast<uint8_t>((isColumn ? kFlowColumn : 0) | (isDense ? kFlowDense : 0)));
  return true;
}

bool parseGridLine(Reader& c, ParseContext& context, Value& out) {
  if (c.consumeIdent("auto")) {
    out = none();
    return true;
  }
  GridLine line;
  bool isSpan = c.consumeIdent("span"), hasNumber = false;
  while (!c.done()) {
    const Token& t = *c.peek();
    if (!hasNumber && (t.is(TokenType::Number) || t.is(TokenType::Function))) {
      if (t.is(TokenType::Number) && !t.isInteger) return false;
      Value n;
      if (!parseNumeric(c, kNumber, context, n)) return false;
      line.number = static_cast<int>(std::clamp(std::round(toNumber(n)), -1.0 * kMaxNumber, 1.0 * kMaxNumber));
      if (line.number == 0) return false;
      hasNumber = true;
    } else if (line.name.empty() && isLineName(t)) {
      line.name = t.text;
      c.next();
    } else {
      break;
    }
  }
  if (!isSpan) isSpan = c.consumeIdent("span");
  if ((!hasNumber && line.name.empty()) || (isSpan && line.number < 0)) return false;
  line.kind = isSpan ? GridLine::Kind::Span : GridLine::Kind::Line;
  GridData data;
  data.line = std::move(line);
  out = ofData(std::move(data));
  return true;
}

bool parseGridTemplate(Reader& c, ParseContext& context, std::span<Value, 3> out) {
  out[0] = out[1] = out[2] = none();
  if (Reader only = c; only.consumeIdent("none") && only.done()) {
    c = only;
    return true;
  }
  if (Reader sides = c; parseTemplateSide(sides, context, out[0]) && sides.consumeDelim('/') &&
                        parseTemplateSide(sides, context, out[1]) && sides.done()) {
    c = sides;
    return true;
  }
  // Rows of areas, each with its size.
  GridData rows, columns, areas;
  LineNames pending;
  while (!c.done() && !c.peek()->isDelim('/')) {
    bool found = false;
    if (!parseNames(c, pending, found)) return false;
    if (c.done() || !c.peek()->is(TokenType::String) || !addRow(areas.areas, c.peek()->text)) return false;
    c.next();
    TrackSizeValue size;
    if (!c.done() && !c.peek()->is(TokenType::OpenSquare) && !c.peek()->is(TokenType::String) && !c.peek()->isDelim('/') &&
        !parseTrackSize(c, context, size)) {
      return false;
    }
    rows.tracks.names.push_back(std::exchange(pending, {}));
    rows.tracks.tracks.push_back(std::move(size));
    if (!parseNames(c, pending, found)) return false;
  }
  if (areas.areas.cells.empty() || !isValid(areas.areas)) return false;
  rows.tracks.names.push_back(std::move(pending));
  out[1] = none();
  if (c.consumeDelim('/')) {
    if (!parseTracks(c, context, columns.tracks, false) || !c.done()) return false;
    out[1] = ofData(std::move(columns));
  }
  out[0] = ofData(std::move(rows));
  out[2] = ofData(std::move(areas));
  return true;
}

bool parseGrid(Reader& c, ParseContext& context, std::span<Value, 6> out) {
  for (Value& v : out) v = none();
  if (Reader r = c; parseGridTemplate(r, context, out.first<3>())) {
    c = r;
    return true;
  }
  for (Value& v : out) v = none();
  uint8_t flow = 0;
  if (Reader r = c; parseAutoFlowKeyword(r, flow)) {
    if (!r.done() && !r.peek()->isDelim('/') && !parseGridAutoTracks(r, context, out[3])) return false;
    if (!r.consumeDelim('/') || !parseTemplateSide(r, context, out[1]) || !r.done()) return false;
    c = r;
  } else {
    if (!parseTemplateSide(c, context, out[0]) || !c.consumeDelim('/') || !parseAutoFlowKeyword(c, flow)) return false;
    if (!c.done() && !parseGridAutoTracks(c, context, out[4])) return false;
    if (!c.done()) return false;
    flow |= kFlowColumn;
  }
  out[5] = Value::ofKeyword(flow);
  return true;
}

bool parseGridPlacement(Reader& c, ParseContext& context, std::span<Value> out) {
  size_t n = 0;
  do {
    if (n == out.size() || !parseGridLine(c, context, out[n++])) return false;
  } while (c.consumeDelim('/'));
  if (!c.done()) return false;
  // A name alone also counts for the opposite side.
  const auto fallback = [](const Value& v) {
    const bool isName = v.kind == Value::Kind::Data && v.data->grid->line.kind == GridLine::Kind::Line && v.data->grid->line.number == 0;
    return isName ? v : none();
  };
  for (; n < out.size(); ++n) out[n] = fallback(out[n < 2 ? 0 : n - 2]);
  return true;
}

// ---- Computing ----

void applyGridValue(Prop prop, const Value& v, const LengthContext& lengths, ComputedStyle& s) {
  const GridData* data = v.kind == Value::Kind::Data ? v.data->grid.get() : nullptr;
  const auto line = [&](GridLine GridPlacement::*field) {
    edit(s.gridPlacement, [&](GridPlacement& p) { p.*field = data ? data->line : GridLine(); });
  };
  switch (prop) {
    case Prop::GridRowStart: return line(&GridPlacement::rowStart);
    case Prop::GridRowEnd: return line(&GridPlacement::rowEnd);
    case Prop::GridColumnStart: return line(&GridPlacement::columnStart);
    case Prop::GridColumnEnd: return line(&GridPlacement::columnEnd);
    default: break;
  }
  edit(s.grid, [&](GridContainer& g) {
    switch (prop) {
      case Prop::GridTemplateRows: g.rows = data ? computed(data->tracks, lengths) : TrackList(); return;
      case Prop::GridTemplateColumns: g.columns = data ? computed(data->tracks, lengths) : TrackList(); return;
      case Prop::GridTemplateAreas: g.areas = data ? data->areas : GridAreas(); return;
      case Prop::GridAutoRows: g.autoRows = data ? computed(data->tracks.tracks, lengths) : std::vector<TrackSize>(); return;
      case Prop::GridAutoColumns: g.autoColumns = data ? computed(data->tracks.tracks, lengths) : std::vector<TrackSize>(); return;
      case Prop::GridAutoFlow:
        g.isColumnFlow = v.keyword & kFlowColumn;
        g.isDense = v.keyword & kFlowDense;
        return;
      default: return;
    }
  });
}

void copyGridValue(Prop prop, const ComputedStyle& from, ComputedStyle& to) {
  const auto container = [&](auto field) {
    if (from.grid == to.grid) return;
    edit(to.grid, [&](GridContainer& g) { g.*field = containerOf(from).*field; });
  };
  const auto item = [&](GridLine GridPlacement::*field) {
    if (from.gridPlacement == to.gridPlacement) return;
    edit(to.gridPlacement, [&](GridPlacement& p) { p.*field = placementOf(from).*field; });
  };
  switch (prop) {
    case Prop::GridTemplateRows: return container(&GridContainer::rows);
    case Prop::GridTemplateColumns: return container(&GridContainer::columns);
    case Prop::GridTemplateAreas: return container(&GridContainer::areas);
    case Prop::GridAutoRows: return container(&GridContainer::autoRows);
    case Prop::GridAutoColumns: return container(&GridContainer::autoColumns);
    case Prop::GridAutoFlow:
      container(&GridContainer::isColumnFlow);
      return container(&GridContainer::isDense);
    case Prop::GridRowStart: return item(&GridPlacement::rowStart);
    case Prop::GridRowEnd: return item(&GridPlacement::rowEnd);
    case Prop::GridColumnStart: return item(&GridPlacement::columnStart);
    case Prop::GridColumnEnd: return item(&GridPlacement::columnEnd);
    default: return;
  }
}

std::string gridText(Prop prop, const ComputedStyle& style) {
  const GridContainer& g = containerOf(style);
  const GridPlacement& p = placementOf(style);
  switch (prop) {
    case Prop::GridTemplateRows: return text(g.rows);
    case Prop::GridTemplateColumns: return text(g.columns);
    case Prop::GridTemplateAreas: return text(g.areas);
    case Prop::GridAutoRows: return autoText(g.autoRows);
    case Prop::GridAutoColumns: return autoText(g.autoColumns);
    case Prop::GridAutoFlow: return flowText(g);
    case Prop::GridRowStart: return text(p.rowStart);
    case Prop::GridRowEnd: return text(p.rowEnd);
    case Prop::GridColumnStart: return text(p.columnStart);
    case Prop::GridColumnEnd: return text(p.columnEnd);
    case Prop::GridTemplate: return templateText(g);
    case Prop::Grid: return gridText(g);
    default: return "";
  }
}

}  // namespace twb::css
