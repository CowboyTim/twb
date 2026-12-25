#include <algorithm>
#include <cmath>
#include <cstring>
#include <numbers>
#include <unordered_map>

#include "base/strings.h"
#include "css/presentation.h"
#include "css/terms.h"
#include "gfx/path_data.h"
#include "layout/paint_values.h"
#include "layout/svg.h"
#include "layout/svg_filter.h"

namespace twb::layout {

using namespace css;
using dom::Element;
using gfx::Affine;
using gfx::Path;
using gfx::Rect;

namespace svg {

// ---- Fingerprints ----

void Hasher::add(uint64_t v) {
  for (size_t i = 0; i < 2; ++i) {
    uint64_t h = state_[i] ^ (v * (i == 0 ? 0xFF51AFD7ED558CCDu : 0xD6E8FEB86659FD93u));
    h ^= h >> 32;
    h *= i == 0 ? 0xC4CEB9FE1A85EC53u : 0x9FB21C651E98DF25u;
    state_[i] = h ^ (h >> 29);
  }
}
void Hasher::add(double v) { add(std::bit_cast<uint64_t>(v)); }
void Hasher::add(const Rect& r) {
  for (const float f : {r.x, r.y, r.w, r.h}) add(static_cast<double>(f));
}
void Hasher::add(const Affine& t) {
  for (const double d : {t.a, t.b, t.c, t.d, t.e, t.f}) add(d);
}
void Hasher::add(const Fingerprint& f) {
  add(f[0]);
  add(f[1]);
}

// ---- Numbers ----

Rect mapped(const Rect& r, const Affine& t) {
  double x0 = 1e30, y0 = 1e30, x1 = -1e30, y1 = -1e30;
  const double l = static_cast<double>(r.x), u = static_cast<double>(r.y);
  for (const gfx::Point p : {gfx::Point{l, u}, {l + static_cast<double>(r.w), u}, {l, u + static_cast<double>(r.h)}, {l + static_cast<double>(r.w), u + static_cast<double>(r.h)}}) {
    const gfx::Point q = t.map(p);
    x0 = std::min(x0, q.x);
    y0 = std::min(y0, q.y);
    x1 = std::max(x1, q.x);
    y1 = std::max(y1, q.y);
  }
  return {finite(x0), finite(y0), finite(x1 - x0), finite(y1 - y0)};
}

void unite(std::optional<Rect>& all, const std::optional<Rect>& r) {
  if (!r) return;
  if (!all) {
    all = r;
    return;
  }
  const float x = std::min(all->x, r->x), y = std::min(all->y, r->y);
  all = Rect{x, y, std::max(all->right(), r->right()) - x, std::max(all->bottom(), r->bottom()) - y};
}

std::vector<double> numbersOf(std::string_view s) {
  constexpr size_t kMax = 100'000;
  gfx::NumberReader r(s);
  std::vector<double> out;
  for (r.skipSpace(); !r.atEnd() && out.size() < kMax; r.skipSpace()) {
    const auto n = r.number();
    if (!n) break;
    out.push_back(std::clamp(*n, -1e9, 1e9));
  }
  return out;
}

std::optional<Rect> viewBoxOf(const Element& e) {
  const std::string* const s = e.attribute("viewBox");
  if (!s) return std::nullopt;
  const auto n = numbersOf(*s);
  if (n.size() != 4 || n[2] < 0 || n[3] < 0) return std::nullopt;
  return Rect{finite(n[0]), finite(n[1]), finite(n[2]), finite(n[3])};
}

Affine fitted(const Rect& box, float width, float height, std::string_view how, bool* slices) {
  if (slices) *slices = false;
  if (box.empty() || !(width > 0) || !(height > 0)) return Affine::scaling(0, 0);
  const auto word = [&] {
    while (!how.empty() && dom::isHtmlSpace(how.front())) how.remove_prefix(1);
    size_t n = 0;
    while (n < how.size() && !dom::isHtmlSpace(how[n])) ++n;
    const std::string_view w = how.substr(0, n);
    how.remove_prefix(n);
    return w;
  };
  const std::string_view align = word(), mode = word();
  double sx = static_cast<double>(width) / static_cast<double>(box.w), sy = static_cast<double>(height) / static_cast<double>(box.h);
  double ax = 0.5, ay = 0.5;
  if (align == "none") {
    ax = ay = 0;
  } else {
    const bool isSlice = mode == "slice";
    if (slices) *slices = isSlice;
    sx = sy = isSlice ? std::max(sx, sy) : std::min(sx, sy);
    if (align.size() == 8 && align.starts_with('x') && align[4] == 'Y') {
      const auto part = [](std::string_view w) { return w == "Min" ? 0 : w == "Max" ? 1 : 0.5; };
      ax = part(align.substr(1, 3));
      ay = part(align.substr(5, 3));
    }
  }
  return Affine{sx, 0, 0, sy, (static_cast<double>(width) - static_cast<double>(box.w) * sx) * ax - static_cast<double>(box.x) * sx,
                (static_cast<double>(height) - static_cast<double>(box.h) * sy) * ay - static_cast<double>(box.y) * sy};
}

double basisOf(const Room& room, Along along) {
  const double w = static_cast<double>(room.width), h = static_cast<double>(room.height);
  return along == Along::X ? w : along == Along::Y ? h : std::sqrt((w * w + h * h) / 2);
}

std::optional<double> parseLength(std::string_view s, const Room& room, double basis) {
  const TokenList tokens = tokenize(s);
  Reader c(tokens.tokens);
  ParseContext context;
  context.allowsUnitless = true;
  Value v;
  if (!parseNumeric(c, kLength | kPercent, context, v) || !c.done()) return std::nullopt;
  LengthContext lengths;
  lengths.em = room.style ? room.style->fontSize : 16;
  lengths.rem = room.rootFontSize;
  lengths.viewport = room.viewport;
  const Length l = toLength(v, lengths);
  return static_cast<double>(l.px) + static_cast<double>(l.percent) / 100 * basis;
}

}  // namespace svg

using namespace svg;

namespace {

constexpr size_t kMaxNodes = 50'000, kMaxParts = 5'000'000;
constexpr int kMaxDepth = 150;

using dom::svgHref;
bool isSvg(const Element& e, std::string_view name) { return e.ns() == dom::Namespace::Svg && e.name() == name; }

Rect grown(const Rect& r, float x, float y) { return {r.x - x, r.y - y, r.w + 2 * x, r.h + 2 * y}; }

// A corner of a path, with the directions of the lines before and after it.
struct Vertex {
  gfx::Point at;
  std::optional<double> before, after;
};

std::vector<Vertex> verticesOf(const Path& path) {
  std::vector<Vertex> out;
  const auto& p = path.points();
  size_t i = 0, first = 0;
  gfx::Point at, start;
  const auto direction = [](std::initializer_list<gfx::Point> points) -> std::optional<double> {
    const gfx::Point from = *points.begin();
    for (const gfx::Point& to : points) {
      if (!(to == from)) return std::atan2(to.y - from.y, to.x - from.x);
    }
    return std::nullopt;
  };
  const auto go = [&](std::optional<double> leaves, std::optional<double> comes, gfx::Point to) {
    if (!out.empty()) out.back().after = leaves;
    out.push_back({to, comes, std::nullopt});
    at = to;
  };
  const auto turned = [](std::optional<double> a) { return a ? std::optional(*a + std::numbers::pi) : a; };
  for (const Path::Verb v : path.verbs()) {
    switch (v) {
      case Path::Verb::Move:
        at = start = p[i++];
        first = out.size();
        out.push_back({at, std::nullopt, std::nullopt});
        break;
      case Path::Verb::Line: {
        const auto d = direction({at, p[i]});
        go(d, d, p[i]);
        ++i;
        break;
      }
      case Path::Verb::Quad:
        go(direction({at, p[i], p[i + 1]}), turned(direction({p[i + 1], p[i], at})), p[i + 1]);
        i += 2;
        break;
      case Path::Verb::Cubic:
        go(direction({at, p[i], p[i + 1], p[i + 2]}), turned(direction({p[i + 2], p[i + 1], p[i], at})), p[i + 2]);
        i += 3;
        break;
      case Path::Verb::Close: {
        if (out.empty()) break;
        const auto d = direction({at, start});
        // Its two ends are one corner.
        go(d, d ? d : out.back().before, start);
        out.back().after = out[first].after;
        out[first].before = out.back().before;
        break;
      }
    }
  }
  return out;
}

double angleAt(const Vertex& v) {
  if (!v.before || !v.after) return v.before ? *v.before : v.after.value_or(0);
  return std::atan2(std::sin(*v.before) + std::sin(*v.after), std::cos(*v.before) + std::cos(*v.after));
}

class Builder final : public TextTree {
 public:
  Builder(const Element& outer, const ComputedStyle& style, const SvgSources& sources) : outer_(outer), s_(sources), from_{&outer.document(), &sources.styles, &sources.images} {
    styles_[&outer] = std::make_shared<ComputedStyle>(style);
  }

