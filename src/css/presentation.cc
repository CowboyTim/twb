#include "css/presentation.h"

#include <algorithm>
#include <charconv>
#include <cmath>
#include <numbers>
#include <unordered_map>

#include "base/strings.h"
#include "css/selector.h"
#include "css/terms.h"
#include "gfx/path_data.h"

namespace twb::css {
namespace {

using dom::Element;

enum class Tag : uint8_t {
  Other, A, Bdi, Body, Br, Caption, Cell, Col, Font, Heading, Div, Hr, Iframe, Image, Input, Li,
  Marquee, Ol, Pre, Row, RowGroup, Table, Textarea, Ul, Video,
};
Tag tagOf(const Atom& name) {
  static const auto* map = new std::unordered_map<Atom, Tag>{
      {Atom("a"), Tag::A},           {Atom("bdi"), Tag::Bdi},
      {Atom("body"), Tag::Body},     {Atom("br"), Tag::Br},
      {Atom("caption"), Tag::Caption}, {Atom("td"), Tag::Cell},
      {Atom("th"), Tag::Cell},       {Atom("col"), Tag::Col},
      {Atom("colgroup"), Tag::Col},  {Atom("font"), Tag::Font},
      {Atom("h1"), Tag::Heading},    {Atom("h2"), Tag::Heading},
      {Atom("h3"), Tag::Heading},    {Atom("h4"), Tag::Heading},
      {Atom("h5"), Tag::Heading},    {Atom("h6"), Tag::Heading},
      {Atom("p"), Tag::Heading},     {Atom("div"), Tag::Div},
      {Atom("hr"), Tag::Hr},         {Atom("iframe"), Tag::Iframe},
      {Atom("img"), Tag::Image},     {Atom("embed"), Tag::Image},
      {Atom("object"), Tag::Image},  {Atom("applet"), Tag::Image},
      {Atom("input"), Tag::Input},   {Atom("li"), Tag::Li},
      {Atom("marquee"), Tag::Marquee}, {Atom("ol"), Tag::Ol},
      {Atom("pre"), Tag::Pre},       {Atom("tr"), Tag::Row},
      {Atom("thead"), Tag::RowGroup}, {Atom("tbody"), Tag::RowGroup},
      {Atom("tfoot"), Tag::RowGroup}, {Atom("table"), Tag::Table},
      {Atom("textarea"), Tag::Textarea}, {Atom("ul"), Tag::Ul},
      {Atom("video"), Tag::Video}};
  const auto it = map->find(name);
  return it == map->end() ? Tag::Other : it->second;
}

enum class Attr : uint8_t {
  Align, Background, BgColor, CellSpacing, Rules, Border, BorderColor, Clear, Color, Cols, Dir, Face, FrameBorder,
  Height, Hidden, HSpace, LeftMargin, NoShade, NoWrap, Rows, Size, Text, TopMargin, Type, VAlign,
  VSpace, Width, Wrap,
};
std::optional<Attr> attrOf(const Atom& name) {
  static const auto* map = new std::unordered_map<Atom, Attr>{
      {Atom("align"), Attr::Align},           {Atom("background"), Attr::Background},
      {Atom("bgcolor"), Attr::BgColor},       {Atom("border"), Attr::Border},
      {Atom("bordercolor"), Attr::BorderColor}, {Atom("clear"), Attr::Clear},
      {Atom("cellspacing"), Attr::CellSpacing}, {Atom("rules"), Attr::Rules},
      {Atom("color"), Attr::Color},           {Atom("cols"), Attr::Cols},
      {Atom("dir"), Attr::Dir},               {Atom("face"), Attr::Face},
      {Atom("frameborder"), Attr::FrameBorder}, {Atom("height"), Attr::Height},
      {Atom("hidden"), Attr::Hidden},         {Atom("hspace"), Attr::HSpace},
      {Atom("leftmargin"), Attr::LeftMargin}, {Atom("marginwidth"), Attr::LeftMargin},
      {Atom("noshade"), Attr::NoShade},       {Atom("nowrap"), Attr::NoWrap},
      {Atom("rows"), Attr::Rows},             {Atom("size"), Attr::Size},
      {Atom("text"), Attr::Text},             {Atom("topmargin"), Attr::TopMargin},
      {Atom("marginheight"), Attr::TopMargin}, {Atom("type"), Attr::Type},
      {Atom("valign"), Attr::VAlign},         {Atom("vspace"), Attr::VSpace},
      {Atom("width"), Attr::Width},           {Atom("wrap"), Attr::Wrap}};
  const auto it = map->find(name);
  return it == map->end() ? std::nullopt : std::optional(it->second);
}

std::string_view trimmed(std::string_view s) {
  while (!s.empty() && dom::isHtmlSpace(s.front())) s.remove_prefix(1);
  while (!s.empty() && dom::isHtmlSpace(s.back())) s.remove_suffix(1);
  return s;
}

// "Rules for parsing dimension values": trailing garbage is ignored.
std::optional<Value> parseDimension(std::string_view s) {
  s = trimmed(s);
  if (!s.empty() && s[0] == '+') s.remove_prefix(1);
  if (s.empty() || !isAsciiDigit(s[0])) return std::nullopt;
  double v = 0;
  const auto r = std::from_chars(s.data(), s.data() + s.size(), v, std::chars_format::fixed);
  if (r.ec != std::errc()) return std::nullopt;
  const bool percent = r.ptr != s.data() + s.size() && *r.ptr == '%';
  return Value::numeric(v, percent ? Unit::Percent : Unit::Px);
}

std::optional<int> parseInteger(std::string_view s) {
  s = trimmed(s);
  if (!s.empty() && s[0] == '+') s.remove_prefix(1);
  int v = 0;
  const auto r = std::from_chars(s.data(), s.data() + s.size(), v);
  return r.ec == std::errc() ? std::optional(v) : std::nullopt;
}

class Hints {
 public:
  Hints(const Element& e, const UrlResolver& resolve, DeclarationBlock& out)
      : e_(e), resolve_(resolve), out_(out) {}

