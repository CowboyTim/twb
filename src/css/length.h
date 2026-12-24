#pragma once

#include <cstdint>

namespace twb::css {

// Sizes that depend on the content. Only where a box may have them.
enum class Intrinsic : uint8_t { None, MinContent, MaxContent, FitContent, Stretch, Content };

// A computed length in CSS pixels: auto (or none), or px + percent% of whatever
// the property refers to. All other units have been resolved.
struct Length {
  bool isAuto = false;
  float px = 0;
  float percent = 0;
  Intrinsic intrinsic = Intrinsic::None;  // else isAuto is set, too

  static constexpr Length automatic() { return {true, 0, 0}; }
  static constexpr Length pixels(float v) { return {false, v, 0}; }
  static constexpr Length ofContent(Intrinsic i) { return {true, 0, 0, i}; }
  float resolve(float base) const { return px + percent * base / 100; }
  bool operator==(const Length&) const = default;
};

}  // namespace twb::css