  std::shared_ptr<const SvgPicture> run(float width, float height) {
    auto out = std::make_shared<SvgPicture>();
    out->width = width;
    out->height = height;
    const auto style = styles_[&outer_];
    Room room = roomOf(width, height, *style);
    SvgNode& root = out->root;
    if (style->overflowX != Overflow::Visible) root.clip = Rect{0, 0, width, height};
    if (s_.isWhole && style->backgroundColor.a > 0) {
      SvgNode& back = root.children.emplace_back();
      back.kind = SvgNode::Kind::Shape;
      back.path.addRect(0, 0, static_cast<double>(width), static_cast<double>(height));
      back.fill.kind = SvgPaint::Kind::Color;
      back.fill.color = style->backgroundColor;
      back.hit = SvgNode::Hit::None;
      measure(back);
    }
    SvgNode inner;
    if (const auto box = viewBoxOf(outer_)) {
      inner.transform = fitted(*box, width, height, outer_.attributeOrEmpty("preserveAspectRatio"));
      room.width = box->w;
      room.height = box->h;
    }
    addChildren(outer_, *style, room, inner.children, 0);
    measure(inner);
    root.children.push_back(std::move(inner));
    measure(root);
    out->ink = root.ink.value_or(Rect{});
    out->nodes = count_;
    Hasher h;
    add(h, root);
    out->fingerprint = h.value();
    return out;
  }

  std::shared_ptr<const SvgPicture> clip(const Rect& border, const Rect& box) {
    const auto style = styles_[&outer_];
    SvgNode n;
    if (const Term* const shape = drawnShapeOf(*style)) {
      n.path = pathOf(*shape, box);
      n.fillRule = ruleOf(*shape);
      return pictureOf(std::move(n), border, std::nullopt);
    }
    const Term& t = termsOf(*style, Prop::ClipPath)[0];
    if (t.is(Term::Kind::Url)) n.clipPath = clipAt(target(t.text), roomOf(border.w, border.h, *style));
    if (!n.clipPath) return nullptr;
    const Rect area = reachOf(*n.clipPath->contents, n.clipPath->isOfBox, border);
    return pictureOf(std::move(n), border, area);
  }

  std::shared_ptr<const SvgPicture> mask(const Rect& border) {
    const auto style = styles_[&outer_];
    const Terms& all = termsOf(*style, Prop::MaskImage);
    if (all.size() != 1 || !all[0].is(Term::Kind::Url)) return nullptr;
    SvgNode n;
    n.mask = maskAt(target(all[0].text), roomOf(border.w, border.h, *style));
    if (!n.mask) return nullptr;
    Rect area = n.mask->area;
    if (n.mask->isOfBox) area = {area.x * border.w, area.y * border.h, area.w * border.w, area.h * border.h};
    return pictureOf(std::move(n), border, area);
  }

  std::vector<gfx::Filter> filters(const Rect& border) {
    const auto style = styles_[&outer_];
    const auto f = filterOf(*style, roomOf(border.w, border.h, *style));
    return f ? filtersLike(*f, border) : std::vector<gfx::Filter>();
  }

 private:
  std::shared_ptr<const SvgFilter> filterOf(const ComputedStyle& style, const Room& room) {
    const Terms& all = termsOf(style, Prop::Filter);
    const Element* const e = all.size() == 1 && all[0].is(Term::Kind::Url) ? target(all[0].text) : nullptr;
    if (!e || !isSvg(*e, "filter")) return nullptr;
    return readFilter(*e, room, [this](const Element& of) { return styleInPlace(of); });
  }

  // That of clip-path which takes a path; null if there is none.
  static const Term* drawnShapeOf(const ComputedStyle& style) {
    for (const Term& t : termsOf(style, Prop::ClipPath)) {
      if (t.is(Term::Kind::Function) && (t.text == "polygon" || t.text == "path")) return &t;
    }
    return nullptr;
  }
  static gfx::FillRule ruleOf(const Term& shape) {
    const bool isEvenOdd = std::any_of(shape.parts.begin(), shape.parts.end(), [](const Term& p) { return p.isWord("evenodd"); });
    return isEvenOdd ? gfx::FillRule::EvenOdd : gfx::FillRule::NonZero;
  }
  static Path pathOf(const Term& shape, const Rect& box) {
    if (shape.text == "path") {
      const auto text = std::find_if(shape.parts.begin(), shape.parts.end(), [](const Term& t) { return t.is(Term::Kind::String); });
      return text == shape.parts.end() ? Path() : gfx::parsePathData(text->text).transformed(Affine::translation(static_cast<double>(box.x), static_cast<double>(box.y)));
    }
    Path out;
    std::vector<float> at;
    for (const Term& t : shape.parts) {
      if (!t.is(Term::Kind::Length) && !t.is(Term::Kind::Number)) continue;
      at.push_back(t.toLength().resolve(at.empty() ? box.w : box.h));
      if (at.size() < 2) continue;
      const gfx::Point p{static_cast<double>(box.x + at[0]), static_cast<double>(box.y + at[1])};
      out.empty() ? out.moveTo(p) : out.lineTo(p);
      at.clear();
    }
    out.close();
    return out;
  }

  // Where the contents can be seen at most.
  static Rect reachOf(const SvgNode& contents, bool isOfBox, const Rect& border) {
    Rect r = contents.ink ? mapped(*contents.ink, contents.transform) : Rect{};
    return isOfBox ? Rect{r.x * border.w, r.y * border.h, r.w * border.w, r.h * border.h} : r;
  }

  // One shape, or an area of which a clip or mask leaves a part.
  std::shared_ptr<const SvgPicture> pictureOf(SvgNode n, const Rect& border, const std::optional<Rect>& area) {
    auto out = std::make_shared<SvgPicture>();
    out->width = border.w;
    out->height = border.h;
    n.kind = SvgNode::Kind::Shape;
    n.element = &outer_;
    n.hit = SvgNode::Hit::Fill;
    n.fill.kind = SvgPaint::Kind::Color;
    n.fill.color = {255, 255, 255, 255};
    if (area) n.path.addRect(static_cast<double>(area->x), static_cast<double>(area->y), static_cast<double>(area->w), static_cast<double>(area->h));
    measure(n);
    if (area) n.box = Rect{0, 0, border.w, border.h};
    out->ink = n.ink.value_or(Rect{});
    out->nodes = count_;
    Hasher h;
    add(h, n);
    out->root = std::move(n);
    out->fingerprint = h.value();
    return out;
  }

  Room roomOf(float width, float height, const ComputedStyle& style) const { return {width, height, &style, 16, s_.viewport}; }

  // ---- Styles ----