  void run() {
    if (e_.ns() == dom::Namespace::Svg) return svg();
    if (e_.ns() != dom::Namespace::Html) return;
    tag_ = tagOf(e_.name());
    // What applies without an attribute of the element's own.
    if (tag_ == Tag::Cell) fromTable();
    if (tag_ == Tag::Image || tag_ == Tag::Video) proportions();
    if (tag_ == Tag::Input) inputSize();
    if (tag_ == Tag::Bdi && !e_.hasAttribute("dir")) {
      add(Prop::Direction, Value::ofKeyword(directionality(e_)));
    }
    if (tag_ == Tag::Textarea) {
      if (!e_.hasAttribute("cols")) add(Prop::Width, Value::numeric(20 * kCharWidth, Unit::Em));
      if (!e_.hasAttribute("rows")) add(Prop::Height, Value::numeric(2 * kLine, Unit::Em));
    }
    if (tag_ == Tag::A && e_.hasAttribute("href")) linkColor();
    for (const dom::Attribute& a : e_.attributes()) {
      if (const auto attr = attrOf(a.name)) apply(*attr, a.value);
    }
  }

 private:
  // Rough sizes of a character and a line, as fonts are not known here.
  static constexpr double kCharWidth = 0.55, kLine = 1.2;

  void add(Prop p, Value v) {
    Declaration d;
    d.prop = p;
    d.value = std::move(v);
    out_.add(std::move(d));
  }
  void addToAll(Prop shorthand, const Value& v) {
    for (const Prop p : longhandsOf(shorthand)) add(p, v);
  }

  // ---- SVG ----

