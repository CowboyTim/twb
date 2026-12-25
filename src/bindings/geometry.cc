// DOMPoint, DOMRect, DOMQuad and DOMMatrix.
// https://drafts.fxtf.org/geometry/

#include <algorithm>
#include <cmath>
#include <cstring>
#include <numbers>

#include "base/strings.h"
#include "bindings/glue.h"
#include "css/matrix.h"
#include "css/terms.h"
#include "js/numbers.h"

namespace twb::bindings {

using namespace js;
using css::Matrix;

namespace {

// As Math.min() has them: NaN if any of them is.
double least(std::initializer_list<double> values) {
  double out = INFINITY;
  for (const double v : values) out = std::isnan(out) || std::isnan(v) ? NAN : std::min(out, v);
  return out;
}
double greatest(std::initializer_list<double> values) {
  double out = -INFINITY;
  for (const double v : values) out = std::isnan(out) || std::isnan(v) ? NAN : std::max(out, v);
  return out;
}

bool isDictionary(VM& vm, Value v) {
  if (v.isObject() || v.isNullish()) return true;
  vm.throwTypeError("this is not an object");
  return false;
}
bool readNumber(VM& vm, Value from, const char* name, double& out) {
  const Value v = member(vm, from, name);
  if (vm.hasException()) return false;
  if (!v.isUndefined()) out = toDouble(vm, v);
  return !vm.hasException();
}

DOMPoint* makePoint(Context& c, Id id, Value init) {
  VM& vm = c.vm();
  double x = 0, y = 0, z = 0, w = 1;
  if (!isDictionary(vm, init) || !readNumber(vm, init, "w", w) || !readNumber(vm, init, "x", x) || !readNumber(vm, init, "y", y) ||
      !readNumber(vm, init, "z", z)) {
    return nullptr;
  }
  return c.make<DOMPoint>(id, x, y, z, w);
}
DOMRect* makeRectFrom(Context& c, Id id, Value init) {
  VM& vm = c.vm();
  double x = 0, y = 0, w = 0, h = 0;
  if (!isDictionary(vm, init) || !readNumber(vm, init, "height", h) || !readNumber(vm, init, "width", w) || !readNumber(vm, init, "x", x) ||
      !readNumber(vm, init, "y", y)) {
    return nullptr;
  }
  return c.make<DOMRect>(id, x, y, w, h);
}

DOMPoint* mapped(Context& c, const Matrix& matrix, const DOMPoint& p) {
  const auto& m = matrix.m;
  const auto row = [&](size_t i) { return m[i] * p.x + m[4 + i] * p.y + m[8 + i] * p.z + m[12 + i] * p.w; };
  return c.make<DOMPoint>(Id::DOMPoint, row(0), row(1), row(2), row(3));
}

void setNumber(Context& c, Part& p, double& to, double value) {
  if (!p.mayChange(c)) return;
  to = value;
  p.changed();
}

// ---- Matrices ----

bool isRelative(const css::Term& t) {
  if (t.is(css::Term::Kind::Length) || t.is(css::Term::Kind::Number)) {
    if (t.calc || t.percent != 0 || t.unit == css::Unit::Percent) return true;
    if (t.is(css::Term::Kind::Length) && t.unit != css::Unit::Px && t.unit != css::Unit::Number) return true;
  }
  return std::any_of(t.parts.begin(), t.parts.end(), isRelative);
}

std::optional<MatrixInit> matrixFromText(Context& c, const std::string& text) {
  const auto fail = [&] {
    domError(c, "SyntaxError", "this is no list of transforms");
    return std::nullopt;
  };
  const css::TokenList tokens = css::tokenize(text);
  css::Reader r(tokens.tokens);
  if (text.empty()) return MatrixInit();
  css::ParseContext context;
  css::Terms terms;
  if (!css::parseLayer(css::Prop::Transform, r, context, terms) || !r.done()) return fail();
  if (std::any_of(terms.begin(), terms.end(), isRelative)) return fail();
  if (terms.size() == 1 && terms[0].isWord("none")) return MatrixInit();
  MatrixInit out;
  static constexpr std::string_view kDeep[] = {"matrix3d", "translate3d", "translateZ", "scale3d", "scaleZ", "rotate3d", "rotateX", "rotateY", "rotateZ", "perspective"};
  for (const css::Term& t : terms) {
    const bool isDeep = std::any_of(std::begin(kDeep), std::end(kDeep), [&](std::string_view name) { return equalsIgnoreAsciiCase(t.text, name); });
    if (isDeep) out.is2D = false;
  }
  out.matrix = css::matrixOf(css::computeTerms(css::Prop::Transform, terms, {}), 0, 0);
  return out;
}

std::optional<MatrixInit> matrixFromNumbers(Context& c, const std::vector<double>& n) {
  if (n.size() == 6) return MatrixInit{Matrix::flat(n[0], n[1], n[2], n[3], n[4], n[5]), true};
  if (n.size() != 16) return typeError(c, "a matrix has 6 or 16 numbers"), std::nullopt;
  MatrixInit out{{}, false};
  std::copy(n.begin(), n.end(), out.matrix.m.begin());
  return out;
}

std::optional<MatrixInit> matrixFromInit(Context& c, Value init) {
  VM& vm = c.vm();
  if (init.isUndefined()) return MatrixInit();
  if (const auto* m = objectOf<DOMMatrix>(c, init, Id::DOMMatrixReadOnly)) return MatrixInit{m->matrix, m->is2D};
  if (init.isObject()) {
    const Value iterator = init.asObject()->get(vm, vm.symbols.iterator, init);
    if (vm.hasException()) return std::nullopt;
    if (!iterator.isNullish()) {
      std::vector<double> numbers;
      const bool isGood = iterate(vm, init, [&](Value v) {
        numbers.push_back(toDouble(vm, v));
        return !vm.hasException() && numbers.size() <= 16;
      });
      if (vm.hasException() || (!isGood && numbers.size() <= 16)) return std::nullopt;
      return matrixFromNumbers(c, numbers);
    }
  }
  const std::string s = toText(vm, init);
  if (vm.hasException()) return std::nullopt;
  if (!c.runsScripts()) return typeError(c, "there are no styles here"), std::nullopt;
  return matrixFromText(c, s);
}

DOMMatrix* made(Context& c, Id id, const std::optional<MatrixInit>& init) {
  return init ? c.make<DOMMatrix>(id, init->matrix, init->is2D) : nullptr;
}

DOMMatrix* fromArray(Context& c, Id id, Value array, ElementType type) {
  const auto* t = array.isObject() ? as<TypedArray>(array.asObject()) : nullptr;
  if (!t || t->type != type) return typeError(c, "this is not the right kind of array"), nullptr;
  std::vector<double> numbers;
  for (size_t i = 0; i < std::min<size_t>(t->length(), 17); ++i) numbers.push_back(t->read(c.vm(), i).asNumber());
  return made(c, id, matrixFromNumbers(c, numbers));
}

DOMMatrix* copied(Context& c, DOMMatrix& m) { return m.read(c), c.make<DOMMatrix>(Id::DOMMatrix, m.matrix, m.is2D); }

Matrix scaling(double x, double y, double z) { return Matrix::scaling(x, y, z); }

constexpr double kDegrees = 180 / std::numbers::pi;

}  // namespace

std::optional<MatrixInit> matrixFrom(Context& c, Value v) {
  VM& vm = c.vm();
  if (!isDictionary(vm, v)) return std::nullopt;
  // In the order of WebIDL: those of the flat matrix first.
  static constexpr std::pair<const char*, size_t> kFlat[] = {{"a", 0}, {"b", 1}, {"c", 4}, {"d", 5}, {"e", 12}, {"f", 13}};
  static constexpr const char* kNames[] = {"m11", "m12", "m13", "m14", "m21", "m22", "m23", "m24", "m31", "m32", "m33", "m34", "m41", "m42", "m43", "m44"};
  MatrixInit out;
  std::optional<double> shorts[16], longs[16];
  const auto read = [&](const char* name, std::optional<double>& to) {
    const Value one = member(vm, v, name);
    if (vm.hasException()) return false;
    if (!one.isUndefined()) to = toDouble(vm, one);
    return !vm.hasException();
  };
  for (const auto& [name, i] : kFlat) {
    if (!read(name, shorts[i])) return std::nullopt;
  }
  std::optional<bool> isFlat;
  const Value is2D = member(vm, v, "is2D");
  if (vm.hasException()) return std::nullopt;
  if (!is2D.isUndefined()) isFlat = js::toBoolean(is2D);
  for (size_t i = 0; i < 16; ++i) {
    if (!read(kNames[i], longs[i])) return std::nullopt;
  }
  bool isDeep = false;
  for (size_t i = 0; i < 16; ++i) {
    const auto isSame = [](double a, double b) { return a == b || (std::isnan(a) && std::isnan(b)); };
    if (shorts[i] && longs[i] && !isSame(*shorts[i], *longs[i])) return typeError(c, "two members for the same number are different"), std::nullopt;
    const double other = i % 5 == 0 ? 1 : 0;
    const double value = longs[i] ? *longs[i] : shorts[i].value_or(other);
    out.matrix.m[i] = value;
    const bool isOfFlat = std::any_of(std::begin(kFlat), std::end(kFlat), [&](const auto& f) { return f.second == i; });
    if (!isOfFlat && value != other) isDeep = true;
  }
  if (isFlat.value_or(false) && isDeep) return typeError(c, "a 2D matrix has nothing to do with depth"), std::nullopt;
  out.is2D = isFlat.value_or(!isDeep);
  return out;
}

std::optional<Matrix> flatMatrixFrom(Context& c, Value v) {
  VM& vm = c.vm();
  if (!isDictionary(vm, v)) return std::nullopt;
  static constexpr std::tuple<const char*, const char*, size_t> kNames[] = {{"a", "m11", 0}, {"b", "m12", 1}, {"c", "m21", 4}, {"d", "m22", 5}, {"e", "m41", 12}, {"f", "m42", 13}};
  Matrix out;
  for (const auto& [shortName, longName, i] : kNames) {
    double one = NAN, two = NAN;
    const Value a = member(vm, v, shortName);
    if (vm.hasException()) return std::nullopt;
    if (!a.isUndefined()) one = toDouble(vm, a);
    if (vm.hasException()) return std::nullopt;
    const Value b = member(vm, v, longName);
    if (vm.hasException()) return std::nullopt;
    if (!b.isUndefined()) two = toDouble(vm, b);
    if (vm.hasException()) return std::nullopt;
    if (!a.isUndefined() && !b.isUndefined() && !(one == two || (std::isnan(one) && std::isnan(two)))) {
      return typeError(c, "two members for the same number are different"), std::nullopt;
    }
    if (!a.isUndefined() || !b.isUndefined()) out.m[i] = b.isUndefined() ? one : two;
  }
  return out;
}

// ---- DOMPoint ----

DOMPoint* DOMPointReadOnly_new(Context& c, double x, double y, double z, double w) { return c.make<DOMPoint>(Id::DOMPointReadOnly, x, y, z, w); }
DOMPoint* DOMPoint_new(Context& c, double x, double y, double z, double w) { return c.make<DOMPoint>(Id::DOMPoint, x, y, z, w); }
DOMPoint* DOMPointReadOnly_fromPoint(Context& c, Value other) { return makePoint(c, Id::DOMPointReadOnly, other); }
DOMPoint* DOMPoint_fromPoint(Context& c, Value other) { return makePoint(c, Id::DOMPoint, other); }
double DOMPointReadOnly_x(Context& c, DOMPoint& self) { return self.read(c), self.x; }
double DOMPointReadOnly_y(Context& c, DOMPoint& self) { return self.read(c), self.y; }
double DOMPointReadOnly_z(Context& c, DOMPoint& self) { return self.read(c), self.z; }
double DOMPointReadOnly_w(Context& c, DOMPoint& self) { return self.read(c), self.w; }
void DOMPoint_set_x(Context& c, DOMPoint& self, double value) { setNumber(c, self, self.x, value); }
void DOMPoint_set_y(Context& c, DOMPoint& self, double value) { setNumber(c, self, self.y, value); }
void DOMPoint_set_z(Context& c, DOMPoint& self, double value) { setNumber(c, self, self.z, value); }
void DOMPoint_set_w(Context& c, DOMPoint& self, double value) { setNumber(c, self, self.w, value); }
DOMPoint* DOMPointReadOnly_matrixTransform(Context& c, DOMPoint& self, Value matrix) {
  const auto m = matrixFrom(c, matrix);
  self.read(c);
  return m ? mapped(c, m->matrix, self) : nullptr;
}
Value DOMPointReadOnly_toJSON(Context& c, DOMPoint& self) {
  self.read(c);
  Object* o = c.vm().object();
  put(c, o, "x", Value::number(self.x));
  put(c, o, "y", Value::number(self.y));
  put(c, o, "z", Value::number(self.z));
  put(c, o, "w", Value::number(self.w));
  return o;
}

// ---- DOMRect ----

DOMRect* makeRect(Context& c, const gfx::Rect& r) {
  return c.make<DOMRect>(Id::DOMRect, static_cast<double>(r.x), static_cast<double>(r.y), static_cast<double>(r.w), static_cast<double>(r.h));
}
DOMRect* DOMRectReadOnly_new(Context& c, double x, double y, double width, double height) { return c.make<DOMRect>(Id::DOMRectReadOnly, x, y, width, height); }
DOMRect* DOMRect_new(Context& c, double x, double y, double width, double height) { return c.make<DOMRect>(Id::DOMRect, x, y, width, height); }
DOMRect* DOMRectReadOnly_fromRect(Context& c, Value other) { return makeRectFrom(c, Id::DOMRectReadOnly, other); }
DOMRect* DOMRect_fromRect(Context& c, Value other) { return makeRectFrom(c, Id::DOMRect, other); }
double DOMRectReadOnly_x(Context& c, DOMRect& self) { return self.read(c), self.x; }
double DOMRectReadOnly_y(Context& c, DOMRect& self) { return self.read(c), self.y; }
double DOMRectReadOnly_width(Context& c, DOMRect& self) { return self.read(c), self.width; }
double DOMRectReadOnly_height(Context& c, DOMRect& self) { return self.read(c), self.height; }
void DOMRect_set_x(Context& c, DOMRect& self, double value) { setNumber(c, self, self.x, value); }
void DOMRect_set_y(Context& c, DOMRect& self, double value) { setNumber(c, self, self.y, value); }
void DOMRect_set_width(Context& c, DOMRect& self, double value) { setNumber(c, self, self.width, value); }
void DOMRect_set_height(Context& c, DOMRect& self, double value) { setNumber(c, self, self.height, value); }
double DOMRectReadOnly_top(Context& c, DOMRect& self) { return self.read(c), least({self.y, self.y + self.height}); }
double DOMRectReadOnly_right(Context& c, DOMRect& self) { return self.read(c), greatest({self.x, self.x + self.width}); }
double DOMRectReadOnly_bottom(Context& c, DOMRect& self) { return self.read(c), greatest({self.y, self.y + self.height}); }
double DOMRectReadOnly_left(Context& c, DOMRect& self) { return self.read(c), least({self.x, self.x + self.width}); }
Value DOMRectReadOnly_toJSON(Context& c, DOMRect& self) {
  self.read(c);
  Object* o = c.vm().object();
  put(c, o, "x", Value::number(self.x));
  put(c, o, "y", Value::number(self.y));
  put(c, o, "width", Value::number(self.width));
  put(c, o, "height", Value::number(self.height));
  put(c, o, "top", Value::number(DOMRectReadOnly_top(c, self)));
  put(c, o, "right", Value::number(DOMRectReadOnly_right(c, self)));
  put(c, o, "bottom", Value::number(DOMRectReadOnly_bottom(c, self)));
  put(c, o, "left", Value::number(DOMRectReadOnly_left(c, self)));
  return o;
}

uint32_t DOMRectList_length(Context&, RectList& self) { return static_cast<uint32_t>(self.rects.size()); }
DOMRect* DOMRectList_item(Context&, RectList& self, uint32_t index) { return index < self.rects.size() ? self.rects[index] : nullptr; }

// ---- DOMQuad ----

DOMQuad* DOMQuad_new(Context& c, Value p1, Value p2, Value p3, Value p4) {
  DOMQuad* q = c.make<DOMQuad>(Id::DOMQuad);
  const Value from[] = {p1, p2, p3, p4};
  for (size_t i = 0; i < 4; ++i) {
    if (!(q->points[i] = makePoint(c, Id::DOMPoint, from[i]))) return nullptr;
  }
  return q;
}
DOMQuad* DOMQuad_fromRect(Context& c, Value other) {
  const DOMRect* r = makeRectFrom(c, Id::DOMRect, other);
  if (!r) return nullptr;
  const double l = r->x, t = r->y, right = r->x + r->width, bottom = r->y + r->height;
  DOMQuad* q = c.make<DOMQuad>(Id::DOMQuad);
  q->points[0] = c.make<DOMPoint>(Id::DOMPoint, l, t);
  q->points[1] = c.make<DOMPoint>(Id::DOMPoint, right, t);
  q->points[2] = c.make<DOMPoint>(Id::DOMPoint, right, bottom);
  q->points[3] = c.make<DOMPoint>(Id::DOMPoint, l, bottom);
  return q;
}
DOMQuad* DOMQuad_fromQuad(Context& c, Value other) {
  VM& vm = c.vm();
  if (!isDictionary(vm, other)) return nullptr;
  DOMQuad* q = c.make<DOMQuad>(Id::DOMQuad);
  static constexpr const char* kNames[] = {"p1", "p2", "p3", "p4"};
  for (size_t i = 0; i < 4; ++i) {
    const Value v = member(vm, other, kNames[i]);
    if (vm.hasException() || !(q->points[i] = makePoint(c, Id::DOMPoint, v))) return nullptr;
  }
  return q;
}
DOMPoint* DOMQuad_p1(Context&, DOMQuad& self) { return self.points[0]; }
DOMPoint* DOMQuad_p2(Context&, DOMQuad& self) { return self.points[1]; }
DOMPoint* DOMQuad_p3(Context&, DOMQuad& self) { return self.points[2]; }
DOMPoint* DOMQuad_p4(Context&, DOMQuad& self) { return self.points[3]; }
DOMRect* DOMQuad_getBounds(Context& c, DOMQuad& self) {
  const auto& p = self.points;
  const double l = least({p[0]->x, p[1]->x, p[2]->x, p[3]->x}), t = least({p[0]->y, p[1]->y, p[2]->y, p[3]->y});
  const double r = greatest({p[0]->x, p[1]->x, p[2]->x, p[3]->x}), b = greatest({p[0]->y, p[1]->y, p[2]->y, p[3]->y});
  return c.make<DOMRect>(Id::DOMRect, l, t, r - l, b - t);
}
Value DOMQuad_toJSON(Context& c, DOMQuad& self) {
  Object* o = c.vm().object();
  static constexpr const char* kNames[] = {"p1", "p2", "p3", "p4"};
  for (size_t i = 0; i < 4; ++i) put(c, o, kNames[i], self.points[i]);
  return o;
}

// ---- DOMMatrix ----

DOMMatrix* DOMMatrixReadOnly_new(Context& c, Value init) { return made(c, Id::DOMMatrixReadOnly, matrixFromInit(c, init)); }
DOMMatrix* DOMMatrix_new(Context& c, Value init) { return made(c, Id::DOMMatrix, matrixFromInit(c, init)); }
DOMMatrix* DOMMatrixReadOnly_fromMatrix(Context& c, Value other) { return made(c, Id::DOMMatrixReadOnly, matrixFrom(c, other)); }
DOMMatrix* DOMMatrix_fromMatrix(Context& c, Value other) { return made(c, Id::DOMMatrix, matrixFrom(c, other)); }
DOMMatrix* DOMMatrixReadOnly_fromFloat32Array(Context& c, Value a) { return fromArray(c, Id::DOMMatrixReadOnly, a, ElementType::Float32); }
DOMMatrix* DOMMatrixReadOnly_fromFloat64Array(Context& c, Value a) { return fromArray(c, Id::DOMMatrixReadOnly, a, ElementType::Float64); }
DOMMatrix* DOMMatrix_fromFloat32Array(Context& c, Value a) { return fromArray(c, Id::DOMMatrix, a, ElementType::Float32); }
DOMMatrix* DOMMatrix_fromFloat64Array(Context& c, Value a) { return fromArray(c, Id::DOMMatrix, a, ElementType::Float64); }

#define TWB_MATRIX_MEMBER(name, index, isDeep, other)                                             \
  double DOMMatrixReadOnly_##name(Context& context, DOMMatrix& self) { return self.read(context), self.matrix.m[index]; } \
  void DOMMatrix_set_##name(Context& context, DOMMatrix& self, double value) {                     \
    if (!self.mayChange(context)) return;                                                          \
    self.matrix.m[index] = value;                                                                  \
    if (isDeep && value != other) self.is2D = false;                                               \
    self.changed();                                                                                \
  }