  // That of an element where it is, rather than where it is used.
  std::shared_ptr<const ComputedStyle> styleInPlace(const Element& e) {
    std::vector<const Element*> missing;
    const Element* around = &e;
    while (around && !styles_.contains(around)) {
      missing.push_back(around);
      around = around->parentElement();
    }
    std::shared_ptr<const ComputedStyle> style = around ? styles_[around] : nullptr;
    for (size_t i = missing.size(); i-- > 0;) {
      style = std::make_shared<ComputedStyle>(from_.styles->styleFor(*missing[i], style.get()));
      styles_[missing[i]] = style;
    }
    return style;
  }
  std::shared_ptr<const ComputedStyle> styleOf(const Element& e, const ComputedStyle& parent) override {
    return std::make_shared<ComputedStyle>(from_.styles->styleFor(e, &parent));
  }

  // ---- References ----

  const Element* target(std::string_view url) const {
    const size_t hash = url.find('#');
    if (hash == std::string_view::npos || hash + 1 == url.size()) return nullptr;
    // Some write the whole address of the page.
    const std::string_view page = std::string_view(from_.document->url);
    if (hash > 0 && url.substr(0, hash) != page.substr(0, page.find('#'))) return nullptr;
    const std::string_view id = url.substr(hash + 1);
    return from_.document == &outer_.document() ? dom::elementInTree(outer_, id) : from_.document->elementById(id);
  }

  // While this is there, following the reference again leads nowhere.
  class Following {
   public:
    Following(Builder& b, const Element* to) : b_(b), isNew_(to && std::find(b.open_.begin(), b.open_.end(), to) == b.open_.end()) {
      if (isNew_) b.open_.push_back(to);
    }
    ~Following() {
      if (isNew_) b_.open_.pop_back();
    }
    explicit operator bool() const { return isNew_; }

   private:
    Builder& b_;
    const bool isNew_;
  };

  // The element and those that it takes from what it does not say itself.
  std::vector<const Element*> chainOf(const Element& e) const {
    std::vector<const Element*> out;
    for (const Element* at = &e; at && out.size() < 20 && std::find(out.begin(), out.end(), at) == out.end();) {
      out.push_back(at);
      const std::string* const href = svgHref(*at);
      at = href ? target(*href) : nullptr;
      if (at && !(isSvg(*at, "linearGradient") || isSvg(*at, "radialGradient") || isSvg(*at, "pattern"))) at = nullptr;
    }
    return out;
  }
  static const std::string* inChain(const std::vector<const Element*>& chain, std::string_view name) {
    for (const Element* e : chain) {
      if (const std::string* const v = e->attribute(name)) return v;
    }
    return nullptr;
  }

  static Affine affineOf(const Matrix& m) { return {m.m[0], m.m[1], m.m[4], m.m[5], m.m[12], m.m[13]}; }
  static Affine transformIn(const std::string* s) {
    const auto terms = s ? parseSvgTransform(*s) : std::nullopt;
    return terms ? affineOf(matrixOf(*terms, 0, 0)) : Affine();
  }

  // Lengths that are parts of a box: 50% is 0.5, and so is 0.5.
  static Room partsOf(const Room& room, bool isOfBox) {
    Room out = room;
    if (isOfBox) out.width = out.height = 1;
    return out;
  }

  std::shared_ptr<const SvgServer> serverAt(const Element& e, const Room& room) {
    const auto it = std::find_if(servers_.begin(), servers_.end(), [&](const auto& s) { return s.element == &e && s.width == room.width && s.height == room.height; });
    if (it != servers_.end()) return it->server;
    std::shared_ptr<const SvgServer> out;
    if (isSvg(e, "pattern")) {
      const Following f(*this, &e);
      if (!f) return nullptr;
      out = patternOf(e, room);
    } else {
      out = gradientOf(e, room);
    }
    servers_.push_back({&e, room.width, room.height, out});
    return out;
  }

  std::shared_ptr<const SvgServer> gradientOf(const Element& e, const Room& around) {
    const auto chain = chainOf(e);
    const auto attribute = [&](std::string_view name) { return inChain(chain, name); };
    auto out = std::make_shared<SvgServer>();
    const auto style = styleInPlace(e);
    const std::string* const units = attribute("gradientUnits");
    out->isOfBox = !units || *units != "userSpaceOnUse";
    Room room = partsOf(around, out->isOfBox);
    room.style = style.get();
    out->transform = transformIn(attribute("gradientTransform"));
    gfx::Paint& p = out->paint;
    const auto length = [&](std::string_view name, Along along, double part) {
      const std::string* const v = attribute(name);
      const auto l = v ? parseLength(*v, room, basisOf(room, along)) : std::nullopt;
      return l ? *l : part * basisOf(room, along);
    };
    bool isPoint = false;
    if (isSvg(e, "radialGradient")) {
      p.kind = gfx::Paint::Kind::Radial;
      p.x1 = length("cx", Along::X, 0.5);
      p.y1 = length("cy", Along::Y, 0.5);
      p.r1 = std::max(0.0, length("r", Along::Both, 0.5));
      p.x0 = attribute("fx") ? length("fx", Along::X, 0.5) : p.x1;
      p.y0 = attribute("fy") ? length("fy", Along::Y, 0.5) : p.y1;
      p.r0 = std::max(0.0, length("fr", Along::Both, 0));
      isPoint = p.r1 <= 0;
      // The inner circle does not leave the outer one.
      const double dx = p.x0 - p.x1, dy = p.y0 - p.y1, far = std::hypot(dx, dy), most = 0.999 * std::max(0.0, p.r1 - p.r0);
      if (far > most && far > 0) {
        p.x0 = p.x1 + dx / far * most;
        p.y0 = p.y1 + dy / far * most;
      }
    } else {
      p.kind = gfx::Paint::Kind::Linear;
      p.x0 = length("x1", Along::X, 0);
      p.y0 = length("y1", Along::Y, 0);
      p.x1 = length("x2", Along::X, 1);
      p.y1 = length("y2", Along::Y, 0);
      isPoint = p.x0 == p.x1 && p.y0 == p.y1;
    }
    if (const std::string* const spread = attribute("spreadMethod")) {
      p.spread = *spread == "repeat" ? gfx::Spread::Repeat : *spread == "reflect" ? gfx::Spread::Reflect : gfx::Spread::Pad;
    }
    for (const Element* from : chain) {
      for (const Element* stop = from->firstElementChild(); stop && p.stops.size() < 1000; stop = stop->nextElement()) {
        if (!isSvg(*stop, "stop")) continue;
        const auto look = styleInPlace(*stop);
        const auto at = parseLength(stop->attributeOrEmpty("offset"), partsOf(around, true), 1);
        const double place = std::max(std::clamp(at.value_or(0), 0.0, 1.0), p.stops.empty() ? 0 : p.stops.back().at);
        const Term& t = termsOf(*look, Prop::StopColor)[0];
        p.stops.push_back({place, faded(t.is(Term::Kind::Color) ? t.color : look->color, termsOf(*look, Prop::StopOpacity)[0].number)});
      }
      if (!p.stops.empty()) break;
    }
    if (p.stops.size() == 1 || (isPoint && !p.stops.empty())) p = gfx::Paint::solid(p.stops.back().color);
    Hasher h;
    h.add(uint64_t{out->isOfBox} | uint64_t{static_cast<uint8_t>(p.kind)} << 1 | uint64_t{static_cast<uint8_t>(p.spread)} << 8);
    h.add(out->transform);
    add(h, p.color);
    for (const double d : {p.x0, p.y0, p.r0, p.x1, p.y1, p.r1}) h.add(d);
    for (const auto& stop : p.stops) {
      h.add(stop.at);
      add(h, stop.color);
    }
    out->fingerprint = h.value();
    return out;
  }

  static gfx::Color faded(gfx::Color c, double opacity) {
    c.a = static_cast<uint8_t>(std::lround(c.a * std::clamp(opacity, 0.0, 1.0)));
    return c;
  }