  // The property that an attribute of an SVG element stands for.
  static std::optional<Prop> svgProp(const Atom& tag, const Atom& name) {
    static const auto* const everywhere = [] {
      auto* map = new std::unordered_map<Atom, Prop>();
      for (const Prop p : {Prop::AlignmentBaseline, Prop::BaselineShift, Prop::ClipPath, Prop::ClipRule, Prop::Color, Prop::ColorInterpolation,
                           Prop::ColorInterpolationFilters, Prop::Cursor, Prop::Direction, Prop::Display, Prop::DominantBaseline, Prop::Fill, Prop::FillOpacity, Prop::FillRule,
                           Prop::Filter, Prop::FloodColor, Prop::FloodOpacity, Prop::FontFamily, Prop::FontSize, Prop::FontStyle, Prop::FontWeight,
                           Prop::ImageRendering, Prop::LetterSpacing, Prop::LightingColor, Prop::MarkerStart, Prop::MarkerMid, Prop::MarkerEnd, Prop::Mask,
                           Prop::MaskType, Prop::Opacity, Prop::Overflow, Prop::PaintOrder, Prop::PointerEvents, Prop::ShapeRendering, Prop::StopColor,
                           Prop::StopOpacity, Prop::Stroke, Prop::StrokeDasharray, Prop::StrokeDashoffset, Prop::StrokeLinecap, Prop::StrokeLinejoin,
                           Prop::StrokeMiterlimit, Prop::StrokeOpacity, Prop::StrokeWidth, Prop::TextAnchor, Prop::TextDecoration, Prop::TextOverflow,
                           Prop::TextRendering, Prop::TransformOrigin, Prop::VectorEffect, Prop::Visibility, Prop::WhiteSpace, Prop::WordSpacing}) {
        map->emplace(Atom(nameOf(p)), p);
      }
      return map;
    }();
    if (const auto it = everywhere->find(name); it != everywhere->end()) return it->second;
    static const auto* const geometry = new std::unordered_map<Atom, Prop>{
        {Atom("cx"), Prop::Cx}, {Atom("cy"), Prop::Cy}, {Atom("r"), Prop::R}, {Atom("rx"), Prop::Rx}, {Atom("ry"), Prop::Ry},
        {Atom("x"), Prop::X}, {Atom("y"), Prop::Y}, {Atom("width"), Prop::Width}, {Atom("height"), Prop::Height}};
    const auto it = geometry->find(name);
    if (it == geometry->end()) return std::nullopt;
    const bool isRect = tag == "rect", isCircle = tag == "circle", isEllipse = tag == "ellipse";
    const bool isFit = it->second == Prop::Cx || it->second == Prop::Cy   ? isCircle || isEllipse
                       : it->second == Prop::R                            ? isCircle
                       : it->second == Prop::Rx || it->second == Prop::Ry ? isEllipse || isRect
                                                                          : isRect || tag == "svg" || tag == "image" || tag == "use" || tag == "foreignObject";
    return isFit ? std::optional(it->second) : std::nullopt;
  }

  void svg() {
    // Points of SVG are not those of a box, so its own is not what things turn around.
    static const Value kCorner = [] {
      Term place;
      place.kind = Term::Kind::Position;
      place.parts = {Term::length(0), Term::length(0)};
      return valueOf({place});
    }();
    const Element* const parent = e_.parentElement();
    if (parent && parent->ns() == dom::Namespace::Svg && parent->name() != "foreignObject") add(Prop::TransformOrigin, kCorner);
    for (const dom::Attribute& a : e_.attributes()) {
      if (a.name == "transform") {
        if (auto t = parseSvgTransform(a.value); t && !t->empty()) add(Prop::Transform, valueOf(std::move(*t)));
      } else if (a.name == "fill" && (e_.name() == "set" || e_.name().str().starts_with("animate"))) {
        continue;  // there it says what remains after the animation
      } else if (const auto p = svgProp(e_.name(), a.name)) {
        parse(*p, a.value, true);
      }
    }
  }
  bool isImageLike() const {
    if (tag_ == Tag::Image || tag_ == Tag::Iframe || tag_ == Tag::Marquee) return true;
    const std::string* type = tag_ == Tag::Input ? e_.attribute("type") : nullptr;
    return type && equalsIgnoreAsciiCase(*type, "image");
  }

  const Element* table() const {
    const Element* p = e_.parentElement();
    for (int i = 0; p && i < 3; ++i, p = p->parentElement()) {
      if (p->isHtml("table")) return p;
    }
    return nullptr;
  }