TWB_MATRIX_MEMBER(a, 0, false, 0)
TWB_MATRIX_MEMBER(b, 1, false, 0)
TWB_MATRIX_MEMBER(c, 4, false, 0)
TWB_MATRIX_MEMBER(d, 5, false, 0)
TWB_MATRIX_MEMBER(e, 12, false, 0)
TWB_MATRIX_MEMBER(f, 13, false, 0)
TWB_MATRIX_MEMBER(m11, 0, false, 0)
TWB_MATRIX_MEMBER(m12, 1, false, 0)
TWB_MATRIX_MEMBER(m13, 2, true, 0)
TWB_MATRIX_MEMBER(m14, 3, true, 0)
TWB_MATRIX_MEMBER(m21, 4, false, 0)
TWB_MATRIX_MEMBER(m22, 5, false, 0)
TWB_MATRIX_MEMBER(m23, 6, true, 0)
TWB_MATRIX_MEMBER(m24, 7, true, 0)
TWB_MATRIX_MEMBER(m31, 8, true, 0)
TWB_MATRIX_MEMBER(m32, 9, true, 0)
TWB_MATRIX_MEMBER(m33, 10, true, 1)
TWB_MATRIX_MEMBER(m34, 11, true, 0)
TWB_MATRIX_MEMBER(m41, 12, false, 0)
TWB_MATRIX_MEMBER(m42, 13, false, 0)
TWB_MATRIX_MEMBER(m43, 14, true, 0)
TWB_MATRIX_MEMBER(m44, 15, true, 1)
#undef TWB_MATRIX_MEMBER