  std::shared_ptr<const SvgServer> patternOf(const Element& e, const Room& around) {
    const auto chain = chainOf(e);
    const auto attribute = [&](std::string_view name) { return inChain(chain, name); };
    auto out = std::make_shared<SvgServer>();
    out->isPattern = true;
    const auto style = styleInPlace(e);
    const std::string* const units = attribute("patternUnits");
    out->isOfBox = !units || *units != "userSpaceOnUse";
    const std::string* const contentUnits = attribute("patternContentUnits");
    out->hasContentOfBox = contentUnits && *contentUnits == "objectBoundingBox";
    out->transform = transformIn(attribute("patternTransform"));
    Room room = partsOf(around, out->isOfBox);
    room.style = style.get();
    const auto length = [&](std::string_view name, Along along) {
      const std::string* const v = attribute(name);
      return finite((v ? parseLength(*v, room, basisOf(room, along)) : std::nullopt).value_or(0));
    };
    out->tile = {length("x", Along::X), length("y", Along::Y), length("width", Along::X), length("height", Along::Y)};
    if (out->tile.empty()) return nullptr;
    Room inside = around;
    inside.style = style.get();
    for (const Element* from : chain) {
      if (!from->hasAttribute("viewBox")) continue;
      out->viewBox = viewBoxOf(*from);
      if (out->viewBox) {
        inside.width = out->viewBox->w;
        inside.height = out->viewBox->h;
      }
      break;
    }
    if (const std::string* const how = attribute("preserveAspectRatio")) out->isStretched = how->starts_with("none");
    auto contents = std::make_shared<SvgNode>();
    for (const Element* from : chain) {
      if (!from->firstElementChild()) continue;
      addChildren(*from, *styleInPlace(*from), inside, contents->children, 0);
      break;
    }
    measure(*contents);
    Hasher h;
    h.add(uint64_t{out->isOfBox} | uint64_t{out->hasContentOfBox} << 1 | uint64_t{out->isStretched} << 2 | uint64_t{0x100});
    h.add(out->transform);
    h.add(out->tile);
    h.add(out->viewBox.value_or(Rect{}));
    add(h, *contents);
    out->contents = std::move(contents);
    out->fingerprint = h.value();
    return out;
  }

  std::shared_ptr<const SvgClip> clipAt(const Element* e, const Room& around) {
    const Following f(*this, e);
    if (!f || !isSvg(*e, "clipPath")) return nullptr;
    auto out = std::make_shared<SvgClip>();
    const auto style = styleInPlace(*e);
    out->isOfBox = e->attributeOrEmpty("clipPathUnits") == "objectBoundingBox";
    Room room = partsOf(around, out->isOfBox);
    room.style = style.get();
    auto contents = std::make_shared<SvgNode>();
    addChildren(*e, *style, room, contents->children, 0);
    contents->transform = affineOf(transformOf(*style, {0, 0, room.width, room.height}));
    measure(*contents);
    const Term& own = termsOf(*style, Prop::ClipPath)[0];
    if (own.is(Term::Kind::Url)) out->clip = clipAt(target(own.text), around);
    Hasher h;
    h.add(uint64_t{out->isOfBox} | uint64_t{0x200});
    add(h, *contents);
    if (out->clip) h.add(out->clip->fingerprint);
    out->contents = std::move(contents);
    out->fingerprint = h.value();
    return out;
  }

  std::shared_ptr<const SvgMask> maskAt(const Element* e, const Room& around) {
    const Following f(*this, e);
    if (!f || !isSvg(*e, "mask")) return nullptr;
    auto out = std::make_shared<SvgMask>();
    const auto style = styleInPlace(*e);
    out->isOfBox = e->attributeOrEmpty("maskUnits") != "userSpaceOnUse";
    out->hasContentOfBox = e->attributeOrEmpty("maskContentUnits") == "objectBoundingBox";
    out->isLuminance = isWord(*style, Prop::MaskType, "luminance");
    Room room = partsOf(around, out->isOfBox);
    room.style = style.get();
    const auto length = [&](std::string_view name, Along along, double part) {
      const std::string* const v = e->attribute(name);
      return finite((v ? parseLength(*v, room, basisOf(room, along)) : std::nullopt).value_or(part * basisOf(room, along)));
    };
    out->area = {length("x", Along::X, -0.1), length("y", Along::Y, -0.1), length("width", Along::X, 1.2), length("height", Along::Y, 1.2)};
    Room inside = partsOf(around, out->hasContentOfBox);
    inside.style = style.get();
    auto contents = std::make_shared<SvgNode>();
    addChildren(*e, *style, inside, contents->children, 0);
    measure(*contents);
    const Term& own = termsOf(*style, Prop::MaskImage)[0];
    if (own.is(Term::Kind::Url)) out->mask = maskAt(target(own.text), around);
    Hasher h;
    h.add(uint64_t{out->isOfBox} | uint64_t{out->hasContentOfBox} << 1 | uint64_t{out->isLuminance} << 2 | uint64_t{0x400});
    h.add(out->area);
    add(h, *contents);
    if (out->mask) h.add(out->mask->fingerprint);
    out->contents = std::move(contents);
    out->fingerprint = h.value();
    return out;
  }

  // ---- What things look like ----

  SvgPaint paintOf(const ComputedStyle& style, Prop prop, const Room& room) {
    const Terms& all = termsOf(style, prop);
    const auto color = [&](const Term& t) -> SvgPaint {
      if (t.is(Term::Kind::Color)) return {SvgPaint::Kind::Color, t.color, nullptr};
      if (t.is(Term::Kind::CurrentColor)) return {SvgPaint::Kind::Color, style.color, nullptr};
      if (t.isWord("context-fill") && context_) return context_->fill;
      if (t.isWord("context-stroke") && context_) return context_->stroke;
      return {};
    };
    if (!all[0].is(Term::Kind::Url)) return color(all[0]);
    const Element* const e = target(all[0].text);
    if (e && (isSvg(*e, "linearGradient") || isSvg(*e, "radialGradient") || isSvg(*e, "pattern"))) {
      if (auto server = serverAt(*e, room)) return {SvgPaint::Kind::Server, {}, std::move(server)};
      return {};
    }
    return all.size() > 1 ? color(all[1]) : SvgPaint();
  }

  void look(SvgNode& n, const ComputedStyle& style) override { lookIn(n, style, textRoom_); }