  // Attributes of a table that affect its cells.
  void fromTable() {
    const Element* t = table();
    if (!t) return;
    if (const std::string* v = t->attribute("cellpadding")) {
      if (const auto d = parseDimension(*v); d && d->unit == Unit::Px) addToAll(Prop::Padding, *d);
    }
    if (const std::string* v = t->attribute("border"); v && parseInteger(*v).value_or(1) != 0) {
      addToAll(Prop::BorderWidth, Value::numeric(1, Unit::Px));
      addToAll(Prop::BorderStyle, Value::ofKeyword(BorderStyle::Inset));
      const std::string* color = t->attribute("bordercolor");
      const auto parsed = color ? parseLegacyColor(*color) : std::nullopt;
      addToAll(Prop::BorderColor, Value::ofColor(parsed.value_or(gfx::Color::rgb(0x808080))));
    }
  }

  // So that an image already takes the right place before it is loaded.
  void proportions() {
    const std::string* width = e_.attribute("width");
    const std::string* height = e_.attribute("height");
    const auto w = width ? parseDimension(*width) : std::nullopt, h = height ? parseDimension(*height) : std::nullopt;
    if (!w || !h || w->unit != Unit::Px || h->unit != Unit::Px) return;
    auto data = std::make_shared<ValueData>();
    data->numbers = {w->number, h->number};
    Value v = Value::ofKeyword(uint8_t{1});  // auto, too
    v.kind = Value::Kind::Data;
    v.data = std::move(data);
    add(Prop::AspectRatio, std::move(v));
  }

  void inputSize() {
    const std::string* type = e_.attribute("type");
    if (type) {
      for (const std::string_view t : {"checkbox", "radio", "button", "submit", "reset", "image",
                                       "file", "color", "range", "hidden"}) {
        if (equalsIgnoreAsciiCase(*type, t)) return;
      }
    }
    const std::string* size = e_.attribute("size");
    const int chars = size ? parseInteger(*size).value_or(20) : 20;
    add(Prop::Width, Value::numeric((chars > 0 ? chars : 20) * kCharWidth, Unit::Em));
  }

  void linkColor() {
    const Element* body = e_.document().body();
    const std::string* link = body ? body->attribute("link") : nullptr;
    if (const auto c = link ? parseLegacyColor(*link) : std::nullopt) {
      add(Prop::Color, Value::ofColor(*c));
    }
  }

  void align(std::string_view value) {
    const auto is = [&](std::string_view s) { return equalsIgnoreAsciiCase(value, s); };
    if (tag_ == Tag::Table) {
      if (is("left")) add(Prop::Float, Value::ofKeyword(Float::Left));
      if (is("right")) add(Prop::Float, Value::ofKeyword(Float::Right));
      if (is("center")) {
        add(Prop::MarginLeft, Value());
        add(Prop::MarginRight, Value());
      }
      return;
    }
    if (tag_ == Tag::Hr) {
      const Value zero = Value::numeric(0, Unit::Px);
      if (is("left")) add(Prop::MarginLeft, zero);
      if (is("right")) add(Prop::MarginRight, zero);
      return;
    }
    if (isImageLike()) {
      if (is("left")) add(Prop::Float, Value::ofKeyword(Float::Left));
      if (is("right")) add(Prop::Float, Value::ofKeyword(Float::Right));
      const auto vertical = [&](VerticalAlign v) { add(Prop::VerticalAlign, Value::ofKeyword(v)); };
      if (is("top")) vertical(VerticalAlign::Top);
      if (is("texttop")) vertical(VerticalAlign::TextTop);
      if (is("middle") || is("absmiddle") || is("abscenter") || is("center")) {
        vertical(VerticalAlign::Middle);
      }
      if (is("absbottom")) vertical(VerticalAlign::Bottom);
      if (is("bottom") || is("baseline")) vertical(VerticalAlign::Baseline);
      return;
    }
    if (tag_ != Tag::Div && tag_ != Tag::Heading && tag_ != Tag::Caption && tag_ != Tag::Cell &&
        tag_ != Tag::Row && tag_ != Tag::RowGroup) {
      return;
    }
    // Except in headings and paragraphs, blocks inside are aligned as well.
    std::string keyword = toAsciiLower(value);
    if (keyword == "middle") keyword = "center";
    if (keyword != "left" && keyword != "right" && keyword != "center" && keyword != "justify") {
      return;
    }
    if (tag_ != Tag::Heading && keyword != "justify") keyword.insert(0, "-webkit-");
    parse(Prop::TextAlign, keyword);
  }

