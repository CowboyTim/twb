#include "gfx/path.h"

#include <algorithm>
#include <cmath>
#include <numbers>
#include <utility>

namespace twb::gfx {
namespace {

constexpr double kPi = std::numbers::pi;
constexpr double kFar = 1e9;  // keeps later arithmetic exact enough
constexpr size_t kMaxDashes = 100000;

Point bounded(Point p) {
  const auto one = [](double v) { return std::isnan(v) ? 0 : std::clamp(v, -kFar, kFar); };
  return {one(p.x), one(p.y)};
}
Point operator+(Point a, Point b) { return {a.x + b.x, a.y + b.y}; }
Point operator-(Point a, Point b) { return {a.x - b.x, a.y - b.y}; }
Point operator*(Point a, double by) { return {a.x * by, a.y * by}; }
double length(Point p) { return std::hypot(p.x, p.y); }
double cross(Point a, Point b) { return a.x * b.y - a.y * b.x; }
double dot(Point a, Point b) { return a.x * b.x + a.y * b.y; }
Point turned(Point p) { return {-p.y, p.x}; }

int steps(double deviation, double tolerance) {
  const double n = std::ceil(std::sqrt(deviation / std::max(tolerance, 1e-9)));
  return static_cast<int>(std::clamp(n, 1.0, 500.0));
}

Point onQuad(Point a, Point b, Point c, double t) {
  const double s = 1 - t;
  return a * (s * s) + b * (2 * s * t) + c * (t * t);
}
Point onCubic(Point a, Point b, Point c, Point d, double t) {
  const double s = 1 - t;
  return a * (s * s * s) + b * (3 * s * s * t) + c * (3 * s * t * t) + d * (t * t * t);
}

// How far a curve turns, at most.
double turnOf(std::initializer_list<Point> points) {
  double out = 0;
  Point last;
  const Point* before = points.begin();
  for (const Point* p = before + 1; p != points.end(); before = p++) {
    const Point way = *p - *before;
    if (way == Point()) continue;
    if (!(last == Point())) out += std::abs(std::atan2(cross(last, way), dot(last, way)));
    last = way;
  }
  return out;
}

// The angle that takes a circle with this radius `tolerance` away from its lines.
double stepOf(double radius, double tolerance) {
  const double part = std::clamp(tolerance / std::max(radius, 1e-9), 1e-6, 1.0);
  return std::max(2 * std::acos(1 - part), kPi / 180);
}

void add(Contour& to, Point p, bool isSmooth) {
  if (!to.points.empty() && to.points.back() == p) {
    if (!isSmooth) to.isSmooth.back() = false;
    return;
  }
  to.points.push_back(p);
  to.isSmooth.push_back(isSmooth);
}

}  // namespace

// ---- Affine ----

Affine Affine::rotation(double radians) {
  const double s = std::sin(radians), c = std::cos(radians);
  return {c, s, -s, c, 0, 0};
}

bool Affine::isFinite() const {
  return std::isfinite(a) && std::isfinite(b) && std::isfinite(c) && std::isfinite(d) && std::isfinite(e) && std::isfinite(f);
}

std::optional<Affine> Affine::inverse() const {
  const double det = determinant();
  if (!std::isfinite(det) || det == 0) return std::nullopt;
  const Affine out{d / det, -b / det, -c / det, a / det, (c * f - d * e) / det, (b * e - a * f) / det};
  if (!out.isFinite()) return std::nullopt;
  return out;
}

double Affine::scale() const { return std::sqrt(std::abs(determinant())); }

// ---- Path ----

std::optional<Point> Path::current() const {
  if (verbs_.empty()) return std::nullopt;
  return verbs_.back() == Verb::Close ? start_ : points_.back();
}

void Path::moveTo(Point p) {
  start_ = bounded(p);
  if (!verbs_.empty() && verbs_.back() == Verb::Move) {
    points_.back() = start_;
    return;
  }
  verbs_.push_back(Verb::Move);
  points_.push_back(start_);
}

void Path::lineTo(Point p) {
  if (verbs_.empty()) return moveTo(p);
  if (verbs_.back() == Verb::Close) moveTo(start_);
  verbs_.push_back(Verb::Line);
  points_.push_back(bounded(p));
}

void Path::quadTo(Point c, Point p) {
  if (verbs_.empty()) moveTo(c);
  if (verbs_.back() == Verb::Close) moveTo(start_);
  verbs_.push_back(Verb::Quad);
  points_.insert(points_.end(), {bounded(c), bounded(p)});
}

void Path::cubicTo(Point c1, Point c2, Point p) {
  if (verbs_.empty()) moveTo(c1);
  if (verbs_.back() == Verb::Close) moveTo(start_);
  verbs_.push_back(Verb::Cubic);
  points_.insert(points_.end(), {bounded(c1), bounded(c2), bounded(p)});
}

void Path::close() {
  if (!verbs_.empty() && verbs_.back() != Verb::Close) verbs_.push_back(Verb::Close);
}

void Path::addRect(double x, double y, double w, double h) {
  moveTo({x, y});
  lineTo({x + w, y});
  lineTo({x + w, y + h});
  lineTo({x, y + h});
  close();
}

void Path::addRoundedRect(double x, double y, double w, double h, const Corners& corners) {
  if (corners.areSquare()) return addRect(x, y, w, h);
  constexpr double k = 0.5522847498;  // for a quarter of a circle
  const Point at[4] = {{x, y}, {x + w, y}, {x + w, y + h}, {x, y + h}};
  const Point along[4] = {{1, 0}, {0, 1}, {-1, 0}, {0, -1}};  // from each corner to the next
  for (int i = 0; i < 4; ++i) {
    const Point r{static_cast<double>(corners.x[i]), static_cast<double>(corners.y[i])};
    const auto by = [&](Point direction, double part) { return Point{direction.x * r.x * part, direction.y * r.y * part}; };
    const Point back = along[(i + 3) % 4] * -1;
    const Point from = at[i] + by(back, 1), to = at[i] + by(along[i], 1);
    if (i == 0) {
      moveTo(from);
    } else {
      lineTo(from);
    }
    if (r.x > 0 && r.y > 0) cubicTo(at[i] + by(back, 1 - k), at[i] + by(along[i], 1 - k), to);
  }
  close();
}

void Path::arc(double x, double y, double rx, double ry, double rotation, double start, double sweep) {
  const Affine t = Affine::translation(x, y) * Affine::rotation(rotation) * Affine::scaling(rx, ry);
  const auto on = [&](double angle) { return t.map({std::cos(angle), std::sin(angle)}); };
  if (verbs_.empty()) {
    moveTo(on(start));
  } else {
    lineTo(on(start));
  }
  // An eighth of a circle at a time is exact to a few millionths of its radius.
  const int n = static_cast<int>(std::ceil(std::min(std::abs(sweep), 4 * kPi) / (kPi / 4) - 1e-9));
  if (n <= 0) return;
  const double step = sweep / n, k = 4.0 / 3 * std::tan(step / 4);
  for (int i = 0; i < n; ++i) {
    const double from = start + i * step, to = from + step;
    const Point a{std::cos(from), std::sin(from)}, b{std::cos(to), std::sin(to)};
    cubicTo(t.map(a + turned(a) * k), t.map(b - turned(b) * k), t.map(b));
  }
}

void Path::arcTo(Point p1, Point p2, double radius) {
  const std::optional<Point> from = current();
  if (!from) return moveTo(p1);
  const Point a = *from - p1, b = p2 - p1;
  const double la = length(a), lb = length(b);
  if (la == 0 || lb == 0 || radius == 0 || std::abs(cross(a, b)) < 1e-9 * la * lb) return lineTo(p1);
  const Point ua = a * (1 / la), ub = b * (1 / lb);
  const double angle = std::acos(std::clamp(dot(ua, ub), -1.0, 1.0));
  const double along = radius / std::tan(angle / 2);
  const Point start = p1 + ua * along, end = p1 + ub * along;
  const double side = cross(ua, ub) > 0 ? 1 : -1;  // where the middle is, from the first line
  const Point middle = start + turned(ua) * (side * radius);
  const Point s = start - middle, e = end - middle;
  arc(middle.x, middle.y, radius, radius, 0, std::atan2(s.y, s.x), std::atan2(cross(s, e), dot(s, e)));
}

void Path::arcTo(double rx, double ry, double rotation, bool isLarge, bool isClockwise, Point p) {
  const Point from = current().value_or(p);
  rx = std::abs(rx);
  ry = std::abs(ry);
  if (from == p) return;
  if (!(rx > 0 && ry > 0)) return lineTo(p);
  // https://www.w3.org/TR/SVG2/implnote.html#ArcConversionEndpointToCenter
  const Point half = Affine::rotation(-rotation).map((from - p) * 0.5);
  const double size = (half.x * half.x) / (rx * rx) + (half.y * half.y) / (ry * ry);
  if (size > 1) {
    rx *= std::sqrt(size);
    ry *= std::sqrt(size);
  }
  const double u = rx * half.y, v = ry * half.x, down = u * u + v * v;
  const double factor = (isLarge == isClockwise ? -1 : 1) * std::sqrt(std::max(0.0, (rx * rx * ry * ry - down) / down));
  const Point c{factor * rx * half.y / ry, -factor * ry * half.x / rx};
  const Point middle = Affine::rotation(rotation).map(c) + (from + p) * 0.5;
  const Point s{(half.x - c.x) / rx, (half.y - c.y) / ry}, e{(-half.x - c.x) / rx, (-half.y - c.y) / ry};
  double sweep = std::atan2(cross(s, e), dot(s, e));
  if (isClockwise && sweep < 0) sweep += 2 * kPi;
  if (!isClockwise && sweep > 0) sweep -= 2 * kPi;
  arc(middle.x, middle.y, rx, ry, rotation, std::atan2(s.y, s.x), sweep);
  points_.back() = bounded(p);  // exactly
}

void Path::append(const Path& o, const Affine& t, bool isConnected) {
  const Path same = &o == this ? o : Path();  // which would change while it is read
  const Path& from = &o == this ? same : o;
  size_t at = 0;
  for (const Verb v : from.verbs_) {
    const Point* p = &from.points_[std::min(at, from.points_.size() - 1)];
    switch (v) {
      case Verb::Move:
        if (std::exchange(isConnected, false) && !verbs_.empty()) {
          lineTo(t.map(p[0]));
        } else {
          moveTo(t.map(p[0]));
        }
        at += 1;
        break;
      case Verb::Line: lineTo(t.map(p[0])); at += 1; break;
      case Verb::Quad: quadTo(t.map(p[0]), t.map(p[1])); at += 2; break;
      case Verb::Cubic: cubicTo(t.map(p[0]), t.map(p[1]), t.map(p[2])); at += 3; break;
      case Verb::Close: close(); break;
    }
  }
}

Path Path::transformed(const Affine& t) const {
  Path out = *this;
  for (Point& p : out.points_) p = bounded(t.map(p));
  out.start_ = bounded(t.map(start_));
  return out;
}

std::vector<Contour> Path::flatten(double tolerance, double turn) const {
  std::vector<Contour> out;
  const auto follow = [&](int n, double all, auto on) {
    constexpr double kNear = 1e-3;
    if (turn > 0) n = std::max(n, static_cast<int>(std::min(std::ceil(all / turn), 500.0)));
    if (turn > 0) add(out.back(), on(kNear / n), true);
    for (int i = 1; i < n; ++i) add(out.back(), on(static_cast<double>(i) / n), true);
    if (turn > 0) add(out.back(), on(1 - kNear / n), true);
  };
  size_t at = 0;
  Point now;
  for (const Verb v : verbs_) {
    switch (v) {
      case Verb::Move:
        out.emplace_back();
        now = points_[at++];
        add(out.back(), now, false);
        break;
      case Verb::Line:
        now = points_[at++];
        add(out.back(), now, false);
        break;
      case Verb::Quad: {
        const Point b = points_[at], c = points_[at + 1];
        const int n = steps(length(now - b * 2 + c) / 4, tolerance);
        follow(n, turn > 0 ? turnOf({now, b, c}) : 0, [&](double t) { return onQuad(now, b, c, t); });
        add(out.back(), now = c, false);
        at += 2;
        break;
      }
      case Verb::Cubic: {
        const Point b = points_[at], c = points_[at + 1], d = points_[at + 2];
        const int n = steps(0.75 * std::max(length(now - b * 2 + c), length(b - c * 2 + d)), tolerance);
        follow(n, turn > 0 ? turnOf({now, b, c, d}) : 0, [&](double t) { return onCubic(now, b, c, d, t); });
        add(out.back(), now = d, false);
        at += 3;
        break;
      }
      case Verb::Close: {
        Contour& c = out.back();
        c.isClosed = true;
        now = c.points[0];
        while (c.points.size() > 1 && c.points.back() == now) {
          c.points.pop_back();
          c.isSmooth.pop_back();
        }
        break;
      }
    }
  }
  return out;
}

std::optional<Rect> Path::bounds() const {
  // Curves are followed closely enough for what can be seen of them.
  double size = 0;
  for (const Point& p : points_) size = std::max({size, std::abs(p.x - points_[0].x), std::abs(p.y - points_[0].y)});
  return boundsOf(flatten(std::max(size * 1e-5, 1e-6)));
}

std::optional<Rect> boundsOf(const std::vector<Contour>& contours) {
  double l = INFINITY, t = INFINITY, r = -INFINITY, b = -INFINITY;
  for (const Contour& c : contours) {
    for (const Point& p : c.points) {
      l = std::min(l, p.x);
      r = std::max(r, p.x);
      t = std::min(t, p.y);
      b = std::max(b, p.y);
    }
  }
  if (!(l <= r)) return std::nullopt;
  return Rect{static_cast<float>(l), static_cast<float>(t), static_cast<float>(r - l), static_cast<float>(b - t)};
}

std::vector<Contour> transformed(std::vector<Contour> contours, const Affine& t) {
  for (Contour& c : contours) {
    for (Point& p : c.points) p = bounded(t.map(p));
  }
  return contours;
}

bool contains(const std::vector<Contour>& contours, FillRule rule, Point p) {
  int winding = 0;
  for (const Contour& c : contours) {
    const size_t n = c.points.size();
    for (size_t i = 0; i < n; ++i) {
      const Point a = c.points[i], b = c.points[(i + 1) % n];
      const double side = cross(b - a, p - a);
      const bool isWithin = p.x >= std::min(a.x, b.x) && p.x <= std::max(a.x, b.x) && p.y >= std::min(a.y, b.y) && p.y <= std::max(a.y, b.y);
      if (isWithin && std::abs(side) <= 1e-9 * std::max(1.0, length(b - a))) return true;
      if ((a.y <= p.y) == (b.y <= p.y)) continue;
      if ((side > 0) == (b.y > a.y)) winding += b.y > a.y ? 1 : -1;
    }
  }
  return rule == FillRule::EvenOdd ? winding % 2 != 0 : winding != 0;
}

// ---- Lines ----

namespace {

class Stroker {
 public:
  Stroker(const StrokeStyle& style, double tolerance, std::vector<Contour>& out)
      : s_(style), half_(style.width / 2), step_(stepOf(half_, tolerance)), out_(out) {}

