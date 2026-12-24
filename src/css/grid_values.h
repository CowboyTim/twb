#pragma once

#include <span>
#include <string>

#include "css/grid_style.h"
#include "css/values.h"

// Values of the grid properties. The parsers may leave the cursor anywhere if
// they fail.

namespace twb::css {

// Sizes as they were written.
struct TrackBreadthValue {
  TrackBreadth::Kind kind = TrackBreadth::Kind::Auto;
  Value length;
  float fraction = 0;
};
struct TrackSizeValue {
  TrackBreadthValue min, max;
  bool hasLimit = false;
  Value limit;
};

struct GridData {
  TrackListOf<TrackSizeValue> tracks;
  GridAreas areas;
  GridLine line;
};

// For all of these, "none" and "auto" are the keyword 0.
bool parseGridTracks(Reader& c, ParseContext& context, Value& out);      // grid-template-rows and -columns
bool parseGridAreas(Reader& c, Value& out);
bool parseGridAutoTracks(Reader& c, ParseContext& context, Value& out);  // grid-auto-rows and -columns
bool parseGridAutoFlow(Reader& c, Value& out);
bool parseGridLine(Reader& c, ParseContext& context, Value& out);

// Shorthands, with one value for each longhand.
bool parseGridTemplate(Reader& c, ParseContext& context, std::span<Value, 3> out);
bool parseGrid(Reader& c, ParseContext& context, std::span<Value, 6> out);
// Up to four lines, in the order of grid-area. `out` has 2 or 4 elements.
bool parseGridPlacement(Reader& c, ParseContext& context, std::span<Value> out);

// The value of a grid longhand, or of a shorthand of the container.
void applyGridValue(Prop prop, const Value& v, const LengthContext& lengths, ComputedStyle& style);
void copyGridValue(Prop prop, const ComputedStyle& from, ComputedStyle& to);
std::string gridText(Prop prop, const ComputedStyle& style);

}  // namespace twb::css
