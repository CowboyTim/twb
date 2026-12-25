#include "bindings/svg.h"

#include <algorithm>
#include <cfloat>
#include <charconv>
#include <cmath>
#include <numbers>
#include <unordered_map>

#include "base/strings.h"
#include "bindings/glue.h"
#include "bindings/node_util.h"
#include "css/presentation.h"
#include "css/tokenizer.h"
#include "css/values.h"
#include "gfx/path_data.h"
#include "js/numbers.h"

namespace twb::bindings {

using namespace js;
using dom::Element;
using Kind = SvgSpec::Kind;

namespace {

// ---- Numbers ----

float toRange(double d) { return static_cast<float>(std::clamp(d, -static_cast<double>(FLT_MAX), static_cast<double>(FLT_MAX))); }

// As short as a number of this precision can be.
std::string numberText(double d) {
  const float f = toRange(d);
  if (f == 0) return "0";
  char buffer[64];
  const auto end = std::to_chars(buffer, buffer + sizeof buffer, f);
  double shortest = 0;
  std::from_chars(buffer, end.ptr, shortest);
  return js::numberToString(shortest);
}

std::string_view trimmed(std::string_view s) {
  while (!s.empty() && dom::isHtmlSpace(s.front())) s.remove_prefix(1);
  while (!s.empty() && dom::isHtmlSpace(s.back())) s.remove_suffix(1);
  return s;
}

// A number and what is right after it.
std::optional<std::pair<double, std::string_view>> numberAndUnit(std::string_view s) {
  s = trimmed(s);
  if (s.empty()) return std::nullopt;
  gfx::NumberReader r(s);
  const auto n = r.number();
  if (!n) return std::nullopt;
  return std::pair(*n, r.rest());
}
std::optional<double> numberOf(std::string_view s) {
  const auto n = numberAndUnit(s);
  return n && n->second.empty() ? std::optional(n->first) : std::nullopt;
}

// The parts between spaces and single commas. Nothing if a comma is in the wrong place.
std::optional<std::vector<std::string_view>> partsOf(std::string_view s) {
  std::vector<std::string_view> out;
  size_t i = 0;
  bool needsMore = false;
  const auto skipSpace = [&] {
    while (i < s.size() && dom::isHtmlSpace(s[i])) ++i;
  };
  for (skipSpace(); i < s.size(); skipSpace()) {
    const size_t from = i;
    int depth = 0;
    for (; i < s.size(); ++i) {
      if (s[i] == '(') ++depth;
      if (s[i] == ')') --depth;
      if (depth <= 0 && (dom::isHtmlSpace(s[i]) || s[i] == ',')) break;
    }
    if (i == from) return std::nullopt;
    out.push_back(s.substr(from, i - from));
    skipSpace();
    needsMore = i < s.size() && s[i] == ',';
    if (needsMore) ++i;
  }
  if (needsMore) return std::nullopt;
  return out;
}

// ---- Units ----

// Numbered as in SVGLength.
constexpr std::string_view kLengthUnits[] = {"", "", "%", "em", "ex", "px", "cm", "mm", "in", "pt", "pc"};
uint32_t typeOfUnit(std::string_view unit) {
  for (uint32_t i = 1; i < std::size(kLengthUnits); ++i) {
    if (kLengthUnits[i] == unit) return i;
  }
  return 0;
}

std::optional<css::Value> parsedLength(std::string_view s) {
  const css::TokenList tokens = css::tokenize(s);
  css::Reader r(tokens.tokens);
  css::ParseContext context;
  context.allowsUnitless = true;
  css::Value v;
  if (!css::parseNumeric(r, css::kLength | css::kPercent, context, v) || !r.done()) return std::nullopt;
  return v;
}

struct LengthText {
  double number = 0;
  std::string unit, text;
};
std::optional<LengthText> readLength(std::string_view s) {
  s = trimmed(s);
  if (s.empty()) return std::nullopt;
  if (const auto n = numberAndUnit(s)) {
    LengthText out;
    out.number = n->first;
    for (const char c : n->second) out.unit += asciiLower(c);
    if (typeOfUnit(out.unit) == 0 && !parsedLength("1" + out.unit)) return std::nullopt;
    return out;
  }
  if (!parsedLength(s)) return std::nullopt;
  LengthText out;
  out.unit = "calc";
  out.text = s;
  return out;
}

const Element* outerSvg(const Element& e) {
  for (const Element* p = e.parentElement(); p && p->ns() == dom::Namespace::Svg && p->name() != "foreignObject"; p = p->parentElement()) {
    if (p->name() == "svg") return p;
  }
  return nullptr;
}

double pixels(Context& c, const LengthText& l, const Element* e, char axis);

struct Size {
  double width = 100, height = 100;
};
Size viewportOf(Context& c, const Element& e) {
  const Element* const svg = outerSvg(e);
  if (!svg) return {};
  if (const std::string* const s = svg->attribute("viewBox")) {
    const auto parts = partsOf(*s);
    if (parts && parts->size() == 4) {
      const auto w = numberOf((*parts)[2]), h = numberOf((*parts)[3]);
      if (w && h && *w > 0 && *h > 0) return {*w, *h};
    }
  }
  const bool isOutermost = !outerSvg(*svg);
  if (isOutermost && svg->isConnected()) {
    const Metrics m = c.client().metrics(*svg);
    if (m.hasBox) {
      const bool isRoot = svg == svg->document().documentElement();
      const float w = isRoot ? m.area.w : m.clientWidth, h = isRoot ? m.area.h : m.clientHeight;
      return {static_cast<double>(std::max(0.f, w - m.padding.left - m.padding.right)), static_cast<double>(std::max(0.f, h - m.padding.top - m.padding.bottom))};
    }
  }
  const auto along = [&](std::string_view name, char axis) {
    const auto l = readLength(svg->attributeOrEmpty(name));
    if (!l) return pixels(c, {100, "%", {}}, svg, axis);
    return pixels(c, *l, svg, axis);
  };
  return {along("width", 'x'), along("height", 'y')};
}

double basis(Context& c, const Element* e, char axis) {
  if (!e) return 100;
  const Size s = viewportOf(c, *e);
  return axis == 'x' ? s.width : axis == 'y' ? s.height : std::sqrt((s.width * s.width + s.height * s.height) / 2);
}

// `e` is null for a length that belongs to nothing.
double pixels(Context& c, const LengthText& l, const Element* e, char axis) {
  switch (typeOfUnit(l.unit)) {
    case 1: case 5: return l.number;
    case 2: return l.number * basis(c, e, axis) / 100;
    case 6: return l.number * 96 / 2.54;
    case 7: return l.number * 96 / 25.4;
    case 8: return l.number * 96;
    case 9: return l.number * 96 / 72;
    case 10: return l.number * 16;
    default: break;
  }
  css::LengthContext lengths;
  lengths.viewport = c.client().viewport();
  if (e) {
    if (const auto s = c.client().style(*e, std::nullopt)) lengths.em = s->fontSize;
    const Element* const root = e->document().documentElement();
    if (const auto s = root ? c.client().style(*root, std::nullopt) : std::nullopt) lengths.rem = s->fontSize;
  }
  const bool isCalc = l.unit == "calc";
  const auto v = parsedLength(isCalc ? std::string(l.text) : "1" + l.unit);
  if (!v) return 0;
  const css::Length out = css::toLength(*v, lengths);
  const double px = static_cast<double>(out.px) + (out.percent != 0 ? static_cast<double>(out.percent) * basis(c, e, axis) / 100 : 0);
  return isCalc ? px : px * l.number;
}

// Numbered as in SVGAngle; turns have no number.
struct AngleUnit {
  std::string_view name;
  double degrees;
};
constexpr AngleUnit kAngleUnits[] = {{"turn", 360}, {"", 1}, {"deg", 1}, {"rad", 180 / std::numbers::pi}, {"grad", 0.9}};

// ---- One value, as text and as an object ----

// What any of the objects may hold.
struct Content {
  double number = 0, x = 0, y = 0, width = 0, height = 0;
  uint32_t type = 0, fit = 0;
  std::string unit, text;
  gfx::Affine matrix;
};

constexpr std::string_view kAligned[] = {"", "none", "xMinYMin", "xMidYMin", "xMaxYMin", "xMinYMid", "xMidYMid", "xMaxYMid", "xMinYMax", "xMidYMax", "xMaxYMax"};

std::optional<Content> readAngle(std::string_view s) {
  const auto n = numberAndUnit(s);
  if (!n) return std::nullopt;
  for (uint32_t i = 0; i < std::size(kAngleUnits); ++i) {
    if (!equalsIgnoreAsciiCase(n->second, kAngleUnits[i].name)) continue;
    Content out;
    out.number = static_cast<double>(toRange(n->first));
    out.type = i;
    return out;
  }
  return std::nullopt;
}
std::optional<Content> lengthContent(std::string_view s) {
  auto l = readLength(s);
  if (!l) return std::nullopt;
  Content out;
  out.number = l->number;
  out.unit = std::move(l->unit);
  out.text = std::move(l->text);
  return out;
}

// An attribute that is wrong has its initial value, and an empty list.
std::vector<Content> readAll(const SvgSpec& spec, const std::string* text) {
  std::vector<Content> out;
  const std::string_view s = text ? *text : std::string_view();
  switch (spec.kind) {
    case Kind::Length: {
      auto one = lengthContent(s);
      if (!one) one = lengthContent(spec.initial);
      out.push_back(one.value_or(Content{}));
      break;
    }
    case Kind::Angle: {
      Content zero;
      zero.type = 1;
      out.push_back(readAngle(s).value_or(zero));
      break;
    }
    case Kind::Rect: {
      Content r;
      const auto parts = partsOf(s);
      if (parts && parts->size() == 4) {
        const auto a = numberOf((*parts)[0]), b = numberOf((*parts)[1]), w = numberOf((*parts)[2]), h = numberOf((*parts)[3]);
        if (a && b && w && h) {
          r.x = *a;
          r.y = *b;
          r.width = *w;
          r.height = *h;
        }
      }
      out.push_back(r);
      break;
    }
    case Kind::PreserveAspectRatio: {
      Content r;
      r.type = 6;
      r.fit = 1;
      const auto parts = partsOf(s);
      if (parts && !parts->empty() && parts->size() <= 2) {
        const auto* const at = std::find(std::begin(kAligned) + 1, std::end(kAligned), (*parts)[0]);
        const bool isSlice = parts->size() == 2 && (*parts)[1] == "slice";
        if (at != std::end(kAligned) && (parts->size() == 1 || isSlice || (*parts)[1] == "meet")) {
          r.type = static_cast<uint32_t>(at - std::begin(kAligned));
          r.fit = isSlice ? 2 : 1;
        }
      }
      out.push_back(r);
      break;
    }
    case Kind::NumberList:
    case Kind::LengthList: {
      const auto parts = partsOf(s);
      if (!parts) break;
      for (const std::string_view part : *parts) {
        std::optional<Content> one;
        if (spec.kind == Kind::LengthList) {
          one = lengthContent(part);
        } else if (const auto n = numberOf(part)) {
          one.emplace();
          one->number = *n;
        }
        if (!one) return {};
        out.push_back(std::move(*one));
      }
      break;
    }
    case Kind::PointList: {
      gfx::NumberReader r(trimmed(s));
      std::vector<double> numbers;
      if (r.peek() == ',') return {};
      for (; !r.atEnd(); r.skipSpace()) {
        const auto n = r.number();
        if (!n) return {};
        numbers.push_back(*n);
      }
      for (size_t i = 0; i + 1 < numbers.size(); i += 2) {
        Content p;
        p.x = numbers[i];
        p.y = numbers[i + 1];
        out.push_back(p);
      }
      break;
    }
    case Kind::TransformList: {
      const auto functions = css::readSvgTransform(s);
      if (!functions) break;
      for (const css::SvgFunction& f : *functions) {
        Content t;
        t.type = static_cast<uint32_t>(f.kind);
        t.matrix = f.matrix();
        if (f.kind >= css::SvgFunction::Kind::Rotate) t.number = f.numbers[0];
        if (f.kind == css::SvgFunction::Kind::Rotate && f.numbers.size() == 3) {
          t.x = f.numbers[1];
          t.y = f.numbers[2];
        }
        out.push_back(t);
      }
      break;
    }
    default: break;
  }
  return out;
}

gfx::Affine flat(const css::Matrix& m) { return {m.m[0], m.m[1], m.m[4], m.m[5], m.m[12], m.m[13]}; }
css::Matrix deep(const gfx::Affine& m) { return css::Matrix::flat(m.a, m.b, m.c, m.d, m.e, m.f); }

Content contentOf(const Part& p) {
  Content out;
  if (p.isA(Id::DOMPointReadOnly)) {
    const auto& point = static_cast<const DOMPoint&>(p);
    out.x = point.x;
    out.y = point.y;
  } else if (p.isA(Id::DOMRectReadOnly)) {
    const auto& r = static_cast<const DOMRect&>(p);
    out.x = r.x;
    out.y = r.y;
    out.width = r.width;
    out.height = r.height;
  } else {
    const auto& i = static_cast<const SvgItem&>(p);
    out.number = i.number;
    out.x = i.x;
    out.y = i.y;
    out.type = i.type;
    out.fit = i.fit;
    out.unit = i.unit;
    out.text = i.text;
    if (i.matrix) out.matrix = flat(i.matrix->matrix);
  }
  return out;
}

void assign(Part& p, const Content& v) {
  if (p.isA(Id::DOMPointReadOnly)) {
    auto& point = static_cast<DOMPoint&>(p);
    point.x = v.x;
    point.y = v.y;
  } else if (p.isA(Id::DOMRectReadOnly)) {
    auto& r = static_cast<DOMRect&>(p);
    r.x = v.x;
    r.y = v.y;
    r.width = v.width;
    r.height = v.height;
  } else {
    auto& i = static_cast<SvgItem&>(p);
    i.number = v.number;
    i.x = v.x;
    i.y = v.y;
    i.type = v.type;
    i.fit = v.fit;
    i.unit = v.unit;
    i.text = v.text;
    if (i.matrix) i.matrix->matrix = deep(v.matrix);
  }
}

Part* newPart(Context& c, Id id, const Content& v) {
  if (id == Id::DOMPoint) return c.make<DOMPoint>(id, v.x, v.y);
  if (id == Id::DOMRect) return c.make<DOMRect>(id, v.x, v.y, v.width, v.height);
  auto* const out = c.make<SvgItem>(id);
  if (id == Id::SVGTransform) {
    out->matrix = c.make<DOMMatrix>(Id::DOMMatrix, css::Matrix(), true);
    out->matrix->holder = out;
  }
  assign(*out, v);
  return out;
}

std::string textOf(const Part& p) {
  const Content v = contentOf(p);
  const auto numbers = [](std::initializer_list<double> all) {
    std::string out;
    for (const double n : all) out += (out.empty() ? "" : " ") + numberText(n);
    return out;
  };
  if (p.isA(Id::DOMPointReadOnly)) return numbers({v.x, v.y});
  if (p.isA(Id::DOMRectReadOnly)) return numbers({v.x, v.y, v.width, v.height});
  switch (p.id) {
    case Id::SVGLength: return v.unit == "calc" ? v.text : numberText(v.number) + v.unit;
    case Id::SVGAngle: return numberText(v.number) + std::string(kAngleUnits[v.type].name);
    case Id::SVGPreserveAspectRatio: return std::string(kAligned[v.type]) + (v.fit == 2 ? " slice" : " meet");
    case Id::SVGTransform: {
      const auto call = [](std::string name, std::initializer_list<double> all) {
        name += '(';
        for (const double n : all) name += (name.back() == '(' ? "" : ", ") + numberText(n);
        return name + ")";
      };
      const gfx::Affine& m = v.matrix;
      switch (v.type) {
        case 2: return call("translate", {m.e, m.f});
        case 3: return call("scale", {m.a, m.d});
        case 4: return v.x == 0 && v.y == 0 ? call("rotate", {v.number}) : call("rotate", {v.number, v.x, v.y});
        case 5: return call("skewX", {v.number});
        case 6: return call("skewY", {v.number});
        default: return call("matrix", {m.a, m.b, m.c, m.d, m.e, m.f});
      }
    }
    default: return numberText(v.number);
  }
}

void hold(Part& p, Wrapper* holder, bool isReadOnly) {
  p.holder = holder;
  p.isReadOnly = isReadOnly;
  if (p.id == Id::SVGTransform) static_cast<SvgItem&>(p).matrix->isReadOnly = isReadOnly;
}

// ---- The attribute ----

// The older name with a prefix counts where there is no other.
const std::string* attributeOf(const SvgAnimated& a) {
  const std::string* const s = a.element().attribute(a.spec.attribute);
  return s || a.spec.attribute != std::string_view("href") ? s : a.element().attribute("xlink:href");
}
void setAttributeOf(const SvgAnimated& a, const std::string& text) {
  Element& e = a.element();
  if (a.spec.attribute == std::string_view("href") && !e.hasAttribute("href") && e.hasAttribute("xlink:href")) {
    return e.setAttribute(Atom("xlink:href"), text, Atom("xlink"));
  }
  e.setAttribute(Atom(a.spec.attribute), text);
}

Id itemOf(Kind k) {
  switch (k) {
    case Kind::Length: case Kind::LengthList: return Id::SVGLength;
    case Kind::Angle: return Id::SVGAngle;
    case Kind::Rect: return Id::DOMRect;
    case Kind::PreserveAspectRatio: return Id::SVGPreserveAspectRatio;
    case Kind::PointList: return Id::DOMPoint;
    case Kind::TransformList: return Id::SVGTransform;
    default: return Id::SVGNumber;
  }
}
Id listOf(Kind k) {
  return k == Kind::LengthList ? Id::SVGLengthList : k == Kind::PointList ? Id::SVGPointList : k == Kind::TransformList ? Id::SVGTransformList : Id::SVGNumberList;
}
bool isList(Kind k) { return k >= Kind::NumberList; }

// Brings the objects up to date, which stay the same ones.
void refresh(Context& c, SvgAnimated& a, bool isAnimated) {
  SvgAnimated::Side& side = isAnimated ? a.anim : a.base;
  const std::string* const text = attributeOf(a);
  if (side.value && side.isThere == (text != nullptr) && (!text || *text == side.text)) return;
  const std::vector<Content> contents = readAll(a.spec, text);
  side.isThere = text != nullptr;
  side.text = text ? *text : std::string();
  const Id id = itemOf(a.spec.kind);
  if (!isList(a.spec.kind)) {
    if (side.value) return assign(static_cast<Part&>(*side.value), contents[0]);
    Part* const p = newPart(c, id, contents[0]);
    hold(*p, &a, isAnimated);
    side.value = p;
    return;
  }
  if (!side.value) {
    auto* const list = c.make<SvgList>(listOf(a.spec.kind));
    list->holder = &a;
    list->isReadOnly = isAnimated;
    side.value = list;
  }
  auto& list = static_cast<SvgList&>(*side.value);
  while (list.items.size() > contents.size()) {
    hold(*list.items.back(), nullptr, false);
    list.items.pop_back();
  }
  for (size_t i = 0; i < contents.size(); ++i) {
    if (i < list.items.size()) {
      assign(*list.items[i], contents[i]);
    } else {
      Part* const p = newPart(c, id, contents[i]);
      hold(*p, &list, isAnimated);
      list.items.push_back(p);
    }
  }
}

SvgAnimated* attributeAround(Wrapper* w) {
  while (w && !w->attribute()) w = w->around();
  return w ? w->attribute() : nullptr;
}

// Writes what the objects say.
void write(SvgAnimated& a) {
  std::string text;
  if (isList(a.spec.kind)) {
    for (const Part* const p : static_cast<SvgList&>(*a.base.value).items) text += (text.empty() ? "" : " ") + textOf(*p);
  } else {
    text = textOf(static_cast<Part&>(*a.base.value));
  }
  // So that it is not read again, which could lose something.
  a.base.text = text;
  a.base.isThere = true;
  setAttributeOf(a, text);
}

const Element* elementOf(Part& p) {
  const SvgAnimated* const a = attributeAround(&p);
  return a ? &a->element() : nullptr;
}
char axisOf(Part& p) {
  const SvgAnimated* const a = attributeAround(&p);
  return a ? a->spec.axis : '\0';
}

Wrapper* valueOf(Context& c, SvgAnimated& a, bool isAnimated) {
  refresh(c, a, isAnimated);
  return isAnimated ? a.anim.value : a.base.value;
}

}  // namespace

// ---- Part ----

void Part::refreshAll(Context& c) {
  if (SvgAnimated* const a = attributeAround(this)) refresh(c, *a, isReadOnly);
}
bool Part::mayChange(Context& c) {
  if (!holder) return true;
  if (isReadOnly) return domError(c, "NoModificationAllowedError", "this value cannot be changed"), false;
  refreshAll(c);
  return true;
}
void Part::writeAll() {
  if (id == Id::DOMMatrix) {
    auto& t = static_cast<SvgItem&>(*holder);
    t.type = 1;
    t.number = t.x = t.y = 0;
  }
  if (SvgAnimated* const a = attributeAround(this)) write(*a);
}

// ---- Lists ----

namespace {

void refreshList(Context& c, SvgList& l) {
  if (SvgAnimated* const a = attributeAround(&l)) refresh(c, *a, l.isReadOnly);
}
bool listMayChange(Context& c, SvgList& l) {
  if (l.isReadOnly) return domError(c, "NoModificationAllowedError", "this list cannot be changed"), false;
  refreshList(c, l);
  return true;
}
void listHasChanged(SvgList& l) {
  if (SvgAnimated* const a = attributeAround(&l)) write(*a);
}
bool isInList(Context& c, const SvgList& l, uint32_t index) {
  if (index < l.items.size()) return true;
  return domError(c, "IndexSizeError", "the list is not that long"), false;
}
// What is somewhere already is copied.
Part* toInsert(Context& c, SvgList& l, Part* p) {
  if (p->holder) {
    p->read(c);
    p = newPart(c, p->id, contentOf(*p));
  }
  hold(*p, &l, false);
  return p;
}

void listClear(Context& c, SvgList& l) {
  if (!listMayChange(c, l)) return;
  for (Part* const p : l.items) hold(*p, nullptr, false);
  l.items.clear();
  listHasChanged(l);
}
Part* listInsert(Context& c, SvgList& l, Part* p, size_t index) {
  if (!listMayChange(c, l)) return nullptr;
  p = toInsert(c, l, p);
  l.items.insert(l.items.begin() + static_cast<ptrdiff_t>(std::min(index, l.items.size())), p);
  listHasChanged(l);
  return p;
}
Part* listInitialize(Context& c, SvgList& l, Part* p) {
  if (!listMayChange(c, l)) return nullptr;
  p = toInsert(c, l, p);
  for (Part* const old : l.items) hold(*old, nullptr, false);
  l.items.assign(1, p);
  listHasChanged(l);
  return p;
}
Part* listGet(Context& c, SvgList& l, uint32_t index) {
  refreshList(c, l);
  return isInList(c, l, index) ? l.items[index] : nullptr;
}
Part* listReplace(Context& c, SvgList& l, Part* p, uint32_t index) {
  if (!listMayChange(c, l) || !isInList(c, l, index)) return nullptr;
  p = toInsert(c, l, p);
  hold(*l.items[index], nullptr, false);
  l.items[index] = p;
  listHasChanged(l);
  return p;
}
Part* listRemove(Context& c, SvgList& l, uint32_t index) {
  if (!listMayChange(c, l) || !isInList(c, l, index)) return nullptr;
  Part* const p = l.items[index];
  hold(*p, nullptr, false);
  l.items.erase(l.items.begin() + index);
  listHasChanged(l);
  return p;
}

}  // namespace

void SvgList::trace(js::Tracer& t) {
  Exotic::trace(t);
  t.visit(holder);
  for (const Part* const p : items) t.visit(p);
}
uint32_t SvgList::size(Context& c) {
  refreshList(c, *this);
  return static_cast<uint32_t>(items.size());
}
Value SvgList::at(Context& c, uint32_t i) {
  refreshList(c, *this);
  return i < items.size() ? toJs(c, items[i]) : Value();
}
bool SvgList::setAt(Context& c, uint32_t i, Value v) {
  const Id kind = id == Id::SVGLengthList ? Id::SVGLength : id == Id::SVGPointList ? Id::DOMPoint : id == Id::SVGTransformList ? Id::SVGTransform : Id::SVGNumber;
  auto* const p = objectOf<Part>(c, v, kind);
  if (!p) return typeError(c, "this does not belong into the list"), false;
  return listReplace(c, *this, p, i) != nullptr;
}

#define TWB_SVG_LIST(List, Item)                                                                                         \
  uint32_t List##_length(Context& c, SvgList& self) { return self.size(c); }                                             \
  uint32_t List##_numberOfItems(Context& c, SvgList& self) { return self.size(c); }                                      \
  void List##_clear(Context& c, SvgList& self) { listClear(c, self); }                                                   \
  Item* List##_initialize(Context& c, SvgList& self, Item* p) { return static_cast<Item*>(listInitialize(c, self, p)); } \
  Item* List##_getItem(Context& c, SvgList& self, uint32_t i) { return static_cast<Item*>(listGet(c, self, i)); }        \
  Item* List##_insertItemBefore(Context& c, SvgList& self, Item* p, uint32_t i) {                                        \
    return static_cast<Item*>(listInsert(c, self, p, i));                                                                \
  }                                                                                                                      \
  Item* List##_replaceItem(Context& c, SvgList& self, Item* p, uint32_t i) {                                             \
    return static_cast<Item*>(listReplace(c, self, p, i));                                                               \
  }                                                                                                                      \
  Item* List##_removeItem(Context& c, SvgList& self, uint32_t i) { return static_cast<Item*>(listRemove(c, self, i)); }  \
  Item* List##_appendItem(Context& c, SvgList& self, Item* p) { return static_cast<Item*>(listInsert(c, self, p, SIZE_MAX)); }