  static gfx::StrokeStyle lineOf(const ComputedStyle& style, const Room& room) {
    const double basis = basisOf(room, Along::Both);
    const auto length = [&](const Term& t) { return t.number + static_cast<double>(t.percent) / 100 * basis; };
    gfx::StrokeStyle line;
    line.width = std::max(0.0, length(termsOf(style, Prop::StrokeWidth)[0]));
    line.cap = isWord(style, Prop::StrokeLinecap, "round")    ? gfx::StrokeStyle::Cap::Round
               : isWord(style, Prop::StrokeLinecap, "square") ? gfx::StrokeStyle::Cap::Square
                                                              : gfx::StrokeStyle::Cap::Butt;
    line.join = isWord(style, Prop::StrokeLinejoin, "round")   ? gfx::StrokeStyle::Join::Round
                : isWord(style, Prop::StrokeLinejoin, "bevel") ? gfx::StrokeStyle::Join::Bevel
                                                               : gfx::StrokeStyle::Join::Miter;
    line.miterLimit = std::max(1.0, termsOf(style, Prop::StrokeMiterlimit)[0].number);
    line.showsDots = true;
    double sum = 0;
    for (const Term& t : termsOf(style, Prop::StrokeDasharray)) {
      if (!t.is(Term::Kind::Length) || line.dashes.size() >= 1000) continue;
      line.dashes.push_back(std::max(0.0, length(t)));
      sum += line.dashes.back();
    }
    if (!(sum > 0)) line.dashes.clear();
    line.dashOffset = length(termsOf(style, Prop::StrokeDashoffset)[0]);
    return line;
  }
  void lookIn(SvgNode& n, const ComputedStyle& style, const Room& room) {
    n.kind = SvgNode::Kind::Shape;
    n.cursor = style.cursor;
    n.isVisible = style.visibility == Visibility::Visible;
    n.fill = paintOf(style, Prop::Fill, room);
    n.stroke = paintOf(style, Prop::Stroke, room);
    n.fillOpacity = finite(termsOf(style, Prop::FillOpacity)[0].number);
    n.strokeOpacity = finite(termsOf(style, Prop::StrokeOpacity)[0].number);
    n.fillRule = isWord(style, Prop::FillRule, "evenodd") ? gfx::FillRule::EvenOdd : gfx::FillRule::NonZero;
    n.clipRule = isWord(style, Prop::ClipRule, "evenodd") ? gfx::FillRule::EvenOdd : gfx::FillRule::NonZero;
    n.line = lineOf(style, room);
    n.hasFixedLine = isWord(style, Prop::VectorEffect, "non-scaling-stroke");
    for (const Term& t : termsOf(style, Prop::PaintOrder)) {
      if (t.isWord("fill")) break;
      if (t.isWord("stroke")) n.isStrokeFirst = true;
    }
    const std::string& hit = termsOf(style, Prop::PointerEvents)[0].text;
    n.hit = hit == "none" || (!n.isVisible && (hit == "auto" || hit.starts_with("visible"))) ? SvgNode::Hit::None
            : hit == "fill" || hit == "visibleFill"                                       ? SvgNode::Hit::Fill
            : hit == "stroke" || hit == "visibleStroke"                                   ? SvgNode::Hit::Stroke
            : hit == "all" || hit == "visible" || hit == "bounding-box"                   ? SvgNode::Hit::All
                                                                                          : SvgNode::Hit::Painted;
  }

  // What is done to an element as a whole. What it is made of has to be there.
  void finish(SvgNode& n, const ComputedStyle& style, const Room& room) {
    measure(n);
    if (!style.terms) {
      n.opacity = std::clamp(style.opacity, 0.f, 1.f);
      return;
    }
    if (isTransformed(style)) {
      const bool isOfShape = isWord(style, Prop::TransformBox, "fill-box") || isWord(style, Prop::TransformBox, "content-box") ||
                             isWord(style, Prop::TransformBox, "stroke-box") || isWord(style, Prop::TransformBox, "border-box");
      const Rect box = isOfShape ? n.box.value_or(Rect{}) : Rect{0, 0, room.width, room.height};
      n.transform = affineOf(transformOf(style, box)) * n.transform;
      if (!n.transform.isFinite()) n.transform = Affine::scaling(0, 0);
    }
    n.opacity = std::clamp(style.opacity, 0.f, 1.f);
    n.blend = blendModeOf(termsOf(style, Prop::MixBlendMode)[0]);
    n.isIsolated = isWord(style, Prop::Isolation, "isolate");
    n.filter = filterOf(style, room);
    if (n.filter && n.filter->isOfBox && n.box.value_or(Rect{}).empty()) n.filter = nullptr;
    if (!n.filter) n.filters = filtersOf(style, Prop::Filter, 1);
    const Term& clip = termsOf(style, Prop::ClipPath)[0];
    if (clip.is(Term::Kind::Url)) {
      n.clipPath = clipAt(target(clip.text), room);
    } else if (!isInitial(style, Prop::ClipPath)) {
      const Rect box = n.box.value_or(Rect{});
      if (const auto shape = clipShapeOf(style, box, {}, {}, {})) {
        const Rect& r = shape->rect;
        Path path;
        path.addRoundedRect(static_cast<double>(r.x), static_cast<double>(r.y), static_cast<double>(r.w), static_cast<double>(r.h), shape->corners);
        n.clipPath = clipOf(std::move(path), gfx::FillRule::NonZero);
      } else if (const Term* const own = drawnShapeOf(style)) {
        n.clipPath = clipOf(pathOf(*own, box), ruleOf(*own));
      }
    }
    const Term& mask = termsOf(style, Prop::MaskImage)[0];
    if (mask.is(Term::Kind::Url)) n.mask = maskAt(target(mask.text), room);
    measure(n);
  }

  std::shared_ptr<const SvgClip> clipOf(Path path, gfx::FillRule rule) {
    auto out = std::make_shared<SvgClip>();
    auto contents = std::make_shared<SvgNode>();
    SvgNode& n = contents->children.emplace_back();
    n.kind = SvgNode::Kind::Shape;
    n.path = std::move(path);
    n.clipRule = rule;
    n.fill = {SvgPaint::Kind::Color, {}, nullptr};
    measure(n);
    measure(*contents);
    Hasher h;
    add(h, *contents);
    out->contents = std::move(contents);
    out->fingerprint = h.value();
    return out;
  }

  // ---- Elements ----

  bool mayAdd() override { return count_ < kMaxNodes && parts_ < kMaxParts; }
  FontProvider& fonts() override { return s_.fonts; }

  void addChildren(const Element& of, const ComputedStyle& style, const Room& room, std::vector<SvgNode>& out, int depth) {
    if (depth > kMaxDepth) return;
    for (const Element* e = of.firstElementChild(); e; e = e->nextElement()) {
      if (mayAdd()) addElement(*e, style, room, out, depth);
    }
  }

  static bool isForUs(const Element& e) {
    if (const std::string* const l = e.attribute("systemLanguage"); l && toAsciiLower(*l).find("en") == std::string::npos) return false;
    return e.attributeOrEmpty("requiredExtensions").empty();
  }

  void addElement(const Element& e, const ComputedStyle& around, const Room& room, std::vector<SvgNode>& out, int depth) {
    if (e.ns() != dom::Namespace::Svg) return;
    enum class What : uint8_t { Group, Svg, Use, Switch, Text, Image, Shape };
    static const auto* const kinds = new std::unordered_map<Atom, What>{
        {Atom("g"), What::Group}, {Atom("a"), What::Group}, {Atom("svg"), What::Svg}, {Atom("use"), What::Use}, {Atom("switch"), What::Switch},
        {Atom("text"), What::Text}, {Atom("image"), What::Image}, {Atom("path"), What::Shape}, {Atom("rect"), What::Shape}, {Atom("circle"), What::Shape},
        {Atom("ellipse"), What::Shape}, {Atom("line"), What::Shape}, {Atom("polyline"), What::Shape}, {Atom("polygon"), What::Shape}};
    const auto it = kinds->find(e.name());
    if (it == kinds->end() || !isForUs(e)) return;
    ++count_;
    const auto style = styleOf(e, around);
    if (style->display == Display::None) return;
    Room here = room;
    here.style = style.get();
    SvgNode n;
    n.element = owner_ ? owner_ : &e;
    switch (it->second) {
      case What::Group: addChildren(e, *style, here, n.children, depth + 1); break;
      case What::Switch:
        for (const Element* child = e.firstElementChild(); child; child = child->nextElement()) {
          if (child->ns() != dom::Namespace::Svg || !isForUs(*child)) continue;
          addElement(*child, *style, here, n.children, depth + 1);
          break;
        }
        break;
      case What::Svg: addNested(e, *style, here, n, depth, {}, {}); break;
      case What::Use: addUse(e, *style, here, n, depth); break;
      case What::Text: {
        const Room before = std::exchange(textRoom_, here);
        addText(e, style, here, *this, n.children);
        textRoom_ = before;
        if (owner_) {
          for (SvgNode& child : n.children) child.element = owner_;
        }
        count_ += n.children.size();
        std::optional<Rect> all;
        for (SvgNode& child : n.children) {
          measure(child);
          parts_ += child.path.size();
          unite(all, child.box);
        }
        for (SvgNode& child : n.children) child.paintBox = all;
        break;
      }
      case What::Image: addImage(e, *style, here, n); break;
      case What::Shape:
        n.path = pathOf(e, *style, here);
        parts_ += n.path.size();
        lookIn(n, *style, here);
        scaleDashes(e, n.path, n.line);
        if (!n.path.empty()) addMarkers(e, *style, here, n, depth);
        break;
    }
    finish(n, *style, room);
    out.push_back(std::move(n));
  }

