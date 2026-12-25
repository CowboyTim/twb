// The functions that make paths, for <canvas> and Path2D.

#include <algorithm>
#include <cmath>
#include <numbers>

#include "bindings/canvas.h"
#include "bindings/glue.h"
#include "gfx/path_data.h"

namespace twb::bindings {

using namespace js;
using gfx::Affine;
using gfx::Point;

namespace {

constexpr double kTurn = 2 * std::numbers::pi;

bool areFinite(std::initializer_list<double> values) {
  return std::all_of(values.begin(), values.end(), [](double v) { return std::isfinite(v); });
}
void ensureStart(PathHolder& p, Point at) {
  if (p.path.empty()) p.path.moveTo(p.pathTransform().map(at));
}

// How far an arc goes from one angle to the other.
double sweepOf(double start, double end, bool isCounterclockwise) {
  const double way = isCounterclockwise ? start - end : end - start;
  if (way >= kTurn) return isCounterclockwise ? -kTurn : kTurn;
  double part = std::fmod(way, kTurn);
  if (part < 0) part += kTurn;
  if (part == 0 && start != end) part = kTurn;
  return isCounterclockwise ? -part : part;
}

}  // namespace

void CanvasPath_closePath(Context&, PathHolder& self) { self.path.close(); }
void CanvasPath_moveTo(Context&, PathHolder& self, double x, double y) {
  if (areFinite({x, y})) self.path.moveTo(self.pathTransform().map({x, y}));
}
void CanvasPath_lineTo(Context&, PathHolder& self, double x, double y) {
  if (areFinite({x, y})) self.path.lineTo(self.pathTransform().map({x, y}));
}
void CanvasPath_quadraticCurveTo(Context&, PathHolder& self, double cx, double cy, double x, double y) {
  if (!areFinite({cx, cy, x, y})) return;
  ensureStart(self, {cx, cy});
  const Affine t = self.pathTransform();
  self.path.quadTo(t.map({cx, cy}), t.map({x, y}));
}
void CanvasPath_bezierCurveTo(Context&, PathHolder& self, double ax, double ay, double bx, double by, double x, double y) {
  if (!areFinite({ax, ay, bx, by, x, y})) return;
  ensureStart(self, {ax, ay});
  const Affine t = self.pathTransform();
  self.path.cubicTo(t.map({ax, ay}), t.map({bx, by}), t.map({x, y}));
}
void CanvasPath_arcTo(Context& c, PathHolder& self, double x1, double y1, double x2, double y2, double radius) {
  if (!areFinite({x1, y1, x2, y2, radius})) return;
  ensureStart(self, {x1, y1});
  if (radius < 0) return domError(c, "IndexSizeError", "the radius is negative");
  const auto back = self.pathTransform().inverse();
  if (!back) return;
  gfx::Path part;
  part.moveTo(back->map(*self.path.current()));
  part.arcTo({x1, y1}, {x2, y2}, radius);
  self.path.append(part, self.pathTransform(), true);
}
void CanvasPath_rect(Context&, PathHolder& self, double x, double y, double w, double h) {
  if (!areFinite({x, y, w, h})) return;
  gfx::Path part;
  part.addRect(x, y, w, h);
  self.path.append(part, self.pathTransform());
}

void CanvasPath_roundRect(Context& c, PathHolder& self, double x, double y, double w, double h, Value radii) {
  VM& vm = c.vm();
  struct Radius {
    double x = 0, y = 0;
  };
  std::vector<Radius> all;
  bool isGood = areFinite({x, y, w, h});
  const auto read = [&](Value v) {
    Radius r;
    if (v.isObject()) {
      for (const bool isX : {true, false}) {
        const Value one = member(vm, v, isX ? "x" : "y");
        if (vm.hasException()) return false;
        if (!one.isUndefined()) (isX ? r.x : r.y) = toDouble(vm, one);
        if (vm.hasException()) return false;
      }
    } else {
      r.x = r.y = toDouble(vm, v);
      if (vm.hasException()) return false;
    }
    all.push_back(r);
    return true;
  };
  bool isList = false;
  if (radii.isObject()) {
    const Value iterator = radii.asObject()->get(vm, vm.symbols.iterator, radii);
    if (vm.hasException()) return;
    isList = !iterator.isNullish();
  }
  if (radii.isUndefined()) {
    all.push_back({});
  } else if (isList) {
    iterate(vm, radii, read);
  } else {
    read(radii);
  }
  if (vm.hasException()) return;
  if (all.empty() || all.size() > 4) return vm.throwRangeError("there must be one to four radii"), void();
  for (const Radius& r : all) {
    if (!areFinite({r.x, r.y})) {
      isGood = false;
    } else if (r.x < 0 || r.y < 0) {
      return vm.throwRangeError("a radius is negative"), void();
    }
  }
  if (!isGood) return;
  // Top left, top right, bottom right, bottom left, as in border-radius.
  Radius r[4];
  const size_t n = all.size();
  r[0] = all[0];
  r[1] = n > 1 ? all[1] : all[0];
  r[2] = n > 2 ? all[2] : all[0];
  r[3] = n > 3 ? all[3] : n > 1 ? all[1] : all[0];
  // Corners stay where they are if the rectangle goes the other way.
  const double aw = std::abs(w), ah = std::abs(h);
  double by = 1;
  const auto fit = [&](double size, double sum) {
    if (sum > size) by = std::min(by, size / sum);
  };
  fit(aw, r[0].x + r[1].x);
  fit(ah, r[1].y + r[2].y);
  fit(aw, r[2].x + r[3].x);
  fit(ah, r[3].y + r[0].y);
  gfx::Corners corners;
  for (int i = 0; i < 4; ++i) {
    corners.x[i] = static_cast<float>(r[i].x * by);
    corners.y[i] = static_cast<float>(r[i].y * by);
  }
  gfx::Path part;
  part.addRoundedRect(0, 0, aw, ah, corners);
  const Affine placed = Affine::translation(x, y) * Affine::scaling(w < 0 ? -1 : 1, h < 0 ? -1 : 1);
  self.path.append(part, self.pathTransform() * placed);
  self.path.moveTo(self.pathTransform().map({x, y}));
}

void CanvasPath_ellipse(Context& c, PathHolder& self, double x, double y, double rx, double ry, double rotation, double start, double end,
                        bool isCounterclockwise) {
  if (!areFinite({x, y, rx, ry, rotation, start, end})) return;
  if (rx < 0 || ry < 0) return domError(c, "IndexSizeError", "a radius is negative");
  gfx::Path part;
  part.arc(x, y, rx, ry, rotation, start, sweepOf(start, end, isCounterclockwise));
  self.path.append(part, self.pathTransform(), true);
}
void CanvasPath_arc(Context& c, PathHolder& self, double x, double y, double radius, double start, double end, bool isCounterclockwise) {
  CanvasPath_ellipse(c, self, x, y, radius, radius, 0, start, end, isCounterclockwise);
}

// ---- Path2D ----

Path2D* Path2D_new(Context& c, Value path) {
  VM& vm = c.vm();
  auto* p = c.make<Path2D>(Id::Path2D);
  if (path.isUndefined()) return p;
  if (const auto* other = objectOf<Path2D>(c, path, Id::Path2D)) {
    p->path = other->path;
    return p;
  }
  const std::string text = toText(vm, path);
  if (vm.hasException()) return nullptr;
  p->path = gfx::parsePathData(text);
  return p;
}
void Path2D_addPath(Context& c, Path2D& self, Path2D* path, Value transform) {
  const auto m = flatMatrixFrom(c, transform);
  if (!m) return;
  const Affine t{m->m[0], m->m[1], m->m[4], m->m[5], m->m[12], m->m[13]};
  if (t.isFinite()) self.path.append(path->path, t);
}

}  // namespace twb::bindings