TWB_SVG_LIST(SVGNumberList, SvgItem)
TWB_SVG_LIST(SVGLengthList, SvgItem)
TWB_SVG_LIST(SVGPointList, DOMPoint)
TWB_SVG_LIST(SVGTransformList, SvgItem)
#undef TWB_SVG_LIST

namespace {
SvgItem* transformFrom(Context& c, const gfx::Affine& m) {
  Content v;
  v.type = 1;
  v.matrix = m;
  return static_cast<SvgItem*>(newPart(c, Id::SVGTransform, v));
}
SvgItem* transformFrom(Context& c, Value matrix) {
  const auto m = flatMatrixFrom(c, matrix);
  return m ? transformFrom(c, flat(*m)) : nullptr;
}
}  // namespace

SvgItem* SVGTransformList_createSVGTransformFromMatrix(Context& c, SvgList&, Value matrix) { return transformFrom(c, matrix); }
SvgItem* SVGTransformList_consolidate(Context& c, SvgList& self) {
  if (!listMayChange(c, self) || self.items.empty()) return nullptr;
  gfx::Affine all;
  for (const Part* const p : self.items) all = all * contentOf(*p).matrix;
  return static_cast<SvgItem*>(listInitialize(c, self, transformFrom(c, all)));
}

std::vector<std::string> SvgStrings::read() const {
  std::vector<std::string> out;
  std::string word;
  const auto end = [&] {
    if (!word.empty()) out.push_back(std::exchange(word, {}));
  };
  for (const char ch : element().attributeOrEmpty(attribute)) dom::isHtmlSpace(ch) || (hasCommas && ch == ',') ? end() : word.push_back(ch);
  end();
  return out;
}
void SvgStrings::write(const std::vector<std::string>& v) const {
  std::string text;
  for (const std::string& s : v) text += (text.empty() ? "" : hasCommas ? ", " : " ") + s;
  element().setAttribute(Atom(attribute), text);
}
Value SvgStrings::at(Context& c, uint32_t i) {
  const auto all = read();
  return i < all.size() ? toJs(c, all[i]) : Value();
}