bool DOMMatrixReadOnly_is2D(Context&, DOMMatrix& self) { return self.is2D; }
bool DOMMatrixReadOnly_isIdentity(Context& c, DOMMatrix& self) { return self.read(c), self.matrix.isIdentity(); }

DOMMatrix* DOMMatrix_multiplySelf(Context& c, DOMMatrix& self, Value other) {
  if (!self.mayChange(c)) return nullptr;
  const auto m = matrixFrom(c, other);
  if (!m) return nullptr;
  self.matrix = self.matrix * m->matrix;
  self.is2D = self.is2D && m->is2D;
  return self.changed(), &self;
}
DOMMatrix* DOMMatrix_preMultiplySelf(Context& c, DOMMatrix& self, Value other) {
  if (!self.mayChange(c)) return nullptr;
  const auto m = matrixFrom(c, other);
  if (!m) return nullptr;
  self.matrix = m->matrix * self.matrix;
  self.is2D = self.is2D && m->is2D;
  return self.changed(), &self;
}
DOMMatrix* DOMMatrix_translateSelf(Context& c, DOMMatrix& self, double tx, double ty, double tz) {
  if (!self.mayChange(c)) return nullptr;
  self.matrix = self.matrix * Matrix::translation(tx, ty, tz);
  if (tz != 0) self.is2D = false;
  return self.changed(), &self;
}
DOMMatrix* DOMMatrix_scaleSelf(Context& c, DOMMatrix& self, double x, const std::optional<double>& y, double z, double ox, double oy, double oz) {
  if (!self.mayChange(c)) return nullptr;
  DOMMatrix_translateSelf(c, self, ox, oy, oz);
  self.matrix = self.matrix * scaling(x, y.value_or(x), z);
  DOMMatrix_translateSelf(c, self, -ox, -oy, -oz);
  if (z != 1 || oz != 0) self.is2D = false;
  return self.changed(), &self;
}
DOMMatrix* DOMMatrix_scale3dSelf(Context& c, DOMMatrix& self, double scale, double ox, double oy, double oz) {
  if (!self.mayChange(c)) return nullptr;
  DOMMatrix_scaleSelf(c, self, scale, scale, scale, ox, oy, oz);
  return self.changed(), &self;
}
DOMMatrix* DOMMatrix_rotateSelf(Context& c, DOMMatrix& self, double x, const std::optional<double>& y, const std::optional<double>& z) {
  if (!self.mayChange(c)) return nullptr;
  const bool isFlat = !y && !z;
  const double rx = isFlat ? 0 : x, ry = y.value_or(0), rz = isFlat ? x : z.value_or(0);
  if (rx != 0 || ry != 0) self.is2D = false;
  self.matrix = self.matrix * Matrix::rotation(0, 0, 1, rz);
  if (ry != 0) self.matrix = self.matrix * Matrix::rotation(0, 1, 0, ry);
  if (rx != 0) self.matrix = self.matrix * Matrix::rotation(1, 0, 0, rx);
  return self.changed(), &self;
}
DOMMatrix* DOMMatrix_rotateFromVectorSelf(Context& c, DOMMatrix& self, double x, double y) {
  if (!self.mayChange(c)) return nullptr;
  self.matrix = self.matrix * Matrix::rotation(0, 0, 1, x == 0 && y == 0 ? 0 : std::atan2(y, x) * kDegrees);
  return self.changed(), &self;
}
DOMMatrix* DOMMatrix_rotateAxisAngleSelf(Context& c, DOMMatrix& self, double x, double y, double z, double angle) {
  if (!self.mayChange(c)) return nullptr;
  if (x != 0 || y != 0) self.is2D = false;
  if (x != 0 || y != 0 || z != 0) self.matrix = self.matrix * Matrix::rotation(x, y, z, angle);
  return self.changed(), &self;
}
DOMMatrix* DOMMatrix_skewXSelf(Context& c, DOMMatrix& self, double sx) {
  if (!self.mayChange(c)) return nullptr;
  self.matrix = self.matrix * Matrix::skewing(sx, 0);
  return self.changed(), &self;
}
DOMMatrix* DOMMatrix_skewYSelf(Context& c, DOMMatrix& self, double sy) {
  if (!self.mayChange(c)) return nullptr;
  self.matrix = self.matrix * Matrix::skewing(0, sy);
  return self.changed(), &self;
}
DOMMatrix* DOMMatrix_invertSelf(Context& c, DOMMatrix& self) {
  if (!self.mayChange(c)) return nullptr;
  if (const auto back = self.matrix.inverse()) {
    self.matrix = *back;
  } else {
    self.matrix.m.fill(NAN);
    self.is2D = false;
  }
  return self.changed(), &self;
}
DOMMatrix* DOMMatrix_setMatrixValue(Context& c, DOMMatrix& self, const std::string& transformList) {
  if (!self.mayChange(c)) return nullptr;
  const auto m = matrixFromText(c, transformList);
  if (!m) return nullptr;
  self.matrix = m->matrix;
  self.is2D = m->is2D;
  return self.changed(), &self;
}

