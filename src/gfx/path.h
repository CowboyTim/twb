#pragma once

#include <cstdint>
#include <optional>
#include <vector>

#include "gfx/geometry.h"

// Shapes made of lines and curves, for what the GPU process has no command for:
// <canvas>, SVG and clip-path.

namespace twb::gfx {

struct Point {
  double x = 0, y = 0;
  bool operator==(const Point&) const = default;
};

// An affine transform in double precision.
struct Affine {
  double a = 1, b = 0, c = 0, d = 1, e = 0, f = 0;

  static Affine translation(double x, double y) { return {1, 0, 0, 1, x, y}; }
  static Affine scaling(double x, double y) { return {x, 0, 0, y, 0, 0}; }
  static Affine rotation(double radians);
  // First `o`, then this.
  Affine operator*(const Affine& o) const {
    return {a * o.a + c * o.b, b * o.a + d * o.b, a * o.c + c * o.d, b * o.c + d * o.d, a * o.e + c * o.f + e, b * o.e + d * o.f + f};
  }
  Point map(Point p) const { return {a * p.x + c * p.y + e, b * p.x + d * p.y + f}; }
  double determinant() const { return a * d - b * c; }
  bool isFinite() const;
  std::optional<Affine> inverse() const;
  double scale() const;  // how much larger things get by it, about
  bool operator==(const Affine&) const = default;
};

// A polygon, or a line that is not closed, without repeated points.
struct Contour {
  std::vector<Point> points;
  std::vector<bool> isSmooth;  // for each point, whether it is within a curve
  bool isClosed = false;
};

class Path {
 public:
  enum class Verb : uint8_t { Move, Line, Quad, Cubic, Close };

  bool empty() const { return verbs_.empty(); }
  size_t size() const { return verbs_.size(); }
  const std::vector<Verb>& verbs() const { return verbs_; }
  const std::vector<Point>& points() const { return points_; }  // 1, 1, 2, 3 and 0 for each verb
  std::optional<Point> current() const;

  // Without a point to start from, a line or a curve starts at its first one.
  void moveTo(Point p);
  void lineTo(Point p);
  void quadTo(Point c, Point p);
  void cubicTo(Point c1, Point c2, Point p);
  void close();
  void clear() { *this = {}; }

  void addRect(double x, double y, double w, double h);
  // Clockwise from the top left. Radii have to fit.
  void addRoundedRect(double x, double y, double w, double h, const Corners& corners);
  // Part of an ellipse. Goes there with a line, if there is a point already.
  void arc(double x, double y, double rx, double ry, double rotation, double start, double sweep);
  void arcTo(Point p1, Point p2, double radius);  // as in <canvas>
  // As in SVG: from the current point to p, with an ellipse of these radii.
  void arcTo(double rx, double ry, double rotation, bool isLarge, bool isClockwise, Point p);
  void append(const Path& o, const Affine& t = {}, bool isConnected = false);

  Path transformed(const Affine& t) const;
  // Lines instead of curves, at most `tolerance` away from them.
  // With `turn`, no line of a curve turns further than this (in radians) from the
  // one before, and the first and last ones have the directions of its ends.
  std::vector<Contour> flatten(double tolerance, double turn = 0) const;
  // Around the curves themselves, not their control points. Nothing if empty.
  std::optional<Rect> bounds() const;

 private:
  std::vector<Verb> verbs_;
  std::vector<Point> points_;
  Point start_;  // of the current part
};

enum class FillRule : uint8_t { NonZero, EvenOdd };
// Points on the outline are inside.
bool contains(const std::vector<Contour>& contours, FillRule rule, Point p);

struct StrokeStyle {
  enum class Cap : uint8_t { Butt, Round, Square };
  enum class Join : uint8_t { Miter, Round, Bevel };
  double width = 1;
  Cap cap = Cap::Butt;
  Join join = Join::Miter;
  double miterLimit = 10;
  std::vector<double> dashes = {};  // none: a solid line
  double dashOffset = 0;
  bool showsDots = false;  // whether lines without a length have caps
};

// The outline of a line along the path, to be filled with FillRule::NonZero.
std::vector<Contour> stroke(const Path& path, const StrokeStyle& style, double tolerance);
std::vector<Contour> transformed(std::vector<Contour> contours, const Affine& t);
std::optional<Rect> boundsOf(const std::vector<Contour>& contours);

// Distances along a path.
class PathMeasure {
 public:
  explicit PathMeasure(const Path& path);
  double length() const { return length_; }
  struct Place {
    Point point;
    double angle = 0;  // of the direction there
  };
  Place at(double distance) const;

 private:
  struct Line {
    Point from, to;
    double start = 0, length = 0;
  };
  std::vector<Line> lines_;
  Point first_;
  double length_ = 0;
};

}  // namespace twb::gfx