namespace {
std::string stringError(Context& c) { return domError(c, "IndexSizeError", "the list is not that long"), std::string(); }
SvgStrings* strings(Context& c, Element& e, const char* attribute, bool hasCommas) {
  return c.part(e, attribute, [&] { return c.make<SvgStrings>(Id::SVGStringList, c.wrap(e), attribute, hasCommas); });
}
}  // namespace

uint32_t SVGStringList_length(Context& c, SvgStrings& self) { return self.size(c); }
uint32_t SVGStringList_numberOfItems(Context& c, SvgStrings& self) { return self.size(c); }
void SVGStringList_clear(Context&, SvgStrings& self) { self.write({}); }
std::string SVGStringList_initialize(Context&, SvgStrings& self, const std::string& item) {
  self.write({item});
  return item;
}
std::string SVGStringList_getItem(Context& c, SvgStrings& self, uint32_t i) {
  const auto all = self.read();
  return i < all.size() ? all[i] : stringError(c);
}
std::string SVGStringList_insertItemBefore(Context&, SvgStrings& self, const std::string& item, uint32_t i) {
  auto all = self.read();
  all.insert(all.begin() + static_cast<ptrdiff_t>(std::min<size_t>(i, all.size())), item);
  self.write(all);
  return item;
}
std::string SVGStringList_replaceItem(Context& c, SvgStrings& self, const std::string& item, uint32_t i) {
  auto all = self.read();
  if (i >= all.size()) return stringError(c);
  all[i] = item;
  self.write(all);
  return item;
}
std::string SVGStringList_removeItem(Context& c, SvgStrings& self, uint32_t i) {
  auto all = self.read();
  if (i >= all.size()) return stringError(c);
  const std::string item = all[i];
  all.erase(all.begin() + i);
  self.write(all);
  return item;
}
std::string SVGStringList_appendItem(Context& c, SvgStrings& self, const std::string& item) {
  return SVGStringList_insertItemBefore(c, self, item, UINT32_MAX);
}
SvgStrings* SVGTests_requiredExtensions(Context& c, Element& self) { return strings(c, self, "requiredExtensions", false); }
SvgStrings* SVGTests_systemLanguage(Context& c, Element& self) { return strings(c, self, "systemLanguage", true); }

