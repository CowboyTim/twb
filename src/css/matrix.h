#pragma once

#include <array>
#include <optional>
#include <span>
#include <string_view>

#include "gfx/geometry.h"

namespace twb::css {

struct Term;

// A transform of space. Columns come first, as in matrix3d(): m[4 * column + row].
struct Matrix {
  std::array<double, 16> m = {1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1};

  static Matrix translation(double x, double y, double z = 0);
  static Matrix scaling(double x, double y, double z = 1);
  static Matrix rotation(double x, double y, double z, double degrees);
  static Matrix skewing(double xDegrees, double yDegrees);
  static Matrix perspective(double distance);  // 0: none
  static Matrix flat(double a, double b, double c, double d, double e, double f);

  // First `o`, then this.
  Matrix operator*(const Matrix& o) const;
  bool operator==(const Matrix&) const = default;
  bool isIdentity() const { return *this == Matrix(); }
  bool isFlat() const;  // does nothing with depth
  std::optional<Matrix> inverse() const;
  // What it does to things at depth 0, seen from the front.
  gfx::Transform onPlane() const;
};

// Between two lists of functions, of which only the size of the box can tell: takes two
// functions without a name that have them, and a number from 0 to 1.
inline constexpr std::string_view kMixedTransforms = "-twb-mix";

// One transform function, for a box of this size.
Matrix matrixOf(const Term& function, float width, float height);
// All of them together, the last of which is applied first.
Matrix matrixOf(std::span<const Term> list, float width, float height);

// The parts of a matrix that can be animated separately.
struct Decomposed {
  std::array<double, 3> translation = {}, scale = {1, 1, 1}, skew = {};  // xy, xz, yz
  std::array<double, 4> perspective = {0, 0, 0, 1}, quaternion = {0, 0, 0, 1};
};
std::optional<Decomposed> decompose(const Matrix& m);
Matrix recompose(const Decomposed& d);
// Between two matrices.
Matrix mix(const Matrix& from, const Matrix& to, double at);

}  // namespace twb::css