  void parse(Prop p, std::string_view css, bool isSvg = false) {
    const TokenList tokens = tokenize(css);
    ParseContext context;
    context.allowsUnitless = isSvg;
    context.resolve = &resolve_;
    std::vector<Declaration> parsed;
    if (!parseValue(p, tokens.tokens, context, parsed)) return;
    for (Declaration& d : parsed) out_.add(std::move(d));
  }

  void listType(const std::string& value) {
    const auto set = [&](ListStyleType t) { add(Prop::ListStyleType, Value::ofKeyword(t)); };
    if (tag_ != Tag::Ul) {
      if (value == "1") set(ListStyleType::Decimal);
      if (value == "a") set(ListStyleType::LowerAlpha);
      if (value == "A") set(ListStyleType::UpperAlpha);
      if (value == "i") set(ListStyleType::LowerRoman);
      if (value == "I") set(ListStyleType::UpperRoman);
    }
    if (tag_ != Tag::Ol) {
      if (equalsIgnoreAsciiCase(value, "none")) set(ListStyleType::None);
      if (equalsIgnoreAsciiCase(value, "disc")) set(ListStyleType::Disc);
      if (equalsIgnoreAsciiCase(value, "circle")) set(ListStyleType::Circle);
      if (equalsIgnoreAsciiCase(value, "square")) set(ListStyleType::Square);
    }
  }

  void fontSize(std::string_view value) {
    value = trimmed(value);
    const bool relative = !value.empty() && (value[0] == '+' || value[0] == '-');
    const auto n = parseInteger(value);
    if (!n) return;
    const int size = std::clamp(relative ? 3 + std::clamp(*n, -10, 10) : *n, 1, 7);
    // 1 is x-small, 3 is medium.
    add(Prop::FontSize, Value::ofKeyword(static_cast<uint8_t>(size)));
  }