// ---- SVGNumber, SVGLength, SVGAngle ----

float SVGNumber_value(Context& c, SvgItem& self) {
  self.read(c);
  return toRange(self.number);
}
void SVGNumber_set_value(Context& c, SvgItem& self, float value) {
  if (!self.mayChange(c)) return;
  self.number = static_cast<double>(value);
  self.changed();
}

namespace {
double pixels(Context& c, SvgItem& l) { return pixels(c, LengthText{l.number, l.unit, l.text}, elementOf(l), axisOf(l)); }
// How many of this unit that is.
std::optional<double> inUnit(Context& c, SvgItem& l, const std::string& unit, double px) {
  const double one = pixels(c, LengthText{1, unit, {}}, elementOf(l), axisOf(l));
  return one != 0 && std::isfinite(one) ? std::optional(px / one) : std::nullopt;
}
bool isLengthType(Context& c, uint32_t type) {
  if (type >= 1 && type < std::size(kLengthUnits)) return true;
  return domError(c, "NotSupportedError", "there is no such unit"), false;
}
bool isAngleType(Context& c, uint32_t type) {
  if (type >= 1 && type < std::size(kAngleUnits)) return true;
  return domError(c, "NotSupportedError", "there is no such unit"), false;
}
}  // namespace

uint32_t SVGLength_unitType(Context& c, SvgItem& self) {
  self.read(c);
  return typeOfUnit(self.unit);
}
float SVGLength_value(Context& c, SvgItem& self) {
  self.read(c);
  return toRange(pixels(c, self));
}
void SVGLength_set_value(Context& c, SvgItem& self, float value) {
  if (!self.mayChange(c)) return;
  if (self.unit == "calc") self.unit = "px";
  const auto n = inUnit(c, self, self.unit, static_cast<double>(value));
  if (!n) self.unit.clear();
  self.number = n.value_or(static_cast<double>(value));
  self.changed();
}
float SVGLength_valueInSpecifiedUnits(Context& c, SvgItem& self) {
  self.read(c);
  return toRange(self.unit == "calc" ? pixels(c, self) : self.number);
}
void SVGLength_set_valueInSpecifiedUnits(Context& c, SvgItem& self, float value) {
  if (!self.mayChange(c)) return;
  if (self.unit == "calc") self.unit = "px";
  self.number = static_cast<double>(value);
  self.changed();
}
std::string SVGLength_valueAsString(Context& c, SvgItem& self) {
  self.read(c);
  return textOf(self);
}
void SVGLength_set_valueAsString(Context& c, SvgItem& self, const std::string& value) {
  if (!self.mayChange(c)) return;
  const auto v = lengthContent(value);
  if (!v) return domError(c, "SyntaxError", "this is not a length");
  assign(self, *v);
  self.changed();
}
void SVGLength_newValueSpecifiedUnits(Context& c, SvgItem& self, uint32_t type, float value) {
  if (!self.mayChange(c) || !isLengthType(c, type)) return;
  self.unit = kLengthUnits[type];
  self.number = static_cast<double>(value);
  self.changed();
}
void SVGLength_convertToSpecifiedUnits(Context& c, SvgItem& self, uint32_t type) {
  if (!self.mayChange(c) || !isLengthType(c, type)) return;
  const std::string unit(kLengthUnits[type]);
  const auto n = inUnit(c, self, unit, pixels(c, self));
  if (!n) return domError(c, "NotSupportedError", "the size of this unit is not known");
  self.unit = unit;
  self.number = *n;
  self.changed();
}