  static double lengthOf(const ComputedStyle& s, Prop p, const Room& room, Along along) {
    const Term& t = termsOf(s, p)[0];
    return t.number + static_cast<double>(t.percent) / 100 * basisOf(room, along);
  }
  static double sizeOf(const Length& l, const Room& room, Along along, double otherwise) {
    return l.isAuto || l.intrinsic != Intrinsic::None ? otherwise : static_cast<double>(l.px) + static_cast<double>(l.percent) / 100 * basisOf(room, along);
  }

  static void addEllipse(Path& p, double cx, double cy, double rx, double ry) {
    if (!(rx > 0) || !(ry > 0)) return;
    p.moveTo({cx + rx, cy});
    p.arcTo(rx, ry, 0, false, true, {cx, cy + ry});
    p.arcTo(rx, ry, 0, false, true, {cx - rx, cy});
    p.arcTo(rx, ry, 0, false, true, {cx, cy - ry});
    p.arcTo(rx, ry, 0, false, true, {cx + rx, cy});
    p.close();
  }

 public:
  // Of any of the basic shapes, or a path.
  static Path pathOf(const Element& e, const ComputedStyle& s, const Room& room) {
    Path p;
    const Atom& name = e.name();
    const auto length = [&](std::string_view attribute, Along along) {
      const std::string* const v = e.attribute(attribute);
      return (v ? parseLength(*v, room, basisOf(room, along)) : std::nullopt).value_or(0);
    };
    if (name == "path") {
      const Term& d = termsOf(s, Prop::D)[0];
      return gfx::parsePathData(d.is(Term::Kind::Function) && !d.parts.empty() ? std::string_view(d.parts.back().text) : e.attributeOrEmpty("d"));
    }
    if (name == "circle") {
      const double r = lengthOf(s, Prop::R, room, Along::Both);
      addEllipse(p, lengthOf(s, Prop::Cx, room, Along::X), lengthOf(s, Prop::Cy, room, Along::Y), r, r);
    } else if (name == "ellipse" || name == "rect") {
      const bool noX = isInitial(s, Prop::Rx), noY = isInitial(s, Prop::Ry);
      double rx = noX ? 0 : lengthOf(s, Prop::Rx, room, Along::X), ry = noY ? 0 : lengthOf(s, Prop::Ry, room, Along::Y);
      if (noX) rx = ry;
      if (noY) ry = rx;
      if (name == "ellipse") {
        addEllipse(p, lengthOf(s, Prop::Cx, room, Along::X), lengthOf(s, Prop::Cy, room, Along::Y), rx, ry);
        return p;
      }
      const double x = lengthOf(s, Prop::X, room, Along::X), y = lengthOf(s, Prop::Y, room, Along::Y);
      const double w = sizeOf(s.width, room, Along::X, 0), h = sizeOf(s.height, room, Along::Y, 0);
      if (!(w > 0) || !(h > 0)) return p;
      rx = std::min(rx, w / 2);
      ry = std::min(ry, h / 2);
      if (!(rx > 0) || !(ry > 0)) {
        p.addRect(x, y, w, h);
        return p;
      }
      p.moveTo({x + rx, y});
      p.lineTo({x + w - rx, y});
      p.arcTo(rx, ry, 0, false, true, {x + w, y + ry});
      p.lineTo({x + w, y + h - ry});
      p.arcTo(rx, ry, 0, false, true, {x + w - rx, y + h});
      p.lineTo({x + rx, y + h});
      p.arcTo(rx, ry, 0, false, true, {x, y + h - ry});
      p.lineTo({x, y + ry});
      p.arcTo(rx, ry, 0, false, true, {x + rx, y});
      p.close();
    } else if (name == "line") {
      p.moveTo({length("x1", Along::X), length("y1", Along::Y)});
      p.lineTo({length("x2", Along::X), length("y2", Along::Y)});
    } else if (name == "polyline" || name == "polygon") {
      const std::string text = e.attributeOrEmpty("points");
      const size_t from = text.find_first_not_of(" \t\r\n\f");
      if (from != std::string::npos && text[from] == ',') return p;
      const auto n = numbersOf(text);
      for (size_t i = 0; i + 1 < n.size(); i += 2) i == 0 ? p.moveTo({n[0], n[1]}) : p.lineTo({n[i], n[i + 1]});
      if (name == "polygon" && !p.empty()) p.close();
    }
    return p;
  }

  static SvgOutline outlineOf(const Element& e, const ComputedStyle& style, const Room& room) {
    SvgOutline out;
    out.path = pathOf(e, style, room);
    out.line = lineOf(style, room);
    scaleDashes(e, out.path, out.line);
    bool isClip = false;
    for (const Element* p = e.parentElement(); p && !isClip; p = p->parentElement()) isClip = isSvg(*p, "clipPath");
    if (isWord(style, isClip ? Prop::ClipRule : Prop::FillRule, "evenodd")) out.rule = gfx::FillRule::EvenOdd;
    return out;
  }

 private:
  // The author may have a length of their own for the path.
  static double lengthScale(const Element& e, const Path& p) {
    const std::string* const s = e.attribute("pathLength");
    const auto n = s ? numbersOf(*s) : std::vector<double>();
    return n.empty() || !(n[0] > 0) ? 1 : gfx::PathMeasure(p).length() / n[0];
  }
  static void scaleDashes(const Element& e, const Path& p, gfx::StrokeStyle& line) {
    if (line.dashes.empty()) return;
    const double by = lengthScale(e, p);
    for (double& d : line.dashes) d *= by;
    line.dashOffset *= by;
  }

  std::optional<Path> pathOf(const Element& textPath, double& scale) override {
    const std::string* const href = svgHref(textPath);
    const Element* const e = href ? target(*href) : nullptr;
    if (!e || e->ns() != dom::Namespace::Svg) return std::nullopt;
    const auto style = styleInPlace(*e);
    Room room = textRoom_;
    room.style = style.get();
    Path p = pathOf(*e, *style, room);
    scale = lengthScale(*e, p);
    return p.transformed(affineOf(transformOf(*style, {0, 0, room.width, room.height})));
  }

  // An <svg> or <symbol>, with the size that a <use> may give it.
  void addNested(const Element& e, const ComputedStyle& s, const Room& room, SvgNode& n, int depth, std::optional<double> width, std::optional<double> height) {
    const bool isSymbol = e.name() == "symbol";
    const double x = isSymbol ? 0 : lengthOf(s, Prop::X, room, Along::X), y = isSymbol ? 0 : lengthOf(s, Prop::Y, room, Along::Y);
    const float w = finite(width.value_or(sizeOf(s.width, room, Along::X, basisOf(room, Along::X))));
    const float h = finite(height.value_or(sizeOf(s.height, room, Along::Y, basisOf(room, Along::Y))));
    if (!(w > 0) || !(h > 0)) return;
    SvgNode& outer = n.children.emplace_back();
    outer.transform = Affine::translation(x, y);
    if (s.overflowX != Overflow::Visible) outer.clip = Rect{0, 0, w, h};
    SvgNode& inner = outer.children.emplace_back();
    Room inside = room;
    inside.width = w;
    inside.height = h;
    if (const auto box = viewBoxOf(e)) {
      inner.transform = fitted(*box, w, h, e.attributeOrEmpty("preserveAspectRatio"));
      inside.width = box->w;
      inside.height = box->h;
    }
    addChildren(e, s, inside, inner.children, depth + 1);
    measure(inner);
    measure(outer);
  }