  void apply(Attr attr, const std::string& value) {
    const auto dimension = [&](Prop p) {
      if (const auto d = parseDimension(value)) add(p, *d);
    };
    // Zero counts as absent for tables and their parts.
    const auto nonZero = [&](Prop p) {
      if (const auto d = parseDimension(value); d && d->number > 0) add(p, *d);
    };
    const auto color = [&](Prop p) {
      if (const auto c = parseLegacyColor(value)) add(p, Value::ofColor(*c));
    };
    const bool tablePart =
        tag_ == Tag::Table || tag_ == Tag::Cell || tag_ == Tag::Row || tag_ == Tag::RowGroup;
    switch (attr) {
      case Attr::Align: return align(trimmed(value));
      case Attr::Background:
        if ((tablePart || tag_ == Tag::Body) && !trimmed(value).empty() && resolve_) {
          std::string url = resolve_(trimmed(value));
          if (url.empty()) return;
          Term image = Term::word(url);
          image.kind = Term::Kind::Url;
          add(Prop::BackgroundImage, valueOf({std::move(image)}));
        }
        return;
      case Attr::BgColor:
        if (tablePart || tag_ == Tag::Body || tag_ == Tag::Marquee) color(Prop::BackgroundColor);
        return;
      case Attr::Border:
        if (tag_ == Tag::Table) {
          const int width = std::clamp(parseInteger(value).value_or(1), 0, 1000);
          if (width == 0) return;
          addToAll(Prop::BorderWidth, Value::numeric(width, Unit::Px));
          addToAll(Prop::BorderStyle, Value::ofKeyword(BorderStyle::Outset));
          if (!e_.hasAttribute("bordercolor")) {
            addToAll(Prop::BorderColor, Value::ofColor(gfx::Color::rgb(0x808080)));
          }
        } else if (isImageLike() && tag_ != Tag::Marquee) {
          const auto width = parseInteger(value);
          if (!width || *width <= 0) return;
          addToAll(Prop::BorderWidth, Value::numeric(*width, Unit::Px));
          addToAll(Prop::BorderStyle, Value::ofKeyword(BorderStyle::Solid));
        }
        return;
      case Attr::CellSpacing:
        if (const auto d = parseDimension(value); d && tag_ == Tag::Table && d->unit == Unit::Px) {
          addToAll(Prop::BorderSpacing, *d);
        }
        return;
      case Attr::Rules:
        if (tag_ == Tag::Table && !value.empty()) add(Prop::BorderCollapse, Value::ofKeyword(BorderCollapse::Collapse));
        return;
      case Attr::BorderColor:
        if (tag_ == Tag::Table) {
          if (const auto c = parseLegacyColor(value)) {
            addToAll(Prop::BorderColor, Value::ofColor(*c));
          }
        }
        return;
      case Attr::Clear:
        if (tag_ == Tag::Br) {
          parse(Prop::Clear, equalsIgnoreAsciiCase(trimmed(value), "all") ? "both" : value);
        }
        return;
      case Attr::Color:
        if (tag_ == Tag::Font) color(Prop::Color);
        if (tag_ == Tag::Hr) {
          color(Prop::Color);
          addToAll(Prop::BorderStyle, Value::ofKeyword(BorderStyle::Solid));
        }
        return;
      case Attr::Cols:
        if (tag_ == Tag::Textarea) {
          const int n = parseInteger(value).value_or(20);
          add(Prop::Width, Value::numeric((n > 0 ? n : 20) * kCharWidth, Unit::Em));
        }
        return;
      case Attr::Rows:
        if (tag_ == Tag::Textarea) {
          const int n = parseInteger(value).value_or(2);
          add(Prop::Height, Value::numeric((n > 0 ? n : 2) * kLine, Unit::Em));
        }
        return;
      case Attr::Dir:
        if (equalsIgnoreAsciiCase(value, "ltr") || equalsIgnoreAsciiCase(value, "rtl") ||
            equalsIgnoreAsciiCase(value, "auto")) {
          add(Prop::Direction, Value::ofKeyword(directionality(e_)));
        }
        return;
      case Attr::Face:
        if (tag_ == Tag::Font) parse(Prop::FontFamily, value);
        return;
      case Attr::FrameBorder:
        if (tag_ == Tag::Iframe && (value == "0" || equalsIgnoreAsciiCase(value, "no"))) {
          addToAll(Prop::BorderStyle, Value::ofKeyword(BorderStyle::None));
        }
        return;
      case Attr::Hidden: add(Prop::Display, Value::ofKeyword(Display::None)); return;
      case Attr::HSpace:
        if (isImageLike()) {
          dimension(Prop::MarginLeft);
          dimension(Prop::MarginRight);
        }
        return;
      case Attr::VSpace:
        if (isImageLike()) {
          dimension(Prop::MarginTop);
          dimension(Prop::MarginBottom);
        }
        return;
      case Attr::LeftMargin:
        if (tag_ == Tag::Body) {
          dimension(Prop::MarginLeft);
          dimension(Prop::MarginRight);
        }
        return;
      case Attr::TopMargin:
        if (tag_ == Tag::Body) {
          dimension(Prop::MarginTop);
          dimension(Prop::MarginBottom);
        }
        return;
      case Attr::NoShade:
        if (tag_ == Tag::Hr) {
          addToAll(Prop::BorderStyle, Value::ofKeyword(BorderStyle::Solid));
        }
        return;
      case Attr::NoWrap:
        if (tag_ == Tag::Cell) add(Prop::WhiteSpace, Value::ofKeyword(WhiteSpace::Nowrap));
        return;
      case Attr::Size:
        if (tag_ == Tag::Font) fontSize(value);
        if (tag_ == Tag::Hr) {
          const int size = std::clamp(parseInteger(value).value_or(0), 0, 10000);
          if (size == 1) add(Prop::BorderBottomWidth, Value::numeric(0, Unit::Px));
          if (size > 1) add(Prop::Height, Value::numeric(size - 2, Unit::Px));
        }
        return;
      case Attr::Text:
        if (tag_ == Tag::Body) color(Prop::Color);
        return;
      case Attr::Type:
        if (tag_ == Tag::Ul || tag_ == Tag::Ol || tag_ == Tag::Li) listType(value);
        return;
      case Attr::VAlign:
        if (tag_ == Tag::Cell || tag_ == Tag::Row || tag_ == Tag::RowGroup) {
          for (const std::string_view v : {"top", "middle", "bottom", "baseline"}) {
            if (equalsIgnoreAsciiCase(trimmed(value), v)) parse(Prop::VerticalAlign, v);
          }
        }
        return;
      case Attr::Width:
        if (tag_ == Tag::Table || tag_ == Tag::Cell || tag_ == Tag::Col) nonZero(Prop::Width);
        if (tag_ == Tag::Hr || tag_ == Tag::Video || isImageLike()) dimension(Prop::Width);
        return;
      case Attr::Height:
        if (tablePart) nonZero(Prop::Height);
        if (tag_ == Tag::Video || isImageLike()) dimension(Prop::Height);
        return;
      case Attr::Wrap:
        if (tag_ == Tag::Pre) add(Prop::WhiteSpace, Value::ofKeyword(WhiteSpace::PreWrap));
        if (tag_ == Tag::Textarea && equalsIgnoreAsciiCase(value, "off")) {
          add(Prop::WhiteSpace, Value::ofKeyword(WhiteSpace::Pre));
        }
        return;
    }
  }