uint32_t SVGAngle_unitType(Context& c, SvgItem& self) {
  self.read(c);
  return self.type;
}
float SVGAngle_value(Context& c, SvgItem& self) {
  self.read(c);
  return toRange(self.number * kAngleUnits[self.type].degrees);
}
void SVGAngle_set_value(Context& c, SvgItem& self, float value) {
  if (!self.mayChange(c)) return;
  self.number = static_cast<double>(toRange(static_cast<double>(value) / kAngleUnits[self.type].degrees));
  self.changed();
}
float SVGAngle_valueInSpecifiedUnits(Context& c, SvgItem& self) {
  self.read(c);
  return toRange(self.number);
}
void SVGAngle_set_valueInSpecifiedUnits(Context& c, SvgItem& self, float value) {
  if (!self.mayChange(c)) return;
  self.number = static_cast<double>(value);
  self.changed();
}
std::string SVGAngle_valueAsString(Context& c, SvgItem& self) {
  self.read(c);
  return textOf(self);
}
void SVGAngle_set_valueAsString(Context& c, SvgItem& self, const std::string& value) {
  if (!self.mayChange(c)) return;
  const auto v = readAngle(value);
  if (!v) return domError(c, "SyntaxError", "this is not an angle");
  assign(self, *v);
  self.changed();
}
void SVGAngle_newValueSpecifiedUnits(Context& c, SvgItem& self, uint32_t type, float value) {
  if (!self.mayChange(c) || !isAngleType(c, type)) return;
  self.type = type;
  self.number = static_cast<double>(value);
  self.changed();
}
void SVGAngle_convertToSpecifiedUnits(Context& c, SvgItem& self, uint32_t type) {
  if (!self.mayChange(c) || !isAngleType(c, type)) return;
  const double degrees = static_cast<double>(toRange(self.number * kAngleUnits[self.type].degrees));
  self.type = type;
  // What is too large for degrees is not made smaller again.
  const bool isTooLarge = std::abs(degrees) >= static_cast<double>(FLT_MAX);
  self.number = isTooLarge ? degrees : static_cast<double>(toRange(degrees / kAngleUnits[type].degrees));
  self.changed();
}

// ---- SVGTransform, SVGPreserveAspectRatio ----

uint32_t SVGTransform_type(Context& c, SvgItem& self) {
  self.read(c);
  return self.type;
}
DOMMatrix* SVGTransform_matrix(Context& c, SvgItem& self) {
  self.read(c);
  return self.matrix;
}
float SVGTransform_angle(Context& c, SvgItem& self) {
  self.read(c);
  return toRange(self.number);
}
namespace {
void setTransform(Context& c, SvgItem& self, css::SvgFunction::Kind kind, std::vector<double> numbers) {
  if (!self.mayChange(c)) return;
  Content v;
  v.type = static_cast<uint32_t>(kind);
  if (kind >= css::SvgFunction::Kind::Rotate) v.number = numbers[0];
  if (kind == css::SvgFunction::Kind::Rotate) {
    v.x = numbers[1];
    v.y = numbers[2];
  }
  v.matrix = css::SvgFunction{kind, std::move(numbers)}.matrix();
  assign(self, v);
  self.changed();
}
}  // namespace
void SVGTransform_setMatrix(Context& c, SvgItem& self, Value matrix) {
  const auto m = flatMatrixFrom(c, matrix);
  if (!m) return;
  const gfx::Affine a = flat(*m);
  setTransform(c, self, css::SvgFunction::Kind::Matrix, {a.a, a.b, a.c, a.d, a.e, a.f});
}
void SVGTransform_setTranslate(Context& c, SvgItem& self, float tx, float ty) {
  setTransform(c, self, css::SvgFunction::Kind::Translate, {static_cast<double>(tx), static_cast<double>(ty)});
}
void SVGTransform_setScale(Context& c, SvgItem& self, float sx, float sy) {
  setTransform(c, self, css::SvgFunction::Kind::Scale, {static_cast<double>(sx), static_cast<double>(sy)});
}
void SVGTransform_setRotate(Context& c, SvgItem& self, float angle, float cx, float cy) {
  setTransform(c, self, css::SvgFunction::Kind::Rotate, {static_cast<double>(angle), static_cast<double>(cx), static_cast<double>(cy)});
}
void SVGTransform_setSkewX(Context& c, SvgItem& self, float angle) { setTransform(c, self, css::SvgFunction::Kind::SkewX, {static_cast<double>(angle)}); }
void SVGTransform_setSkewY(Context& c, SvgItem& self, float angle) { setTransform(c, self, css::SvgFunction::Kind::SkewY, {static_cast<double>(angle)}); }

uint32_t SVGPreserveAspectRatio_align(Context& c, SvgItem& self) {
  self.read(c);
  return self.type;
}
void SVGPreserveAspectRatio_set_align(Context& c, SvgItem& self, uint32_t value) {
  if (!self.mayChange(c)) return;
  if (value == 0 || value >= std::size(kAligned)) return typeError(c, "there is no such alignment");
  self.type = value;
  self.changed();
}
uint32_t SVGPreserveAspectRatio_meetOrSlice(Context& c, SvgItem& self) {
  self.read(c);
  return self.fit;
}
void SVGPreserveAspectRatio_set_meetOrSlice(Context& c, SvgItem& self, uint32_t value) {
  if (!self.mayChange(c)) return;
  if (value == 0 || value > 2) return typeError(c, "this is neither meet nor slice");
  self.fit = value;
  self.changed();
}

// ---- What stands for an attribute ----

SvgAnimated* svgAnimated(Context& c, Element& e, const SvgSpec& spec) {
  return c.part(e, spec.name, [&] { return c.make<SvgAnimated>(spec.id, c.wrap(e), spec); });
}

bool SVGAnimatedBoolean_baseVal(Context&, SvgAnimated& self) {
  const std::string* const s = attributeOf(self);
  return s && *s == "true";
}
void SVGAnimatedBoolean_set_baseVal(Context&, SvgAnimated& self, bool value) { setAttributeOf(self, value ? "true" : "false"); }
bool SVGAnimatedBoolean_animVal(Context& c, SvgAnimated& self) { return SVGAnimatedBoolean_baseVal(c, self); }

namespace {
std::vector<std::string_view> valuesOf(const SvgSpec& spec) {
  std::vector<std::string_view> out;
  std::string_view rest = spec.values;
  while (true) {
    const size_t bar = rest.find('|');
    out.push_back(rest.substr(0, bar));
    if (bar == std::string_view::npos) return out;
    rest.remove_prefix(bar + 1);
  }
}
}  // namespace
uint32_t SVGAnimatedEnumeration_baseVal(Context&, SvgAnimated& self) {
  const auto all = valuesOf(self.spec);
  const std::string* const s = attributeOf(self);
  const auto find = [&](std::string_view v) { return static_cast<uint32_t>(std::find(all.begin(), all.end(), v) - all.begin()); };
  // Any angle is as good as another here.
  uint32_t i = s && *s != "angle" ? find(*s) : static_cast<uint32_t>(all.size());
  if (i == all.size()) i = *self.spec.initial ? find(self.spec.initial) : 0;
  return i + 1;
}
void SVGAnimatedEnumeration_set_baseVal(Context& c, SvgAnimated& self, uint32_t value) {
  const auto all = valuesOf(self.spec);
  if (value == 0 || value > all.size()) return typeError(c, "there is no such value");
  const std::string_view text = all[value - 1];
  setAttributeOf(self, text == "angle" ? "0" : std::string(text));
}
uint32_t SVGAnimatedEnumeration_animVal(Context& c, SvgAnimated& self) { return SVGAnimatedEnumeration_baseVal(c, self); }