DOMMatrix* DOMMatrixReadOnly_translate(Context& c, DOMMatrix& self, double tx, double ty, double tz) {
  return DOMMatrix_translateSelf(c, *copied(c, self), tx, ty, tz);
}
DOMMatrix* DOMMatrixReadOnly_scale(Context& c, DOMMatrix& self, double x, const std::optional<double>& y, double z, double ox, double oy, double oz) {
  return DOMMatrix_scaleSelf(c, *copied(c, self), x, y, z, ox, oy, oz);
}
DOMMatrix* DOMMatrixReadOnly_scaleNonUniform(Context& c, DOMMatrix& self, double x, double y) {
  return DOMMatrix_scaleSelf(c, *copied(c, self), x, y, 1, 0, 0, 0);
}
DOMMatrix* DOMMatrixReadOnly_scale3d(Context& c, DOMMatrix& self, double scale, double ox, double oy, double oz) {
  return DOMMatrix_scale3dSelf(c, *copied(c, self), scale, ox, oy, oz);
}
DOMMatrix* DOMMatrixReadOnly_rotate(Context& c, DOMMatrix& self, double x, const std::optional<double>& y, const std::optional<double>& z) {
  return DOMMatrix_rotateSelf(c, *copied(c, self), x, y, z);
}
DOMMatrix* DOMMatrixReadOnly_rotateFromVector(Context& c, DOMMatrix& self, double x, double y) {
  return DOMMatrix_rotateFromVectorSelf(c, *copied(c, self), x, y);
}
DOMMatrix* DOMMatrixReadOnly_rotateAxisAngle(Context& c, DOMMatrix& self, double x, double y, double z, double angle) {
  return DOMMatrix_rotateAxisAngleSelf(c, *copied(c, self), x, y, z, angle);
}
DOMMatrix* DOMMatrixReadOnly_skewX(Context& c, DOMMatrix& self, double sx) { return DOMMatrix_skewXSelf(c, *copied(c, self), sx); }
DOMMatrix* DOMMatrixReadOnly_skewY(Context& c, DOMMatrix& self, double sy) { return DOMMatrix_skewYSelf(c, *copied(c, self), sy); }
DOMMatrix* DOMMatrixReadOnly_multiply(Context& c, DOMMatrix& self, Value other) {
  const auto m = matrixFrom(c, other);
  return m ? c.make<DOMMatrix>(Id::DOMMatrix, self.matrix * m->matrix, self.is2D && m->is2D) : nullptr;
}
DOMMatrix* DOMMatrixReadOnly_flipX(Context& c, DOMMatrix& self) { return c.make<DOMMatrix>(Id::DOMMatrix, self.matrix * scaling(-1, 1, 1), self.is2D); }
DOMMatrix* DOMMatrixReadOnly_flipY(Context& c, DOMMatrix& self) { return c.make<DOMMatrix>(Id::DOMMatrix, self.matrix * scaling(1, -1, 1), self.is2D); }
DOMMatrix* DOMMatrixReadOnly_inverse(Context& c, DOMMatrix& self) { return DOMMatrix_invertSelf(c, *copied(c, self)); }
DOMPoint* DOMMatrixReadOnly_transformPoint(Context& c, DOMMatrix& self, Value point) {
  const DOMPoint* p = makePoint(c, Id::DOMPoint, point);
  return p ? mapped(c, self.matrix, *p) : nullptr;
}