  void add(const Contour& c) {
    const size_t n = c.points.size();
    if (n < 2) {
      if (n == 1 && s_.showsDots) addDot(c.points[0]);
      return;
    }
    // One side there, the other one back.
    Contour first;
    first.isClosed = true;
    if (c.isClosed && n > 2) {
      Contour second = first;
      for (size_t i = 0; i < n; ++i) corner(first, c.points[(i + n - 1) % n], c.points[i], c.points[(i + 1) % n], c.isSmooth[i]);
      for (size_t i = n; i-- > 0;) corner(second, c.points[(i + 1) % n], c.points[i], c.points[(i + n - 1) % n], c.isSmooth[i]);
      out_.push_back(std::move(first));
      out_.push_back(std::move(second));
      return;
    }
    if (c.isClosed) {  // there and back
      corner(first, c.points[1], c.points[0], c.points[1], false);
      corner(first, c.points[0], c.points[1], c.points[0], false);
      out_.push_back(std::move(first));
      return;
    }
    cap(first, c.points[1], c.points[0]);
    for (size_t i = 1; i + 1 < n; ++i) corner(first, c.points[i - 1], c.points[i], c.points[i + 1], c.isSmooth[i]);
    cap(first, c.points[n - 2], c.points[n - 1]);
    for (size_t i = n - 1; i-- > 1;) corner(first, c.points[i + 1], c.points[i], c.points[i - 1], c.isSmooth[i]);
    out_.push_back(std::move(first));
  }