namespace {
// The numbers of an attribute that has one of them, or two.
std::pair<double, double> numbersFor(const SvgAnimated& a, bool isInteger) {
  const double initial = numberOf(a.spec.initial).value_or(0);
  const std::string* const s = attributeOf(a);
  const auto parts = s ? partsOf(*s) : std::nullopt;
  if (!parts || parts->empty() || parts->size() > (a.spec.part ? 2u : 1u)) return {initial, initial};
  double out[2] = {initial, initial};
  for (size_t i = 0; i < parts->size(); ++i) {
    std::string_view one = (*parts)[i];
    const bool isPercent = a.spec.attribute == std::string_view("offset") && one.ends_with('%');
    if (isPercent) one.remove_suffix(1);
    const auto n = numberOf(one);
    if (!n || (isInteger && (one.find_first_of(".eE") != std::string_view::npos || std::abs(*n) > 2147483647))) return {initial, initial};
    out[i] = isPercent ? *n / 100 : *n;
    if (i == 0) out[1] = out[0];
  }
  return {out[0], out[1]};
}
double numberFor(const SvgAnimated& a, bool isInteger) {
  const auto [first, second] = numbersFor(a, isInteger);
  return a.spec.part == 2 ? second : first;
}
void setNumberFor(const SvgAnimated& a, double value, bool isInteger) {
  if (!a.spec.part) return setAttributeOf(a, numberText(value));
  auto [first, second] = numbersFor(a, isInteger);
  (a.spec.part == 2 ? second : first) = value;
  setAttributeOf(a, numberText(first) + (first == second ? "" : " " + numberText(second)));
}
}  // namespace

int32_t SVGAnimatedInteger_baseVal(Context&, SvgAnimated& self) { return static_cast<int32_t>(numberFor(self, true)); }
void SVGAnimatedInteger_set_baseVal(Context&, SvgAnimated& self, int32_t value) {
  // Numbers as text have less precision than this.
  if (!self.spec.part) return setAttributeOf(self, std::to_string(value));
  setNumberFor(self, value, true);
}
int32_t SVGAnimatedInteger_animVal(Context& c, SvgAnimated& self) { return SVGAnimatedInteger_baseVal(c, self); }
float SVGAnimatedNumber_baseVal(Context&, SvgAnimated& self) { return toRange(numberFor(self, false)); }
void SVGAnimatedNumber_set_baseVal(Context&, SvgAnimated& self, float value) { setNumberFor(self, static_cast<double>(value), false); }
float SVGAnimatedNumber_animVal(Context& c, SvgAnimated& self) { return SVGAnimatedNumber_baseVal(c, self); }

Value SVGAnimatedString_baseVal(Context& c, SvgAnimated& self) {
  const std::string* const s = attributeOf(self);
  return c.vm().string(s ? *s : std::string());
}
void SVGAnimatedString_set_baseVal(Context& c, SvgAnimated& self, Value value) {
  const bool isCode = self.element().isScript() && self.spec.attribute == std::string_view("href");
  const std::string s = isCode ? trusted(c, value, TrustedKind::ScriptUrl, "SVGScriptElement href") : toText(c.vm(), value);
  if (!c.vm().hasException()) setAttributeOf(self, s);
}
Value SVGAnimatedString_animVal(Context& c, SvgAnimated& self) { return SVGAnimatedString_baseVal(c, self); }

#define TWB_SVG_OBJECT(Name, Class)                                                                                              \
  Class* SVGAnimated##Name##_baseVal(Context& c, SvgAnimated& self) { return static_cast<Class*>(valueOf(c, self, false)); } \
  Class* SVGAnimated##Name##_animVal(Context& c, SvgAnimated& self) { return static_cast<Class*>(valueOf(c, self, true)); }
TWB_SVG_OBJECT(Length, SvgItem)
TWB_SVG_OBJECT(Angle, SvgItem)
TWB_SVG_OBJECT(Rect, DOMRect)
TWB_SVG_OBJECT(PreserveAspectRatio, SvgItem)
TWB_SVG_OBJECT(NumberList, SvgList)
TWB_SVG_OBJECT(LengthList, SvgList)
TWB_SVG_OBJECT(TransformList, SvgList)
#undef TWB_SVG_OBJECT

namespace {
SvgList* pointsOf(Context& c, Element& e, bool isAnimated) {
  static constexpr SvgSpec kPoints{Kind::PointList, Id::SVGAnimatedNumberList, "svg:points", "points", "", "", 0, 0};
  return static_cast<SvgList*>(valueOf(c, *svgAnimated(c, e, kPoints), isAnimated));
}
}  // namespace
SvgList* SVGAnimatedPoints_points(Context& c, Element& self) { return pointsOf(c, self, false); }
SvgList* SVGAnimatedPoints_animatedPoints(Context& c, Element& self) { return pointsOf(c, self, true); }

// ---- Elements ----

Id svgInterfaceOf(const Element& e) {
  static const std::unordered_map<std::string_view, Id> kTags = {
      {"a", Id::SVGAElement}, {"circle", Id::SVGCircleElement}, {"clipPath", Id::SVGClipPathElement}, {"defs", Id::SVGDefsElement},
      {"desc", Id::SVGDescElement}, {"ellipse", Id::SVGEllipseElement}, {"feBlend", Id::SVGFEBlendElement},
      {"feColorMatrix", Id::SVGFEColorMatrixElement}, {"feComponentTransfer", Id::SVGFEComponentTransferElement},
      {"feComposite", Id::SVGFECompositeElement}, {"feConvolveMatrix", Id::SVGFEConvolveMatrixElement},
      {"feDiffuseLighting", Id::SVGFEDiffuseLightingElement}, {"feDisplacementMap", Id::SVGFEDisplacementMapElement},
      {"feDistantLight", Id::SVGFEDistantLightElement}, {"feDropShadow", Id::SVGFEDropShadowElement}, {"feFlood", Id::SVGFEFloodElement},
      {"feFuncA", Id::SVGFEFuncAElement}, {"feFuncB", Id::SVGFEFuncBElement}, {"feFuncG", Id::SVGFEFuncGElement}, {"feFuncR", Id::SVGFEFuncRElement},
      {"feGaussianBlur", Id::SVGFEGaussianBlurElement}, {"feImage", Id::SVGFEImageElement}, {"feMerge", Id::SVGFEMergeElement},
      {"feMergeNode", Id::SVGFEMergeNodeElement}, {"feMorphology", Id::SVGFEMorphologyElement}, {"feOffset", Id::SVGFEOffsetElement},
      {"fePointLight", Id::SVGFEPointLightElement}, {"feSpecularLighting", Id::SVGFESpecularLightingElement},
      {"feSpotLight", Id::SVGFESpotLightElement}, {"feTile", Id::SVGFETileElement}, {"feTurbulence", Id::SVGFETurbulenceElement},
      {"filter", Id::SVGFilterElement}, {"foreignObject", Id::SVGForeignObjectElement}, {"g", Id::SVGGElement}, {"image", Id::SVGImageElement},
      {"line", Id::SVGLineElement}, {"linearGradient", Id::SVGLinearGradientElement}, {"marker", Id::SVGMarkerElement}, {"mask", Id::SVGMaskElement},
      {"metadata", Id::SVGMetadataElement}, {"path", Id::SVGPathElement}, {"pattern", Id::SVGPatternElement}, {"polygon", Id::SVGPolygonElement},
      {"polyline", Id::SVGPolylineElement}, {"radialGradient", Id::SVGRadialGradientElement}, {"rect", Id::SVGRectElement},
      {"script", Id::SVGScriptElement}, {"stop", Id::SVGStopElement}, {"style", Id::SVGStyleElement}, {"svg", Id::SVGSVGElement},
      {"switch", Id::SVGSwitchElement}, {"symbol", Id::SVGSymbolElement}, {"text", Id::SVGTextElement}, {"textPath", Id::SVGTextPathElement},
      {"title", Id::SVGTitleElement}, {"tspan", Id::SVGTSpanElement}, {"use", Id::SVGUseElement}, {"view", Id::SVGViewElement}};
  const auto it = kTags.find(e.name().str());
  return it == kTags.end() ? Id::SVGElement : it->second;
}

Element* SVGElement_ownerSVGElement(Context&, Element& self) { return const_cast<Element*>(outerSvg(self)); }
Element* SVGElement_viewportElement(Context&, Element& self) { return const_cast<Element*>(outerSvg(self)); }
Element* SVGGraphicsElement_nearestViewportElement(Context&, Element& self) { return const_cast<Element*>(outerSvg(self)); }
Element* SVGGraphicsElement_farthestViewportElement(Context&, Element& self) {
  const Element* out = nullptr;
  for (const Element* p = outerSvg(self); p; p = outerSvg(*p)) out = p;
  return const_cast<Element*>(out);
}

