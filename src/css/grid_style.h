#pragma once

#include <cstdint>
#include <string>
#include <vector>

#include "css/length.h"

// What the grid properties of a container and its items say.
// https://www.w3.org/TR/css-grid-2/

namespace twb::css {

using LineNames = std::vector<std::string>;

// A list of tracks, with sizes as specified or as computed.
template <typename Size>
struct TrackListOf {
  enum class Repeat : uint8_t { None, Fill, Fit };

  std::vector<Size> tracks;
  // Of the line before each track, and of the last one. Where repeated tracks
  // go in between, the names before and after them are separate entries.
  std::vector<LineNames> names;
  // repeat(auto-fill, ...), of which the number depends on the room there is.
  Repeat repeat = Repeat::None;
  size_t repeatAt = 0;  // goes before this track
  std::vector<Size> repeated;
  std::vector<LineNames> repeatedNames;

  bool isNone() const { return tracks.empty() && repeat == Repeat::None; }
  bool operator==(const TrackListOf&) const = default;
};

struct GridAreas {
  size_t columns = 0;
  std::vector<std::string> cells;  // row by row; "" where there is no area

  size_t rows() const { return columns ? cells.size() / columns : 0; }
  bool operator==(const GridAreas&) const = default;
};

// Where an item starts or ends.
struct GridLine {
  enum class Kind : uint8_t { Auto, Line, Span } kind = Kind::Auto;
  int number = 0;  // 0: none was given
  std::string name;
  bool operator==(const GridLine&) const = default;
};

// One end of the range that the size of a track is in.
struct TrackBreadth {
  enum class Kind : uint8_t { Auto, MinContent, MaxContent, Length, Fraction } kind = Kind::Auto;
  css::Length length;
  float fraction = 0;
  bool operator==(const TrackBreadth&) const = default;
};

struct TrackSize {
  TrackBreadth min, max;
  // fit-content(): as if both ends were auto, but no larger than this unless it has to be.
  bool hasLimit = false;
  Length limit;
  bool operator==(const TrackSize&) const = default;
};

using TrackList = TrackListOf<TrackSize>;

struct GridContainer {
  TrackList rows, columns;
  GridAreas areas;
  std::vector<TrackSize> autoRows, autoColumns;  // empty: auto
  bool isColumnFlow = false, isDense = false;
  bool operator==(const GridContainer&) const = default;
};

struct GridPlacement {
  GridLine rowStart, columnStart, rowEnd, columnEnd;
  bool operator==(const GridPlacement&) const = default;
};

}  // namespace twb::css