 private:
  static void put(Contour& to, Point p) { gfx::add(to, p, false); }

  // Around `middle`, from one offset to another, to the left or the right.
  void round(Contour& to, Point middle, Point from, double angle) {
    const int n = static_cast<int>(std::ceil(std::abs(angle) / step_));
    for (int i = 1; i < n; ++i) put(to, middle + Affine::rotation(angle * i / n).map(from));
  }

  // The end of a line that comes from `from`, and what leads to its other side.
  void cap(Contour& to, Point from, Point end) {
    const Point along = (end - from) * (half_ / length(end - from)), side = turned(along) * -1;
    put(to, end + side + (s_.cap == StrokeStyle::Cap::Square ? along : Point()));
    if (s_.cap == StrokeStyle::Cap::Round) round(to, end, side, kPi);
    put(to, end - side + (s_.cap == StrokeStyle::Cap::Square ? along : Point()));
  }

  void corner(Contour& to, Point before, Point at, Point after, bool isSmooth) {
    const Point in = at - before, out = after - at;
    const double lengthIn = length(in), lengthOut = length(out);
    const Point a = turned(in) * (-half_ / lengthIn), b = turned(out) * (-half_ / lengthOut);
    const double turn = cross(a, b), same = dot(a, b), square = half_ * half_;
    if (turn < 0) {
      // The inside of the corner. The lines meet where they cross, if they are long enough.
      const double reach = -turn / (square + same) * half_;
      if (square + same > 1e-9 * square && reach < std::min(lengthIn, lengthOut)) {
        return put(to, at + (a + b) * (square / (square + same)));
      }
      put(to, at + a);
      put(to, at);
      return put(to, at + b);
    }
    put(to, at + a);
    const double angle = std::atan2(turn, same);
    if (isSmooth || s_.join == StrokeStyle::Join::Round) {
      round(to, at, a, turn == 0 && same < 0 ? kPi : angle);
    } else if (s_.join == StrokeStyle::Join::Miter && square + same > 1e-9 * square) {
      // The length of the miter, in line widths, is 1 / cos(angle / 2).
      if (std::sqrt(2 * square / (square + same)) <= s_.miterLimit) put(to, at + (a + b) * (square / (square + same)));
    }
    put(to, at + b);
  }