namespace {

std::optional<SvgOutline> outlineOf(Context& c, const Element& e) {
  const Size s = viewportOf(c, e);
  return c.client().svgOutline(e, static_cast<float>(s.width), static_cast<float>(s.height));
}
DOMMatrix* matrixObject(Context& c, const gfx::Affine& m) { return c.make<DOMMatrix>(Id::DOMMatrix, deep(m), true); }

}  // namespace

DOMRect* SVGGraphicsElement_getBBox(Context& c, Element& self, Value) {
  const auto g = c.client().svgGeometry(self);
  const auto style = c.client().style(self, std::nullopt);
  if (style && style->display == css::Display::None) return makeRect(c, {});
  if (g && g->isShown) return makeRect(c, g->box);
  if (info(svgInterfaceOf(self)).parent == info(Id::SVGGeometryElement).id) {
    if (const auto o = outlineOf(c, self)) return makeRect(c, o->path.bounds().value_or(gfx::Rect{}));
  }
  return makeRect(c, {});
}
DOMMatrix* SVGGraphicsElement_getCTM(Context& c, Element& self) {
  const auto g = c.client().svgGeometry(self);
  if (!g) return matrixObject(c, {});
  const Element* const svg = outerSvg(self);
  if (!svg || !outerSvg(*svg)) return matrixObject(c, g->transform);
  // Within another <svg>, from where that begins.
  const auto around = c.client().svgGeometry(*svg);
  if (!around) return matrixObject(c, g->transform);
  const auto along = [&](std::string_view name, char axis) {
    const auto l = readLength(svg->attributeOrEmpty(name));
    return l ? pixels(c, *l, svg, axis) : 0;
  };
  const auto back = (around->transform * gfx::Affine::translation(along("x", 'x'), along("y", 'y'))).inverse();
  return back ? matrixObject(c, *back * g->transform) : nullptr;
}
DOMMatrix* SVGGraphicsElement_getScreenCTM(Context& c, Element& self) {
  const auto g = c.client().svgGeometry(self);
  return matrixObject(c, g ? g->onScreen : gfx::Affine());
}

namespace {
// Nothing if it is nowhere, or the exception that this has thrown.
std::optional<gfx::Point> pointFrom(Context& c, Value v) {
  VM& vm = c.vm();
  if (!v.isObject() && !v.isNullish()) return typeError(c, "this is not a point"), std::nullopt;
  double at[2] = {0, 0};
  for (int i = 0; i < 2; ++i) {
    const Value n = member(vm, v, i == 0 ? "x" : "y");
    if (vm.hasException()) return std::nullopt;
    if (!n.isUndefined()) at[i] = toDouble(vm, n);
    if (vm.hasException()) return std::nullopt;
  }
  return std::isfinite(at[0]) && std::isfinite(at[1]) ? std::optional(gfx::Point{at[0], at[1]}) : std::nullopt;
}
constexpr double kTolerance = 0.05;
}  // namespace

bool SVGGeometryElement_isPointInFill(Context& c, Element& self, Value point) {
  const auto p = pointFrom(c, point);
  const auto o = p ? outlineOf(c, self) : std::nullopt;
  return o && gfx::contains(o->path.flatten(kTolerance), o->rule, *p);
}
bool SVGGeometryElement_isPointInStroke(Context& c, Element& self, Value point) {
  const auto p = pointFrom(c, point);
  const auto o = p ? outlineOf(c, self) : std::nullopt;
  if (!o || !(o->line.width > 0)) return false;
  const auto s = c.client().style(self, std::nullopt);
  const auto g = s && css::isWord(*s, css::Prop::VectorEffect, "non-scaling-stroke") ? c.client().svgGeometry(self) : std::nullopt;
  if (!g) return gfx::contains(gfx::stroke(o->path, o->line, kTolerance), gfx::FillRule::NonZero, *p);
  return gfx::contains(gfx::stroke(o->path.transformed(g->onScreen), o->line, kTolerance), gfx::FillRule::NonZero, g->onScreen.map(*p));
}
float SVGGeometryElement_getTotalLength(Context& c, Element& self) {
  const auto o = outlineOf(c, self);
  return o ? toRange(gfx::PathMeasure(o->path).length()) : 0;
}
DOMPoint* SVGGeometryElement_getPointAtLength(Context& c, Element& self, float distance) {
  const auto o = outlineOf(c, self);
  if (!o || o->path.empty()) return domError(c, "InvalidStateError", "the shape is empty"), nullptr;
  const gfx::PathMeasure measure(o->path);
  const gfx::Point p = measure.at(std::clamp(static_cast<double>(distance), 0.0, measure.length())).point;
  return c.make<DOMPoint>(Id::DOMPoint, p.x, p.y);
}

// ---- <path> ----

namespace {

Value segmentObject(Context& c, char command, std::span<const double> values) {
  js::Array* const numbers = c.vm().array();
  for (const double v : values) numbers->push(Value::number(static_cast<double>(toRange(v))));
  Object* const out = c.vm().object();
  put(c, out, "type", c.vm().string(std::string(1, command == 'z' ? 'Z' : command)));
  put(c, out, "values", numbers);
  return out;
}
Value segmentObject(Context& c, const gfx::PathSegment& s) { return segmentObject(c, s.command, std::span(s.values).first(s.count)); }

}  // namespace

Value SVGPathElement_getPathData(Context& c, Element& self, Value settings) {
  VM& vm = c.vm();
  const bool isSimple = toBoolean(member(vm, settings, "normalize"));
  if (vm.hasException()) return {};
  js::Array* const out = vm.array();
  if (!isSimple) {
    gfx::readPathData(self.attributeOrEmpty("d"), [&](const gfx::PathSegment& s) { out->push(segmentObject(c, s)); });
    return out;
  }
  const gfx::Path path = gfx::parsePathData(self.attributeOrEmpty("d"));
  size_t at = 0;
  gfx::Point now, start;
  for (size_t i = 0; i < path.verbs().size(); ++i) {
    using Verb = gfx::Path::Verb;
    const Verb verb = path.verbs()[i];
    const auto* const p = path.points().data() + at;
    switch (verb) {
      case Verb::Move:
        start = now = p[0];
        out->push(segmentObject(c, 'M', std::initializer_list<double>{now.x, now.y}));
        at += 1;
        break;
      case Verb::Line:
        at += 1;
        // Arcs begin with one that leads nowhere.
        if (i + 1 < path.verbs().size() && path.verbs()[i + 1] == Verb::Cubic && std::hypot(p[0].x - now.x, p[0].y - now.y) < 1e-6) break;
        now = p[0];
        out->push(segmentObject(c, 'L', std::initializer_list<double>{now.x, now.y}));
        break;
      case Verb::Quad: {
        const auto between = [&](gfx::Point end) { return gfx::Point{end.x + (p[0].x - end.x) * 2 / 3, end.y + (p[0].y - end.y) * 2 / 3}; };
        const gfx::Point a = between(now), b = between(p[1]);
        now = p[1];
        out->push(segmentObject(c, 'C', std::initializer_list<double>{a.x, a.y, b.x, b.y, now.x, now.y}));
        at += 2;
        break;
      }
      case Verb::Cubic:
        now = p[2];
        out->push(segmentObject(c, 'C', std::initializer_list<double>{p[0].x, p[0].y, p[1].x, p[1].y, now.x, now.y}));
        at += 3;
        break;
      case Verb::Close:
        now = start;
        out->push(segmentObject(c, 'Z', {}));
        break;
    }
  }
  return out;
}

Value SVGPathElement_getPathSegmentAtLength(Context& c, Element& self, float distance) {
  gfx::PathBuilder builder;
  std::optional<gfx::PathSegment> found;
  double length = 0;
  bool isDone = false;
  gfx::Point start;
  const auto wanted = static_cast<double>(distance);
  gfx::readPathData(self.attributeOrEmpty("d"), [&](const gfx::PathSegment& s) {
    if (isDone) return;
    const gfx::Point from = builder.path().current().value_or(gfx::Point{});
    size_t verbs = builder.path().verbs().size(), points = builder.path().points().size();
    builder.add(s);
    // What this one adds.
    gfx::Path own;
    own.moveTo(from);
    const auto& p = builder.path().points();
    for (; verbs < builder.path().verbs().size(); ++verbs) {
      switch (builder.path().verbs()[verbs]) {
        case gfx::Path::Verb::Move: start = p[points++]; break;
        case gfx::Path::Verb::Line: own.lineTo(p[points++]); break;
        case gfx::Path::Verb::Quad: own.quadTo(p[points], p[points + 1]); points += 2; break;
        case gfx::Path::Verb::Cubic: own.cubicTo(p[points], p[points + 1], p[points + 2]); points += 3; break;
        case gfx::Path::Verb::Close: own.lineTo(start); break;
      }
    }
    const double added = gfx::PathMeasure(own).length();
    if (found && added <= 0) return;
    found = s;
    length += added;
    isDone = wanted <= length;
  });
  return found ? segmentObject(c, *found) : Value::null();
}

