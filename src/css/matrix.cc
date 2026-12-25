#include "css/matrix.h"

#include <algorithm>
#include <cmath>
#include <numbers>

#include "css/terms.h"

namespace twb::css {
namespace {

constexpr double kDegree = std::numbers::pi / 180;

// Exact for quarter turns, so that upright things stay so.
double sine(double degrees) {
  const double r = std::remainder(degrees, 360);
  if (r == 0 || std::abs(r) == 180) return 0;
  if (std::abs(r) == 90) return r > 0 ? 1 : -1;
  return std::sin(r * kDegree);
}
double cosine(double degrees) { return sine(degrees + 90); }

using Vec3 = std::array<double, 3>;
double dot(const Vec3& a, const Vec3& b) { return a[0] * b[0] + a[1] * b[1] + a[2] * b[2]; }
Vec3 combine(const Vec3& a, const Vec3& b, double x, double y) {
  return {a[0] * x + b[0] * y, a[1] * x + b[1] * y, a[2] * x + b[2] * y};
}

}  // namespace

Matrix Matrix::translation(double x, double y, double z) {
  Matrix r;
  r.m[12] = x;
  r.m[13] = y;
  r.m[14] = z;
  return r;
}

Matrix Matrix::scaling(double x, double y, double z) {
  Matrix r;
  r.m[0] = x;
  r.m[5] = y;
  r.m[10] = z;
  return r;
}

Matrix Matrix::flat(double a, double b, double c, double d, double e, double f) {
  Matrix r;
  r.m[0] = a;
  r.m[1] = b;
  r.m[4] = c;
  r.m[5] = d;
  r.m[12] = e;
  r.m[13] = f;
  return r;
}

Matrix Matrix::rotation(double x, double y, double z, double degrees) {
  const double length = std::hypot(x, y, z);
  if (!(length > 0) || !std::isfinite(length)) return {};
  x /= length;
  y /= length;
  z /= length;
  const double s = sine(degrees), c = cosine(degrees), k = 1 - c;
  Matrix r;
  r.m = {x * x * k + c,     x * y * k + z * s, x * z * k - y * s, 0,  //
         x * y * k - z * s, y * y * k + c,     y * z * k + x * s, 0,  //
         x * z * k + y * s, y * z * k - x * s, z * z * k + c,     0,  //
         0,                 0,                 0,                 1};
  return r;
}

Matrix Matrix::skewing(double x, double y) {
  const auto tangent = [](double degrees) { return std::clamp(std::tan(degrees * kDegree), -1e6, 1e6); };
  Matrix r;
  r.m[4] = tangent(x);
  r.m[1] = tangent(y);
  return r;
}

Matrix Matrix::perspective(double distance) {
  Matrix r;
  // Nearer than a pixel counts as a pixel.
  if (distance > 0) r.m[11] = -1 / std::max(distance, 1.0);
  return r;
}

Matrix Matrix::operator*(const Matrix& o) const {
  Matrix r;
  for (size_t column = 0; column < 4; ++column) {
    for (size_t row = 0; row < 4; ++row) {
      double sum = 0;
      for (size_t k = 0; k < 4; ++k) sum += m[4 * k + row] * o.m[4 * column + k];
      r.m[4 * column + row] = sum;
    }
  }
  return r;
}

bool Matrix::isFlat() const {
  return m[2] == 0 && m[3] == 0 && m[6] == 0 && m[7] == 0 && m[8] == 0 && m[9] == 0 && m[10] == 1 && m[11] == 0 && m[14] == 0 && m[15] == 1;
}

std::optional<Matrix> Matrix::inverse() const {
  if (isFlat()) {
    const double det = m[0] * m[5] - m[1] * m[4];
    if (det == 0 || !std::isfinite(det)) return std::nullopt;
    return flat(m[5] / det, -m[1] / det, -m[4] / det, m[0] / det, (m[4] * m[13] - m[5] * m[12]) / det, (m[1] * m[12] - m[0] * m[13]) / det);
  }
  // Gauss and Jordan, with the largest pivot.
  std::array<double, 16> a = m;
  Matrix out;
  auto& b = out.m;
  for (size_t i = 0; i < 4; ++i) {
    size_t best = i;
    for (size_t row = i + 1; row < 4; ++row) {
      if (std::abs(a[4 * i + row]) > std::abs(a[4 * i + best])) best = row;
    }
    if (!(std::abs(a[4 * i + best]) > 1e-14)) return std::nullopt;
    for (size_t column = 0; column < 4 && best != i; ++column) {
      std::swap(a[4 * column + i], a[4 * column + best]);
      std::swap(b[4 * column + i], b[4 * column + best]);
    }
    const double pivot = a[4 * i + i];
    for (size_t column = 0; column < 4; ++column) {
      a[4 * column + i] /= pivot;
      b[4 * column + i] /= pivot;
    }
    for (size_t row = 0; row < 4; ++row) {
      const double by = a[4 * i + row];
      if (row == i || by == 0) continue;
      for (size_t column = 0; column < 4; ++column) {
        a[4 * column + row] -= by * a[4 * column + i];
        b[4 * column + row] -= by * b[4 * column + i];
      }
    }
  }
  return out;
}

gfx::Transform Matrix::onPlane() const {
  double w = m[15];
  if (m[3] != 0 || m[7] != 0 || !(std::abs(w) > 1e-9)) w = 1;  // then it matters
  const auto f = [&](size_t i) { return static_cast<float>(std::clamp(std::isfinite(m[i] / w) ? m[i] / w : 0, -4e6, 4e6)); };
  return {f(0), f(1), f(4), f(5), f(12), f(13), f(3), f(7), f(15)};
}

Matrix matrixOf(const Term& f, float width, float height) {
  if (!f.is(Term::Kind::Function)) return {};
  const std::string& name = f.text;
  // Of the parts that are no commas.
  std::array<const Term*, 16> args{};
  size_t n = 0;
  for (const Term& t : f.parts) {
    if (!t.is(Term::Kind::Comma) && n < args.size()) args[n++] = &t;
  }
  const auto number = [&](size_t i, double otherwise) {
    if (i >= n) return otherwise;
    // Percentages are for scales.
    return args[i]->is(Term::Kind::Length) && args[i]->percent != 0 ? static_cast<double>(args[i]->percent) / 100 : args[i]->number;
  };
  const auto length = [&](size_t i, float base) { return i < n ? static_cast<double>(args[i]->toLength().resolve(base)) : 0.0; };
  if (name == "matrix") return Matrix::flat(number(0, 1), number(1, 0), number(2, 0), number(3, 1), number(4, 0), number(5, 0));
  if (name == "matrix3d") {
    Matrix r;
    for (size_t i = 0; i < 16; ++i) r.m[i] = number(i, 0);
    return r;
  }
  if (name == "translate" || name == "translate3d") return Matrix::translation(length(0, width), length(1, height), length(2, 0));
  if (name == "translateX") return Matrix::translation(length(0, width), 0);
  if (name == "translateY") return Matrix::translation(0, length(0, height));
  if (name == "translateZ") return Matrix::translation(0, 0, length(0, 0));
  if (name == "scale") return Matrix::scaling(number(0, 1), number(1, number(0, 1)));
  if (name == "scale3d") return Matrix::scaling(number(0, 1), number(1, 1), number(2, 1));
  if (name == "scaleX") return Matrix::scaling(number(0, 1), 1);
  if (name == "scaleY") return Matrix::scaling(1, number(0, 1));
  if (name == "scaleZ") return Matrix::scaling(1, 1, number(0, 1));
  if (name == "rotate" || name == "rotateZ") return Matrix::rotation(0, 0, 1, number(0, 0));
  if (name == "rotateX") return Matrix::rotation(1, 0, 0, number(0, 0));
  if (name == "rotateY") return Matrix::rotation(0, 1, 0, number(0, 0));
  if (name == "rotate3d") return Matrix::rotation(number(0, 0), number(1, 0), number(2, 0), number(3, 0));
  if (name == "skew") return Matrix::skewing(number(0, 0), number(1, 0));
  if (name == "skewX") return Matrix::skewing(number(0, 0), 0);
  if (name == "skewY") return Matrix::skewing(0, number(0, 0));
  if (name == kMixedTransforms && n == 3) return mix(matrixOf(args[0]->parts, width, height), matrixOf(args[1]->parts, width, height), args[2]->number);
  if (name == "perspective") return n && args[0]->is(Term::Kind::Length) ? Matrix::perspective(std::max(1.0, args[0]->number)) : Matrix();
  return {};
}

Matrix matrixOf(std::span<const Term> list, float width, float height) {
  Matrix r;
  for (const Term& t : list) r = r * matrixOf(t, width, height);
  return r;
}

// As in CSS Transforms Module Level 2, "Decomposing a 3D matrix".
std::optional<Decomposed> decompose(const Matrix& matrix) {
  std::array<double, 16> m = matrix.m;
  if (!(std::abs(m[15]) > 1e-12)) return std::nullopt;
  for (double& v : m) v /= matrix.m[15];
  Matrix plain{m};
  plain.m[3] = plain.m[7] = plain.m[11] = 0;
  plain.m[15] = 1;
  const auto inverse = plain.inverse();
  if (!inverse) return std::nullopt;
  Decomposed d;
  if (m[3] != 0 || m[7] != 0 || m[11] != 0) {
    const double right[4] = {m[3], m[7], m[11], m[15]};
    for (size_t i = 0; i < 4; ++i) {
      d.perspective[i] = 0;
      for (size_t k = 0; k < 4; ++k) d.perspective[i] += right[k] * inverse->m[4 * i + k];
    }
  }
  d.translation = {m[12], m[13], m[14]};
  Vec3 row[3];
  for (size_t i = 0; i < 3; ++i) row[i] = {m[4 * i], m[4 * i + 1], m[4 * i + 2]};
  const auto normalize = [](Vec3& v) {
    const double length = std::sqrt(dot(v, v));
    if (length > 0) v = {v[0] / length, v[1] / length, v[2] / length};
    return length;
  };
  const auto divide = [](double a, double b) { return b != 0 ? a / b : 0; };
  d.scale[0] = normalize(row[0]);
  d.skew[0] = dot(row[0], row[1]);
  row[1] = combine(row[1], row[0], 1, -d.skew[0]);
  d.scale[1] = normalize(row[1]);
  d.skew[0] = divide(d.skew[0], d.scale[1]);
  d.skew[1] = dot(row[0], row[2]);
  row[2] = combine(row[2], row[0], 1, -d.skew[1]);
  d.skew[2] = dot(row[1], row[2]);
  row[2] = combine(row[2], row[1], 1, -d.skew[2]);
  d.scale[2] = normalize(row[2]);
  d.skew[1] = divide(d.skew[1], d.scale[2]);
  d.skew[2] = divide(d.skew[2], d.scale[2]);
  const Vec3 cross = {row[1][1] * row[2][2] - row[1][2] * row[2][1], row[1][2] * row[2][0] - row[1][0] * row[2][2],
                      row[1][0] * row[2][1] - row[1][1] * row[2][0]};
  if (dot(row[0], cross) < 0) {
    for (size_t i = 0; i < 3; ++i) {
      d.scale[i] *= -1;
      for (double& v : row[i]) v *= -1;
    }
  }
  // By way of the largest of the four, as signs say nothing about ones that are zero.
  const auto r = [&](size_t i, size_t k) { return row[k][i]; };
  const double trace = r(0, 0) + r(1, 1) + r(2, 2);
  auto& q = d.quaternion;
  if (trace > 0) {
    const double k = 2 * std::sqrt(1 + trace);
    q = {(r(2, 1) - r(1, 2)) / k, (r(0, 2) - r(2, 0)) / k, (r(1, 0) - r(0, 1)) / k, k / 4};
  } else {
    const size_t i = r(0, 0) >= r(1, 1) && r(0, 0) >= r(2, 2) ? 0 : r(1, 1) >= r(2, 2) ? 1 : 2, j = (i + 1) % 3, l = (i + 2) % 3;
    const double k = 2 * std::sqrt(std::max(1e-12, 1 + r(i, i) - r(j, j) - r(l, l)));
    q[i] = k / 4;
    q[j] = (r(j, i) + r(i, j)) / k;
    q[l] = (r(l, i) + r(i, l)) / k;
    q[3] = (r(l, j) - r(j, l)) / k;
  }
  return d;
}

Matrix recompose(const Decomposed& d) {
  Matrix r;
  r.m[3] = d.perspective[0];
  r.m[7] = d.perspective[1];
  r.m[11] = d.perspective[2];
  r.m[15] = d.perspective[3];
  r = r * Matrix::translation(d.translation[0], d.translation[1], d.translation[2]);
  const auto [x, y, z, w] = d.quaternion;
  Matrix turn;
  turn.m = {1 - 2 * (y * y + z * z), 2 * (x * y + z * w),     2 * (x * z - y * w),     0,  //
            2 * (x * y - z * w),     1 - 2 * (x * x + z * z), 2 * (y * z + x * w),     0,  //
            2 * (x * z + y * w),     2 * (y * z - x * w),     1 - 2 * (x * x + y * y), 0,  //
            0,                       0,                       0,                       1};
  r = r * turn;
  Matrix skew;
  if (d.skew[2] != 0) {
    skew.m[9] = d.skew[2];
    r = r * skew;
  }
  if (d.skew[1] != 0) {
    skew = {};
    skew.m[8] = d.skew[1];
    r = r * skew;
  }
  if (d.skew[0] != 0) {
    skew = {};
    skew.m[4] = d.skew[0];
    r = r * skew;
  }
  return r * Matrix::scaling(d.scale[0], d.scale[1], d.scale[2]);
}

Matrix mix(const Matrix& from, const Matrix& to, double at) {
  const auto a = decompose(from), b = decompose(to);
  // Some have no parts. Then there is nothing in between.
  if (!a || !b) return at < 0.5 ? from : to;
  Decomposed d;
  const auto blend = [&](auto& out, const auto& x, const auto& y) {
    for (size_t i = 0; i < out.size(); ++i) out[i] = x[i] + (y[i] - x[i]) * at;
  };
  blend(d.translation, a->translation, b->translation);
  blend(d.scale, a->scale, b->scale);
  blend(d.skew, a->skew, b->skew);
  blend(d.perspective, a->perspective, b->perspective);
  std::array<double, 4> q = b->quaternion;
  double cosine = 0;
  for (size_t i = 0; i < 4; ++i) cosine += a->quaternion[i] * q[i];
  if (cosine < 0) {  // the shorter way round
    cosine = -cosine;
    for (double& v : q) v = -v;
  }
  if (cosine > 1 - 1e-9) {
    blend(d.quaternion, a->quaternion, q);
  } else {
    const double angle = std::acos(cosine), s = std::sin(angle);
    const double wa = std::sin((1 - at) * angle) / s, wb = std::sin(at * angle) / s;
    for (size_t i = 0; i < 4; ++i) d.quaternion[i] = a->quaternion[i] * wa + q[i] * wb;
  }
  return recompose(d);
}

}  // namespace twb::css
