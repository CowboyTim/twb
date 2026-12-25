#pragma once

#include <array>
#include <functional>
#include <memory>
#include <optional>
#include <vector>

#include "layout/svg.h"

// The <filter> elements of SVG: a number of steps, each of which makes a picture out
// of those of earlier ones.

namespace twb::layout {

struct SvgEffect {
  enum class Kind : uint8_t { Nothing, Blur, Offset, Flood, Merge, Composite, Arithmetic, Matrix, Transfer, Shadow, Morphology, Turbulence, Tile, Displacement, Convolution };
  static constexpr int kSource = -1, kSourceAlpha = -2, kEmpty = -3;
  Kind kind = Kind::Nothing;
  bool isLinear = true;     // the colours are mixed as light
  std::vector<int> inputs;  // which step, or one of the above
  std::optional<float> x, y, width, height;  // where its result is, instead of everywhere
  // Blur: how far. Offset and Shadow: by how much. Morphology: the radii. Turbulence: the frequencies.
  double byX = 0, byY = 0;
  double sigma = 0;                    // of a shadow
  gfx::Color color;                    // Flood, Shadow
  gfx::Composite how = gfx::Composite::SourceOver;
  std::array<double, 4> factors = {};  // Arithmetic. Displacement: the scale
  std::array<float, 20> matrix = {};   // as in gfx::Filter
  std::shared_ptr<const std::array<std::array<uint8_t, 256>, 4>> tables;  // Transfer
  // Morphology: it grows. Turbulence: it is noise, rather than turbulence. Convolution: opacity stays.
  bool isOther = false;
  bool isStitched = false;             // Turbulence
  int octaves = 1, seed = 0;           // Turbulence
  std::array<uint8_t, 2> channels = {3, 3};  // Displacement
  // Convolution.
  int columns = 0, rows = 0, targetX = 0, targetY = 0;
  enum class Edge : uint8_t { Duplicate, Wrap, None } edge = Edge::Duplicate;
  std::vector<double> kernel;          // turned around already, and divided
  double bias = 0;
};

struct SvgFilter {
  bool isOfBox = true;            // `area` is in parts of the box
  bool hasLengthsOfBox = false;   // and so are the lengths of the steps
  gfx::Rect area;
  std::vector<SvgEffect> effects;
  Fingerprint fingerprint = {};

  // What it shows something in, for a thing with this box.
  gfx::Rect areaFor(const gfx::Rect& box) const;
};

// `styleOf` is for the elements in there. Percentages refer to what is in `room`.
std::shared_ptr<const SvgFilter> readFilter(const dom::Element& e, const svg::Room& room,
                                            const std::function<std::shared_ptr<const css::ComputedStyle>(const dom::Element&)>& styleOf);
// `to` is from the coordinates of what is drawn to the bitmap.
void apply(gfx::Bitmap& on, const SvgFilter& filter, const gfx::Rect& box, const gfx::Affine& to);
// About the same for the GPU, which knows only a few. Empty if that is impossible.
std::vector<gfx::Filter> filtersLike(const SvgFilter& filter, const gfx::Rect& box);

}  // namespace twb::layout