void SVGPathElement_setPathData(Context& c, Element& self, Value data) {
  VM& vm = c.vm();
  std::string text;
  bool isGood = true;
  const bool isRead = js::iterate(vm, data, [&](Value segment) {
    if (!segment.isObject()) return vm.throwTypeError("a segment is an object"), false;
    const Value type = member(vm, segment, "type");
    if (vm.hasException()) return false;
    if (type.isUndefined()) return vm.throwTypeError("a segment needs a type"), false;
    const std::string name = toText(vm, type);
    if (vm.hasException()) return false;
    const Value list = member(vm, segment, "values");
    if (vm.hasException()) return false;
    std::vector<double> values;
    js::iterate(vm, list, [&](Value v) {
      values.push_back(toDouble(vm, v));
      return !vm.hasException();
    });
    if (vm.hasException()) return false;
    // After a wrong one, nothing counts any more.
    const auto count = name.size() == 1 ? gfx::valuesOf(name[0]) : std::nullopt;
    isGood = isGood && count && values.size() == *count && (!text.empty() || name == "M" || name == "m");
    for (const double v : values) isGood = isGood && std::isfinite(static_cast<float>(v));
    if (isGood && *count == 7) {
      for (const size_t i : {3, 4}) isGood = isGood && (values[i] == 0 || values[i] == 1);
    }
    if (!isGood) return true;
    text += (text.empty() ? "" : " ") + (name == "z" ? std::string("Z") : name);
    for (const double v : values) text += " " + numberText(v);
    return true;
  });
  if (!isRead || vm.hasException()) return;
  if (text.empty()) self.removeAttribute("d");
  else self.setAttribute(Atom("d"), text);
}

// ---- <svg> ----

float SVGSVGElement_currentScale(Context&, Element&) { return 1; }
void SVGSVGElement_set_currentScale(Context&, Element&, float) {}  // the browser zooms, not the document
DOMPoint* SVGSVGElement_currentTranslate(Context& c, Element& self) {
  return c.part(self, "svg:currentTranslate", [&] { return c.make<DOMPoint>(Id::DOMPoint, 0.0, 0.0); });
}
void SVGSVGElement_deselectAll(Context&, Element&) {}
SvgItem* SVGSVGElement_createSVGNumber(Context& c, Element&) { return static_cast<SvgItem*>(newPart(c, Id::SVGNumber, {})); }
SvgItem* SVGSVGElement_createSVGLength(Context& c, Element&) { return static_cast<SvgItem*>(newPart(c, Id::SVGLength, {})); }
SvgItem* SVGSVGElement_createSVGAngle(Context& c, Element&) {
  Content v;
  v.type = 1;
  return static_cast<SvgItem*>(newPart(c, Id::SVGAngle, v));
}
DOMPoint* SVGSVGElement_createSVGPoint(Context& c, Element&) { return c.make<DOMPoint>(Id::DOMPoint, 0.0, 0.0); }
DOMMatrix* SVGSVGElement_createSVGMatrix(Context& c, Element&) { return matrixObject(c, {}); }
DOMRect* SVGSVGElement_createSVGRect(Context& c, Element&) { return makeRect(c, {}); }
SvgItem* SVGSVGElement_createSVGTransform(Context& c, Element&) { return transformFrom(c, gfx::Affine()); }
SvgItem* SVGSVGElement_createSVGTransformFromMatrix(Context& c, Element&, Value matrix) { return transformFrom(c, matrix); }
Element* SVGSVGElement_getElementById(Context&, Element& self, const std::string& id) {
  if (id.empty()) return nullptr;
  for (dom::Node* n = self.next(&self); n; n = n->next(&self)) {
    Element* const e = dom::asElement(n);
    if (e && e->attributeOrEmpty("id") == id) return e;
  }
  return nullptr;
}
uint32_t SVGSVGElement_suspendRedraw(Context&, Element&, uint32_t) { return 1; }
void SVGSVGElement_unsuspendRedraw(Context&, Element&, uint32_t) {}
void SVGSVGElement_unsuspendRedrawAll(Context&, Element&) {}
void SVGSVGElement_forceRedraw(Context&, Element&) {}
void SVGSVGElement_pauseAnimations(Context&, Element&) {}
void SVGSVGElement_unpauseAnimations(Context&, Element&) {}
bool SVGSVGElement_animationsPaused(Context&, Element&) { return false; }
float SVGSVGElement_getCurrentTime(Context& c, Element&) { return static_cast<float>(c.now() / 1000); }
void SVGSVGElement_setCurrentTime(Context&, Element&, float) {}

// ---- Text ----

namespace {
struct Run {
  std::string text;
  const Element* element;
};
// The characters that are there for scripts: those that are shown.
std::vector<Run> runsOf(const Element& e) {
  std::vector<Run> out;
  bool wasSpace = true;
  for (const dom::Node* n = e.next(&e); n; n = n->next(&e)) {
    if (n->type() != dom::NodeType::Text) continue;
    std::string text;
    for (const char ch : static_cast<const dom::Text*>(n)->data) {
      const bool isSpace = dom::isHtmlSpace(ch);
      if (!isSpace || !wasSpace) text += isSpace ? ' ' : ch;
      wasSpace = isSpace;
    }
    if (!text.empty()) out.push_back({std::move(text), n->parentElement()});
  }
  if (!out.empty() && out.back().text.back() == ' ') out.back().text.pop_back();
  return out;
}
double widthOf(Context& c, const Run& r, std::string_view text) {
  const auto s = text.empty() ? std::nullopt : c.client().style(*r.element, std::nullopt);
  return s ? static_cast<double>(c.client().shapeText(*s, std::string(text)).width) : 0;
}
}  // namespace

int32_t SVGTextContentElement_getNumberOfChars(Context&, Element& self) {
  size_t n = 0;
  for (const Run& r : runsOf(self)) n += utf16Length(r.text);
  return static_cast<int32_t>(n);
}
float SVGTextContentElement_getComputedTextLength(Context& c, Element& self) {
  double width = 0;
  for (const Run& r : runsOf(self)) width += widthOf(c, r, r.text);
  return toRange(width);
}
float SVGTextContentElement_getSubStringLength(Context& c, Element& self, uint32_t from, uint32_t count) {
  if (from >= static_cast<uint32_t>(SVGTextContentElement_getNumberOfChars(c, self))) {
    return domError(c, "IndexSizeError", "the text is not that long"), 0.f;
  }
  double width = 0;
  size_t before = 0;
  const size_t end = static_cast<size_t>(from) + count;
  for (const Run& r : runsOf(self)) {
    const size_t length = utf16Length(r.text);
    const size_t a = std::max<size_t>(from, before), b = std::min(end, before + length);
    if (a < b) {
      const size_t first = toByteOffset(r.text, a - before), last = toByteOffset(r.text, b - before);
      width += widthOf(c, r, std::string_view(r.text).substr(first, last - first));
    }
    before += length;
  }
  return toRange(width);
}

// ---- Others ----

DOMTokenList* SVGAElement_relList(Context& c, Element& self) { return tokenList(c, self, "rel"); }
void SVGMarkerElement_setOrientToAuto(Context&, Element& self) { self.setAttribute(Atom("orient"), "auto"); }
void SVGMarkerElement_setOrientToAngle(Context& c, Element& self, SvgItem* angle) {
  angle->read(c);
  self.setAttribute(Atom("orient"), textOf(*angle));
}
namespace {
void setDeviation(Element& e, float x, float y) { e.setAttribute(Atom("stdDeviation"), numberText(static_cast<double>(x)) + " " + numberText(static_cast<double>(y))); }
}  // namespace
void SVGFEDropShadowElement_setStdDeviation(Context&, Element& self, float x, float y) { setDeviation(self, x, y); }
void SVGFEGaussianBlurElement_setStdDeviation(Context&, Element& self, float x, float y) { setDeviation(self, x, y); }

}  // namespace twb::bindings