  void addUse(const Element& use, const ComputedStyle& s, const Room& room, SvgNode& n, int depth) {
    const std::string* const href = svgHref(use);
    if (!href || depth > kMaxDepth) return;
    const Element* e = target(*href);
    const ImageProvider::Shapes here = from_;
    if (const size_t hash = href->find('#'); !e && hash != std::string::npos && hash > 0) {
      const ImageProvider::Shapes there = from_.images->shapesAt(*href);
      if (!there.document) return;
      from_ = there;
      e = from_.document->elementById(std::string_view(*href).substr(hash + 1));
    }
    if (e && !e->contains(use)) addUsed(use, *e, s, room, n, depth);
    from_ = here;
  }
  void addUsed(const Element& use, const Element& it, const ComputedStyle& s, const Room& room, SvgNode& n, int depth) {
    const Element* const e = &it;
    const Following f(*this, e);
    if (!f) return;
    const Element* const before = owner_;
    if (!owner_) owner_ = &use;
    SvgNode& moved = n.children.emplace_back();
    moved.transform = Affine::translation(lengthOf(s, Prop::X, room, Along::X), lengthOf(s, Prop::Y, room, Along::Y));
    if (isSvg(*e, "symbol") || isSvg(*e, "svg")) {
      const auto style = styleOf(*e, s);
      const auto given = [&](const Length& l, Along along) { return l.isAuto ? std::nullopt : std::optional(sizeOf(l, room, along, 0)); };
      if (style->display != Display::None || e->name() == "symbol") {
        Room inside = room;
        inside.style = style.get();
        SvgNode one;
        one.element = owner_;
        addNested(*e, *style, inside, one, depth + 1, given(s.width, Along::X), given(s.height, Along::Y));
        finish(one, *style, room);
        moved.children.push_back(std::move(one));
      }
    } else {
      addElement(*e, s, room, moved.children, depth + 1);
    }
    owner_ = before;
    measure(moved);
  }

  void addImage(const Element& e, const ComputedStyle& s, const Room& room, SvgNode& n) {
    const std::string* const href = svgHref(e);
    if (!href || href->empty()) return;
    const ImageProvider::Pixels image = from_.images->pixelsAt(*href, e);
    float iw = image.bitmap ? static_cast<float>(image.bitmap->width()) : image.scalable.width;
    float ih = image.bitmap ? static_cast<float>(image.bitmap->height()) : image.scalable.height;
    if (!(iw > 0) || !(ih > 0)) return;
    const double x = lengthOf(s, Prop::X, room, Along::X), y = lengthOf(s, Prop::Y, room, Along::Y);
    const double ratio = static_cast<double>(iw) / static_cast<double>(ih);
    double w = sizeOf(s.width, room, Along::X, -1), h = sizeOf(s.height, room, Along::Y, -1);
    if (w < 0) w = h < 0 ? static_cast<double>(iw) : h * ratio;
    if (h < 0) h = w / ratio;
    if (!(w > 0) || !(h > 0)) return;
    std::shared_ptr<const SvgPicture> picture;
    if (const auto& scalable = image.scalable.scalable; scalable && !image.bitmap) {
      if (image.scalable.ratio <= 0) {  // it takes any shape
        iw = finite(w);
        ih = finite(h);
      }
      picture = scalable->at(iw, ih);
      if (!picture) return;
      count_ += picture->nodes;
      if (!mayAdd()) return;
    }
    n.children.reserve(1);
    SvgNode& in = n.children.emplace_back();
    in.transform = Affine::translation(x, y);
    in.clip = Rect{0, 0, finite(w), finite(h)};
    in.element = n.element;
    SvgNode& shown = in.children.emplace_back();
    shown.kind = SvgNode::Kind::Image;
    shown.cursor = s.cursor;
    shown.element = n.element;
    shown.isVisible = s.visibility == Visibility::Visible;
    shown.hit = shown.isVisible && !isWord(s, Prop::PointerEvents, "none") ? SvgNode::Hit::All : SvgNode::Hit::None;
    shown.transform = fitted({0, 0, iw, ih}, finite(w), finite(h), e.attributeOrEmpty("preserveAspectRatio"));
    shown.place = {0, 0, iw, ih};
    shown.bitmap = image.bitmap;
    shown.picture = std::move(picture);
    shown.isSmooth = !isWord(s, Prop::ImageRendering, "pixelated") && !isWord(s, Prop::ImageRendering, "crisp-edges") && !isWord(s, Prop::ImageRendering, "optimizespeed");
    measure(shown);
    measure(in);
  }

  // ---- Markers ----

  void addMarkers(const Element& e, const ComputedStyle& s, const Room& room, SvgNode& n, int depth) {
    if (e.name() == "rect" || e.name() == "circle" || e.name() == "ellipse") return;
    const auto at = [&](Prop p) -> const Element* {
      const Term& t = termsOf(s, p)[0];
      const Element* const m = t.is(Term::Kind::Url) ? target(t.text) : nullptr;
      return m && isSvg(*m, "marker") ? m : nullptr;
    };
    const Element* const start = at(Prop::MarkerStart), *const mid = at(Prop::MarkerMid), *const end = at(Prop::MarkerEnd);
    if (!start && !mid && !end) return;
    const auto vertices = verticesOf(n.path);
    if (vertices.empty()) return;
    const SvgNode* const before = std::exchange(context_, &n);
    std::vector<SvgNode> made;
    if (start) addMarker(*start, vertices.front(), true, n, room, made, depth);
    for (size_t i = 1; mid && i + 1 < vertices.size() && mayAdd(); ++i) addMarker(*mid, vertices[i], false, n, room, made, depth);
    if (end) addMarker(*end, vertices.back(), false, n, room, made, depth);
    context_ = before;
    n.children = std::move(made);
  }

  void addMarker(const Element& m, const Vertex& v, bool isStart, const SvgNode& line, const Room& room, std::vector<SvgNode>& out, int depth) {
    const Following f(*this, &m);
    if (!f) return;
    const auto style = styleInPlace(m);
    Room here = room;
    here.style = style.get();
    const auto length = [&](std::string_view name, Along along, double otherwise) {
      const std::string* const s = m.attribute(name);
      return (s ? parseLength(*s, here, basisOf(here, along)) : std::nullopt).value_or(otherwise);
    };
    const float w = finite(length("markerWidth", Along::X, 3)), h = finite(length("markerHeight", Along::Y, 3));
    if (!(w > 0) || !(h > 0)) return;
    const std::string orient = m.attributeOrEmpty("orient");
    double angle = 0;
    if (orient == "auto" || orient == "auto-start-reverse") {
      angle = angleAt(v) + (isStart && orient != "auto" ? std::numbers::pi : 0);
    } else if (const auto n = numbersOf(orient); !n.empty()) {
      angle = n[0] * (orient.ends_with("grad") ? std::numbers::pi / 200 : orient.ends_with("rad") ? 1 : orient.ends_with("turn") ? 2 * std::numbers::pi : std::numbers::pi / 180);
    }
    Affine fit;
    Room inside = here;
    if (const auto box = viewBoxOf(m)) {
      fit = fitted(*box, w, h, m.attributeOrEmpty("preserveAspectRatio"));
      inside.width = box->w;
      inside.height = box->h;
    } else {
      inside.width = w;
      inside.height = h;
    }
    const auto reference = [&](std::string_view name, Along along) {
      const std::string value = m.attributeOrEmpty(name);
      const double size = basisOf(inside, along);
      if (value == "left" || value == "top") return 0.0;
      if (value == "center") return size / 2;
      if (value == "right" || value == "bottom") return size;
      return parseLength(value, inside, size).value_or(0);
    };
    const gfx::Point ref = fit.map({reference("refX", Along::X), reference("refY", Along::Y)});
    const double scale = m.attributeOrEmpty("markerUnits") == "userSpaceOnUse" ? 1 : line.line.width;
    SvgNode outer;
    outer.element = line.element;
    outer.transform = Affine::translation(v.at.x, v.at.y) * Affine::rotation(angle) * Affine::scaling(scale, scale) * Affine::translation(-ref.x, -ref.y);
    if (style->overflowX != Overflow::Visible) outer.clip = Rect{0, 0, w, h};
    SvgNode& inner = outer.children.emplace_back();
    inner.transform = fit;
    const Element* const before = owner_;
    if (!owner_) owner_ = line.element;
    addChildren(m, *style, inside, inner.children, depth + 1);
    owner_ = before;
    measure(inner);
    outer.opacity = std::clamp(style->opacity, 0.f, 1.f);
    measure(outer);
    ++count_;
    out.push_back(std::move(outer));
  }