  const Element& e_;
  const UrlResolver& resolve_;
  DeclarationBlock& out_;
  Tag tag_ = Tag::Other;
};

}  // namespace

std::optional<std::vector<SvgFunction>> readSvgTransform(std::string_view s) {
  using Kind = SvgFunction::Kind;
  gfx::NumberReader r(s);
  std::vector<SvgFunction> out;
  for (r.skipSpace(); !r.atEnd(); r.skipSpace()) {
    std::string name;
    while (isAsciiAlnum(r.peek())) {
      name += r.peek();
      r.skip();
    }
    while (dom::isHtmlSpace(r.peek())) r.skip();
    if (r.peek() != '(') return std::nullopt;
    r.skip();
    std::vector<double> n;
    for (r.skipSpace(); !r.atEnd() && r.peek() != ')'; r.skipSpace()) {
      const auto one = r.number();
      if (!one || n.size() == 6) return std::nullopt;
      n.push_back(std::clamp(*one, -1e12, 1e12));
    }
    if (r.atEnd() || n.empty()) return std::nullopt;
    r.skip();
    if (name == "matrix" && n.size() == 6) {
      out.push_back({Kind::Matrix, n});
    } else if (name == "translate" && n.size() <= 2) {
      out.push_back({Kind::Translate, {n[0], n.size() > 1 ? n[1] : 0}});
    } else if (name == "scale" && n.size() <= 2) {
      out.push_back({Kind::Scale, {n[0], n.back()}});
    } else if (name == "rotate" && (n.size() == 1 || n.size() == 3)) {
      out.push_back({Kind::Rotate, n});
    } else if ((name == "skewX" || name == "skewY") && n.size() == 1) {
      out.push_back({name == "skewX" ? Kind::SkewX : Kind::SkewY, n});
    } else {
      return std::nullopt;
    }
  }
  return out;
}

gfx::Affine SvgFunction::matrix() const {
  using gfx::Affine;
  constexpr double kRadians = std::numbers::pi / 180;
  const auto& n = numbers;
  switch (kind) {
    case Kind::Matrix: return {n[0], n[1], n[2], n[3], n[4], n[5]};
    case Kind::Translate: return Affine::translation(n[0], n[1]);
    case Kind::Scale: return Affine::scaling(n[0], n[1]);
    case Kind::SkewX: return {1, 0, std::tan(n[0] * kRadians), 1, 0, 0};
    case Kind::SkewY: return {1, std::tan(n[0] * kRadians), 0, 1, 0, 0};
    case Kind::Rotate: break;
  }
  const Affine turn = Affine::rotation(n[0] * kRadians);
  return n.size() < 3 ? turn : Affine::translation(n[1], n[2]) * turn * Affine::translation(-n[1], -n[2]);
}

std::optional<std::vector<Term>> parseSvgTransform(std::string_view s) {
  using Kind = SvgFunction::Kind;
  const auto functions = readSvgTransform(s);
  if (!functions) return std::nullopt;
  Terms out;
  const auto function = [&](std::string_view name, std::initializer_list<Term> parts) {
    Term f = Term::word(name);
    f.kind = Term::Kind::Function;
    for (const Term& p : parts) {
      if (!f.parts.empty()) f.parts.push_back(Term::comma());
      f.parts.push_back(p);
    }
    out.push_back(std::move(f));
  };
  const auto angle = [](double degrees) { return Term::numeric(Term::Kind::Angle, degrees, Unit::Deg); };
  const auto number = [](double v) { return Term::numeric(Term::Kind::Number, v); };
  for (const SvgFunction& f : *functions) {
    const auto& n = f.numbers;
    switch (f.kind) {
      case Kind::Matrix: function("matrix", {number(n[0]), number(n[1]), number(n[2]), number(n[3]), number(n[4]), number(n[5])}); break;
      case Kind::Translate: function("translate", {Term::length(n[0]), Term::length(n[1])}); break;
      case Kind::Scale: function("scale", {number(n[0]), number(n[1])}); break;
      case Kind::SkewX: function("skewX", {angle(n[0])}); break;
      case Kind::SkewY: function("skewY", {angle(n[0])}); break;
      case Kind::Rotate:
        if (n.size() == 3) function("translate", {Term::length(n[1]), Term::length(n[2])});
        function("rotate", {angle(n[0])});
        if (n.size() == 3) function("translate", {Term::length(-n[1]), Term::length(-n[2])});
        break;
    }
  }
  return out;
}

namespace {

int hexDigit(char c) {
  if (isAsciiDigit(c)) return c - '0';
  c = asciiLower(c);
  return c >= 'a' && c <= 'f' ? c - 'a' + 10 : -1;
}

}  // namespace

std::optional<gfx::Color> parseLegacyColor(std::string_view s) {
  s = trimmed(s);
  if (s.empty() || equalsIgnoreAsciiCase(s, "transparent")) return std::nullopt;
  if (const auto named = namedColor(s)) return named;
  if (s.size() == 4 && s[0] == '#') {
    const int r = hexDigit(s[1]), g = hexDigit(s[2]), b = hexDigit(s[3]);
    if (r >= 0 && g >= 0 && b >= 0) {
      return gfx::Color{static_cast<uint8_t>(r * 17), static_cast<uint8_t>(g * 17),
                        static_cast<uint8_t>(b * 17), 255};
    }
  }
  if (s[0] == '#') s.remove_prefix(1);
  // One digit per UTF-16 code unit; whatever is not a digit counts as zero.
  std::string digits;
  for (size_t i = 0; i < s.size() && digits.size() < 128; ++i) {
    const auto c = static_cast<unsigned char>(s[i]);
    if (c >= 0x80 && c < 0xc0) continue;
    digits += hexDigit(s[i]) >= 0 ? s[i] : '0';
    if (c >= 0xf0) digits += '0';
  }
  while (digits.empty() || digits.size() % 3) digits += '0';
  size_t length = digits.size() / 3;
  std::string_view parts[3];
  for (size_t i = 0; i < 3; ++i) parts[i] = std::string_view(digits).substr(i * length, length);
  if (length > 8) {
    for (auto& p : parts) p.remove_prefix(length - 8);
    length = 8;
  }
  while (length > 2 && parts[0][0] == '0' && parts[1][0] == '0' && parts[2][0] == '0') {
    for (auto& p : parts) p.remove_prefix(1);
    --length;
  }
  uint8_t v[3];
  for (size_t i = 0; i < 3; ++i) {
    int n = 0;
    for (const char c : parts[i].substr(0, 2)) n = n * 16 + hexDigit(c);
    v[i] = static_cast<uint8_t>(n);
  }
  return gfx::Color{v[0], v[1], v[2], 255};
}

void addPresentationalHints(const Element& element, const UrlResolver& resolve,
                            DeclarationBlock& out) {
  Hints(element, resolve, out).run();
}

}  // namespace twb::css