Value DOMMatrixReadOnly_toFloat32Array(Context& c, DOMMatrix& self) {
  float out[16];
  std::transform(self.matrix.m.begin(), self.matrix.m.end(), out, [](double v) { return static_cast<float>(v); });
  return numberArray(c, ElementType::Float32, {reinterpret_cast<const char*>(out), sizeof(out)});
}
Value DOMMatrixReadOnly_toFloat64Array(Context& c, DOMMatrix& self) {
  return numberArray(c, ElementType::Float64, {reinterpret_cast<const char*>(self.matrix.m.data()), sizeof(self.matrix.m)});
}
std::string DOMMatrixReadOnly_toString(Context& c, DOMMatrix& self) {
  const auto& m = self.matrix.m;
  if (!std::all_of(m.begin(), m.end(), [](double v) { return std::isfinite(v); })) {
    return domError(c, "InvalidStateError", "the matrix has numbers that CSS has not"), std::string();
  }
  std::string out = self.is2D ? "matrix(" : "matrix3d(";
  bool isFirst = true;
  for (size_t i = 0; i < 16; ++i) {
    if (self.is2D && !(i < 2 || i == 4 || i == 5 || i == 12 || i == 13)) continue;
    out += (isFirst ? "" : ", ") + numberToString(m[i]);
    isFirst = false;
  }
  return out + ")";
}
Value DOMMatrixReadOnly_toJSON(Context& c, DOMMatrix& self) {
  Object* o = c.vm().object();
  static constexpr std::pair<const char*, size_t> kNames[] = {
      {"a", 0},   {"b", 1},   {"c", 4},   {"d", 5},   {"e", 12},  {"f", 13},  {"m11", 0},  {"m12", 1},  {"m13", 2},  {"m14", 3},  {"m21", 4},
      {"m22", 5}, {"m23", 6}, {"m24", 7}, {"m31", 8}, {"m32", 9}, {"m33", 10}, {"m34", 11}, {"m41", 12}, {"m42", 13}, {"m43", 14}, {"m44", 15}};
  for (const auto& [name, i] : kNames) put(c, o, name, Value::number(self.matrix.m[i]));
  put(c, o, "is2D", self.is2D);
  put(c, o, "isIdentity", self.matrix.isIdentity());
  return o;
}

}  // namespace twb::bindings