  // ---- What came out ----

  static void measure(SvgNode& n) {
    n.box = n.ink = std::nullopt;
    if (n.kind == SvgNode::Kind::Shape) {
      n.box = n.textBox ? n.textBox : n.path.bounds();
      n.ink = n.path.bounds();
      if (n.ink && (n.stroke.kind != SvgPaint::Kind::None || n.hit == SvgNode::Hit::Stroke || n.hit == SvgNode::Hit::All) && !n.hasFixedLine) {
        const double reach = n.line.width / 2 * (n.line.join == gfx::StrokeStyle::Join::Miter ? std::max(1.5, n.line.miterLimit) : 1.5);
        n.ink = grown(*n.ink, finite(reach), finite(reach));
      } else if (n.hasFixedLine && n.ink) {
        n.ink = grown(*n.ink, 1e6f, 1e6f);
      }
    } else if (n.kind == SvgNode::Kind::Image) {
      n.box = n.ink = n.place;
    }
    for (const SvgNode& child : n.children) {
      if (child.ink) unite(n.ink, mapped(*child.ink, child.transform));
      // Markers do not count.
      if (n.kind == SvgNode::Kind::Group && child.box) unite(n.box, mapped(*child.box, child.transform));
    }
    if (n.clip) {
      if (n.ink) n.ink = n.ink->intersected(*n.clip);
      if (n.box) n.box = n.box->intersected(*n.clip);
    }
    if (n.ink && n.filter) n.ink = n.filter->areaFor(n.box.value_or(Rect{}));
    if (n.ink) {
      float x = 0, y = 0;
      for (const gfx::Filter& f : n.filters) {
        x += 3 * f.sigma + std::abs(f.dx);
        y += 3 * f.sigma + std::abs(f.dy);
      }
      if (x > 0 || y > 0) n.ink = grown(*n.ink, x, y);
    }
  }

  static void add(Hasher& h, gfx::Color c) { h.add(uint64_t{c.r} | uint64_t{c.g} << 8 | uint64_t{c.b} << 16 | uint64_t{c.a} << 24); }
  static void add(Hasher& h, const SvgPaint& p) {
    h.add(uint64_t{static_cast<uint8_t>(p.kind)});
    add(h, p.color);
    if (p.server) h.add(p.server->fingerprint);
  }
  static void add(Hasher& h, const SvgNode& n) {
    h.add(uint64_t{static_cast<uint8_t>(n.kind)} | uint64_t{static_cast<uint8_t>(n.blend)} << 8 | uint64_t{n.isIsolated} << 16 | uint64_t{n.isVisible} << 17 |
          uint64_t{n.hasFixedLine} << 18 | uint64_t{n.isStrokeFirst} << 19 | uint64_t{n.isSmooth} << 20 | uint64_t{static_cast<uint8_t>(n.fillRule)} << 21 |
          uint64_t{static_cast<uint8_t>(n.clipRule)} << 22 | uint64_t{static_cast<uint8_t>(n.line.cap)} << 24 | uint64_t{static_cast<uint8_t>(n.line.join)} << 28 |
          uint64_t{n.clip.has_value()} << 32 | uint64_t{n.children.size()} << 33);
    h.add(n.transform);
    if (n.clip) h.add(*n.clip);
    h.add(static_cast<double>(n.opacity));
    for (const gfx::Filter& f : n.filters) {
      h.add(uint64_t{static_cast<uint8_t>(f.kind)});
      for (const float v : f.matrix) h.add(static_cast<double>(v));
      for (const float v : {f.sigma, f.dx, f.dy}) h.add(static_cast<double>(v));
      add(h, f.color);
    }
    if (n.clipPath) h.add(n.clipPath->fingerprint);
    if (n.mask) h.add(n.mask->fingerprint);
    if (n.filter) h.add(n.filter->fingerprint);
    if (n.kind == SvgNode::Kind::Shape) {
      h.add(uint64_t{n.path.size()});
      for (const Path::Verb v : n.path.verbs()) h.add(uint64_t{static_cast<uint8_t>(v)});
      for (const gfx::Point& p : n.path.points()) {
        h.add(p.x);
        h.add(p.y);
      }
      add(h, n.fill);
      add(h, n.stroke);
      for (const double d : {static_cast<double>(n.fillOpacity), static_cast<double>(n.strokeOpacity), n.line.width, n.line.miterLimit, n.line.dashOffset}) h.add(d);
      for (const double d : n.line.dashes) h.add(d);
      if (n.paintBox) h.add(*n.paintBox);
    }
    if (n.kind == SvgNode::Kind::Image) {
      h.add(n.place);
      h.add(static_cast<uint64_t>(reinterpret_cast<uintptr_t>(n.bitmap.get())));
      if (n.picture) h.add(n.picture->fingerprint);
    }
    for (const SvgNode& child : n.children) add(h, child);
  }

  const Element& outer_;
  const SvgSources& s_;
  ImageProvider::Shapes from_;  // the document that references are looked up in now
  std::unordered_map<const Element*, std::shared_ptr<const ComputedStyle>> styles_;
  struct Known {
    const Element* element;
    float width, height;  // of what percentages refer to
    std::shared_ptr<const SvgServer> server;
  };
  std::vector<Known> servers_;
  std::vector<const Element*> open_;  // the references that are being followed
  const Element* owner_ = nullptr;    // the <use> that shows what comes now
  const SvgNode* context_ = nullptr;  // the line that markers are for
  Room textRoom_;
  size_t count_ = 0, parts_ = 0;
};

}  // namespace

std::shared_ptr<const SvgPicture> clipPictureOf(const Element& of, const ComputedStyle& style, const Rect& border, const Rect& box, const SvgSources& sources) {
  return Builder(of, style, sources).clip(border, box);
}
std::vector<gfx::Filter> filtersFromSvg(const Element& of, const ComputedStyle& style, const Rect& border, const SvgSources& sources) {
  return Builder(of, style, sources).filters(border);
}
std::shared_ptr<const SvgPicture> maskPictureOf(const Element& of, const ComputedStyle& style, const Rect& border, const SvgSources& sources) {
  return Builder(of, style, sources).mask(border);
}

std::shared_ptr<const SvgPicture> buildSvg(const Element& svg, const ComputedStyle& style, float width, float height, const SvgSources& sources) {
  return Builder(svg, style, sources).run(width, height);
}

SvgOutline outlineOf(const Element& shape, const ComputedStyle& style, float width, float height, const Viewport& viewport) {
  return Builder::outlineOf(shape, style, {width, height, &style, 16, viewport});
}

SvgSize sizeOfSvg(const Element& e) {
  SvgSize out;
  const auto length = [&](std::string_view name) -> std::optional<float> {
    const std::string* const s = e.attribute(name);
    if (!s || s->find('%') != std::string::npos) return std::nullopt;
    const auto l = parseLength(*s, {}, 0);
    return l && *l >= 0 ? std::optional(finite(*l)) : std::nullopt;
  };
  out.width = length("width");
  out.height = length("height");
  if (out.width && out.height) {
    out.ratio = *out.height > 0 ? *out.width / *out.height : 0;
  } else if (const auto box = viewBoxOf(e); box && !box->empty()) {
    out.ratio = box->w / box->h;
  }
  return out;
}

}  // namespace twb::layout