  void addDot(Point p) {
    if (s_.cap == StrokeStyle::Cap::Butt) return;
    Contour c;
    c.isClosed = true;
    if (s_.cap == StrokeStyle::Cap::Round) {
      const Point from{half_, 0};
      put(c, p + from);
      round(c, p, from, 2 * kPi);
    } else {
      for (const Point corner : {Point{-half_, -half_}, Point{half_, -half_}, Point{half_, half_}, Point{-half_, half_}}) put(c, p + corner);
    }
    out_.push_back(std::move(c));
  }

  const StrokeStyle& s_;
  double half_, step_;
  std::vector<Contour>& out_;
};

// Cuts a line into its dashes.
std::vector<Contour> dashed(const Contour& c, const StrokeStyle& style, size_t& budget) {
  std::vector<double> dashes = style.dashes;
  if (dashes.size() % 2 != 0) dashes.insert(dashes.end(), style.dashes.begin(), style.dashes.end());
  double total = 0;
  for (const double d : dashes) total += d;
  if (!(total > 0) || !std::isfinite(total) || c.points.size() < 2) return {c};

  size_t which = 0;
  double at = std::fmod(style.dashOffset, total);
  if (at < 0) at += total;
  while (at >= dashes[which]) {
    at -= dashes[which];
    which = (which + 1) % dashes.size();
    if (at == 0 && dashes[which] > 0) break;
  }
  double left = dashes[which] - at;
  const bool startsOn = which % 2 == 0;

  std::vector<Contour> out;
  Contour now;
  if (startsOn) add(now, c.points[0], false);
  const size_t n = c.points.size(), lines = c.isClosed ? n : n - 1;
  for (size_t i = 0; i < lines; ++i) {
    const Point a = c.points[i], b = c.points[(i + 1) % n];
    const double size = length(b - a);
    double done = 0;
    while (size - done > left) {
      if (budget == 0) return {c};
      --budget;
      done += left;
      const Point p = a + (b - a) * (done / size);
      if (which % 2 == 0) {
        if (now.points.empty() || !(now.points.back() == p)) add(now, p, false);
        out.push_back(std::exchange(now, {}));
      } else {
        add(now, p, false);
      }
      which = (which + 1) % dashes.size();
      left = dashes[which];
    }
    left -= size - done;
    if (which % 2 == 0) add(now, b, c.isSmooth[(i + 1) % n]);
  }
  if (!now.points.empty()) {
    if (c.isClosed && startsOn && !out.empty()) {
      // Goes on where the first one starts.
      Contour& first = out[0];
      for (size_t i = 0; i < first.points.size(); ++i) add(now, first.points[i], i == 0 ? c.isSmooth[0] : bool{first.isSmooth[i]});
      first = std::move(now);
    } else {
      out.push_back(std::move(now));
    }
  }
  return out;
}

}  // namespace

std::vector<Contour> stroke(const Path& path, const StrokeStyle& style, double tolerance) {
  std::vector<Contour> out;
  if (!(style.width > 0) || !std::isfinite(style.width)) return out;
  Stroker stroker(style, tolerance, out);
  size_t budget = kMaxDashes;
  // Each part of a curve is a rectangle, whose corners must not get far out of place.
  const double turn = std::min(stepOf(style.width / 2, tolerance), 20 * tolerance / style.width);
  for (const Contour& c : path.flatten(tolerance, turn)) {
    if (style.dashes.empty()) {
      stroker.add(c);
    } else {
      for (const Contour& dash : dashed(c, style, budget)) stroker.add(dash);
    }
  }
  return out;
}

// ---- Distances ----

PathMeasure::PathMeasure(const Path& path) {
  if (!path.empty()) first_ = path.points()[0];
  const auto box = path.bounds();
  const double size = box ? std::max(box->w, box->h) : 0;
  for (const Contour& c : path.flatten(std::clamp(size * 1e-5, 1e-6, 0.01))) {
    const size_t n = c.points.size();
    for (size_t i = 0; i + (c.isClosed ? 0 : 1) < n && n > 1; ++i) {
      const Point a = c.points[i], b = c.points[(i + 1) % n];
      const double l = gfx::length(b - a);
      lines_.push_back({a, b, length_, l});
      length_ += l;
    }
  }
}

PathMeasure::Place PathMeasure::at(double distance) const {
  if (lines_.empty()) return {first_, 0};
  distance = std::isnan(distance) ? 0 : std::clamp(distance, 0.0, length_);
  auto it = std::upper_bound(lines_.begin(), lines_.end(), distance, [](double d, const Line& l) { return d < l.start; });
  if (it != lines_.begin()) --it;
  const Point way = it->to - it->from;
  const double part = it->length > 0 ? std::min(1.0, (distance - it->start) / it->length) : 0;
  return {it->from + way * part, std::atan2(way.y, way.x)};
}

}  // namespace twb::gfx
