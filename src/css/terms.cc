#include "css/terms.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <deque>
#include <unordered_map>

#include "base/log.h"
#include "base/strings.h"
#include "css/properties.h"
#include "css/serialize.h"

namespace twb::css {
namespace {

constexpr size_t kMaxTerms = 20'000;

// ---- What properties consist of ----

struct Spec {
  Prop prop;
  std::string_view grammar;
  std::string_view initial;
  bool isList = false;  // the grammar is for one of several values
};
constexpr bool kList = true;

constexpr Spec kSpecs[] = {
    {Prop::BackgroundImage, "none | <image>", "none", kList},
    {Prop::BackgroundPositionX, "<position-x>", "0%", kList},
    {Prop::BackgroundPositionY, "<position-y>", "0%", kList},
    {Prop::BackgroundSize, "<bg-size>", "auto", kList},
    {Prop::BackgroundRepeat, "<bg-repeat>", "repeat", kList},
    {Prop::BackgroundAttachment, "scroll | fixed | local", "scroll", kList},
    {Prop::BackgroundOrigin, "<box>", "padding-box", kList},
    {Prop::BackgroundClip, "<box> | text", "border-box", kList},
    {Prop::BackgroundBlendMode, "<blend-mode>", "normal", kList},
    {Prop::MaskImage, "none | <image>", "none", kList},
    {Prop::MaskPosition, "<position>", "0% 0%", kList},
    {Prop::MaskSize, "<bg-size>", "auto", kList},
    {Prop::MaskRepeat, "<bg-repeat>", "repeat", kList},
    {Prop::MaskOrigin, "<geometry-box>", "border-box", kList},
    {Prop::MaskClip, "<geometry-box> | no-clip", "border-box", kList},
    {Prop::MaskComposite, "add | subtract | intersect | exclude", "add", kList},
    {Prop::MaskMode, "alpha | luminance | match-source", "match-source", kList},
    {Prop::BoxShadow, "none | [ <color>? && [ <length>{2} <length+>? <length>? ] && inset? ]#", "none"},
    {Prop::TextShadow, "none | [ <color>? && [ <length>{2} <length+>? ] ]#", "none"},
    {Prop::Filter, "none | <filter>+", "none"},
    {Prop::BackdropFilter, "none | <filter>+", "none"},
    {Prop::MixBlendMode, "<blend-mode> | plus-lighter", "normal"},
    {Prop::Isolation, "auto | isolate", "auto"},
    {Prop::Transform, "none | <transform>+", "none"},
    {Prop::TransformOrigin, "<origin>", "50% 50%"},
    {Prop::TransformBox, "content-box | border-box | fill-box | stroke-box | view-box", "view-box"},
    {Prop::TransformStyle, "flat | preserve-3d", "flat"},
    {Prop::BackfaceVisibility, "visible | hidden", "visible"},
    {Prop::Perspective, "none | <length+>", "none"},
    {Prop::PerspectiveOrigin, "<position>", "50% 50%"},
    {Prop::Translate, "none | <lp> [ <lp> <length>? ]?", "none"},
    {Prop::Rotate, "none | [ x | y | z | <number>{3} ] && <angle> | <angle>", "none"},
    {Prop::Scale, "none | [ <number> | <percentage> ]{1,3}", "none"},
    {Prop::ClipPath, "none | <url> | [ <basic-shape> || <geometry-box> ]", "none"},
    {Prop::ObjectFit, "fill | contain | cover | none | scale-down", "fill"},
    {Prop::ObjectPosition, "<position>", "50% 50%"},
    {Prop::ImageRendering, "auto | smooth | high-quality | crisp-edges | pixelated", "auto"},
    {Prop::BorderImageSource, "none | <image>", "none"},
    {Prop::BorderImageSlice, "[ <number+> | <percentage+> ]{1,4} && fill?", "100%"},
    {Prop::BorderImageWidth, "[ <number+> | <lp+> | auto ]{1,4}", "1"},
    {Prop::BorderImageOutset, "[ <number+> | <length+> ]{1,4}", "0"},
    {Prop::BorderImageRepeat, "[ stretch | repeat | round | space ]{1,2}", "stretch"},
    {Prop::RadiusTopLeft, "<lp+>{1,2}", "0px"},
    {Prop::RadiusTopRight, "<lp+>{1,2}", "0px"},
    {Prop::RadiusBottomRight, "<lp+>{1,2}", "0px"},
    {Prop::RadiusBottomLeft, "<lp+>{1,2}", "0px"},
    {Prop::OutlineWidth, "<line-width>", "medium"},
    {Prop::OutlineStyle, "auto | none | <line-style>", "none"},
    {Prop::OutlineColor, "auto | invert | <color>", "auto"},
    {Prop::OutlineOffset, "<length>", "0px"},
    {Prop::TextDecorationStyle, "solid | double | dotted | dashed | wavy", "solid"},
    {Prop::TextDecorationThickness, "auto | from-font | <lp>", "auto"},
    {Prop::TextUnderlineOffset, "auto | <lp>", "auto"},
    {Prop::TextOverflow, "[ clip | ellipsis | <string> ]{1,2}", "clip"},
    {Prop::LineClamp, "none | <integer>", "none"},
    {Prop::PointerEvents, "auto | none | visiblePainted | visibleFill | visibleStroke | visible | painted | fill | stroke | bounding-box | all", "auto"},
    {Prop::UserSelect, "auto | none | text | contain | all", "auto"},
    {Prop::ScrollBehavior, "auto | smooth", "auto"},
    {Prop::ScrollbarWidth, "auto | thin | none", "auto"},
    {Prop::OverscrollBehaviorX, "auto | contain | none", "auto"},
    {Prop::OverscrollBehaviorY, "auto | contain | none", "auto"},
    {Prop::WillChange, "auto | <ident>#", "auto"},
    {Prop::CounterReset, "none | [ <ident> <integer>? ]+", "none"},
    {Prop::CounterIncrement, "none | [ <ident> <integer>? ]+", "none"},
    {Prop::CounterSet, "none | [ <ident> <integer>? ]+", "none"},
    {Prop::ListStyleImage, "none | <image>", "none"},
    {Prop::CaretColor, "auto | <color>", "auto"},
    {Prop::TextFillColor, "<color>", "currentcolor"},
    {Prop::AccentColor, "auto | <color>", "auto"},
    {Prop::Fill, "<paint>", "black"},
    {Prop::FillOpacity, "<number> | <percentage>", "1"},
    {Prop::FillRule, "nonzero | evenodd", "nonzero"},
    {Prop::ClipRule, "nonzero | evenodd", "nonzero"},
    {Prop::Stroke, "<paint>", "none"},
    {Prop::StrokeWidth, "<svg-length+>", "1px"},
    {Prop::StrokeLinecap, "butt | round | square", "butt"},
    {Prop::StrokeLinejoin, "miter-clip | miter | round | bevel | arcs", "miter"},
    {Prop::StrokeMiterlimit, "<number+>", "4"},
    {Prop::StrokeDasharray, "none | <svg-length+> [ [ , ]? <svg-length+> ]+ | <svg-length+>", "none"},
    {Prop::StrokeDashoffset, "<svg-length>", "0px"},
    {Prop::StrokeOpacity, "<number> | <percentage>", "1"},
    {Prop::PaintOrder, "normal | [ fill || stroke || markers ]", "normal"},
    {Prop::MarkerStart, "none | <url>", "none"},
    {Prop::MarkerMid, "none | <url>", "none"},
    {Prop::MarkerEnd, "none | <url>", "none"},
    {Prop::TextAnchor, "start | middle | end", "start"},
    {Prop::DominantBaseline, "auto | alphabetic | ideographic | middle | central | mathematical | hanging | text-bottom | text-top | <old-baseline>", "auto"},
    {Prop::ShapeRendering, "auto | optimizeSpeed | crispEdges | geometricPrecision", "auto"},
    {Prop::TextRendering, "auto | optimizeSpeed | optimizeLegibility | geometricPrecision", "auto"},
    {Prop::ColorInterpolation, "auto | sRGB | linearRGB", "sRGB"},
    {Prop::ColorInterpolationFilters, "auto | sRGB | linearRGB", "linearRGB"},
    {Prop::VectorEffect, "none | non-scaling-stroke | non-scaling-size | non-rotation | fixed-position", "none"},
    {Prop::StopColor, "<color>", "black"},
    {Prop::StopOpacity, "<number> | <percentage>", "1"},
    {Prop::FloodColor, "<color>", "black"},
    {Prop::FloodOpacity, "<number> | <percentage>", "1"},
    {Prop::LightingColor, "<color>", "white"},
    {Prop::AlignmentBaseline, "auto | baseline | alphabetic | ideographic | middle | central | mathematical | hanging | text-bottom | text-top | <old-baseline>", "auto"},
    {Prop::BaselineShift, "baseline | sub | super | <svg-length>", "0px"},
    {Prop::MaskType, "luminance | alpha", "luminance"},
    {Prop::Cx, "<lp>", "0px"},
    {Prop::Cy, "<lp>", "0px"},
    {Prop::R, "<lp+>", "0px"},
    {Prop::X, "<lp>", "0px"},
    {Prop::Y, "<lp>", "0px"},
    {Prop::Rx, "auto | <lp+>", "auto"},
    {Prop::Ry, "auto | <lp+>", "auto"},
    {Prop::D, "none | path( <string> )", "none"},
    {Prop::TransitionProperty, "none | <property>#", "all"},
    {Prop::TransitionDuration, "<time+>", "0s", kList},
    {Prop::TransitionTimingFunction, "<easing>", "ease", kList},
    {Prop::TransitionDelay, "<time>", "0s", kList},
    {Prop::TransitionBehavior, "normal | allow-discrete", "normal", kList},
    {Prop::AnimationName, "none | <string> | <ident>", "none", kList},
    {Prop::AnimationDuration, "auto | <time+>", "0s", kList},
    {Prop::AnimationTimingFunction, "<easing>", "ease", kList},
    {Prop::AnimationDelay, "<time>", "0s", kList},
    {Prop::AnimationIterationCount, "infinite | <number+>", "1", kList},
    {Prop::AnimationDirection, "normal | reverse | alternate | alternate-reverse", "normal", kList},
    {Prop::AnimationFillMode, "none | forwards | backwards | both", "none", kList},
    {Prop::AnimationPlayState, "running | paused", "running", kList},
    {Prop::AnimationComposition, "replace | add | accumulate", "replace", kList},
};

// Things that are used above and below.
constexpr std::pair<std::string_view, std::string_view> kProductions[] = {
    {"box", "border-box | padding-box | content-box"},
    {"geometry-box", "border-box | padding-box | content-box | margin-box | fill-box | stroke-box | view-box"},
    {"bg-size", "cover | contain | [ <lp+> | auto ]{1,2}"},
    {"bg-repeat", "repeat-x | repeat-y | [ repeat | space | round | no-repeat ]{1,2}"},
    {"line-width", "thin | medium | thick | <length+>"},
    {"line-style", "none | solid | dashed | dotted | double | groove | ridge | inset | outset"},
    {"blend-mode",
     "normal | multiply | screen | overlay | darken | lighten | color-dodge | color-burn | hard-light | soft-light | "
     "difference | exclusion | hue | saturation | color | luminosity"},
    {"position-x", "center | [ left | right | x-start | x-end ] <lp>? | <lp>"},
    {"position-y", "center | [ top | bottom | y-start | y-end ] <lp>? | <lp>"},
    // The order of a colour space and the rest is free, but the space comes last.
    {"space", "in <ident> [ [ shorter | longer | increasing | decreasing ] hue ]?"},
    {"stops", "[ <color> <lp>{0,2} | <lp> <color> | <lp> ]#"},
    {"turns", "[ <color> <turn>{0,2} | <turn> <color> | <turn> ]#"},
    {"turn", "<angle> | <percentage>"},
    {"linear", "[ [ [ <angle> | to [ [ left | right ] || [ top | bottom ] ] ] || <space> ] , ]? <stops>"},
    {"extent", "closest-side | closest-corner | farthest-side | farthest-corner"},
    {"radial",
     "[ [ [ circle | ellipse ] || [ <extent> | <lp+>{1,2} ] ]? [ at <position> ]? <space>? , ]? <stops>"},
    {"conic", "[ [ from <angle> ]? [ at <position> ]? <space>? , ]? <turns>"},
    {"old-linear", "[ [ <angle> | [ left | right ] || [ top | bottom ] ] , ]? <stops>"},
    {"old-radial",
     "[ <position> , ]? [ [ [ circle | ellipse ] || [ <extent> | contain | cover ] ] , ]? <stops>"},
    {"gradient",
     "linear-gradient( <linear> ) | repeating-linear-gradient( <linear> ) | radial-gradient( <radial> ) | "
     "repeating-radial-gradient( <radial> ) | conic-gradient( <conic> ) | repeating-conic-gradient( <conic> ) | "
     "-webkit-linear-gradient( <old-linear> ) | -webkit-repeating-linear-gradient( <old-linear> ) | "
     "-webkit-radial-gradient( <old-radial> ) | -webkit-repeating-radial-gradient( <old-radial> )"},
    {"image-option", "[ <url> | <string> | <gradient> ] [ <resolution> || type( <string> ) ]?"},
    // None is no image: a property that takes it names it itself, so that a registered <image> does not.
    {"image-basic", "<url> | <gradient> | image-set( <image-option># ) | -webkit-image-set( <image-option># )"},
    {"image-or-none", "none | <image-basic>"},
    {"image", "<image-basic> | light-dark( <image-or-none> , <image-or-none> )"},
    {"amount", "<number+> | <percentage+>"},
    {"filter",
     "blur( <length+>? ) | brightness( <amount>? ) | contrast( <amount>? ) | grayscale( <amount>? ) | "
     "invert( <amount>? ) | opacity( <amount>? ) | saturate( <amount>? ) | sepia( <amount>? ) | "
     "hue-rotate( <angle>? ) | drop-shadow( <color>? && [ <length>{2} <length+>? ] ) | <url>"},
    {"factor", "<number> | <percentage>"},
    {"paint", "none | context-fill | context-stroke | <color> | <url> [ none | <color> ]?"},
    {"svg-length", "<lp> | <number>"},
    {"svg-length+", "<lp+> | <number+>"},
    {"old-baseline", "text-before-edge | text-after-edge | before-edge | after-edge | use-script | no-change | reset-size"},
    {"transform",
     "matrix( <number>#{6} ) | matrix3d( <number>#{16} ) | translate( <lp>#{1,2} ) | translateX( <lp> ) | "
     "translateY( <lp> ) | translateZ( <length> ) | translate3d( <lp> , <lp> , <length> ) | scale( <factor>#{1,2} ) | "
     "scaleX( <factor> ) | scaleY( <factor> ) | scaleZ( <factor> ) | scale3d( <factor>#{3} ) | rotate( <angle> ) | "
     "rotateX( <angle> ) | rotateY( <angle> ) | rotateZ( <angle> ) | "
     "rotate3d( <number> , <number> , <number> , <angle> ) | skew( <angle>#{1,2} ) | skewX( <angle> ) | "
     "skewY( <angle> ) | perspective( none | <length+> )"},
    {"round", "round <lp+>{1,4} [ / <lp+>{1,4} ]?"},
    {"radius", "closest-side | farthest-side | closest-corner | farthest-corner | <lp+>"},
    {"fill-rule", "nonzero | evenodd"},
    {"basic-shape",
     "inset( <lp>{1,4} <round>? ) | xywh( <lp>{2} <lp+>{2} <round>? ) | rect( [ <lp> | auto ]{4} <round>? ) | "
     "circle( <radius>? [ at <position> ]? ) | ellipse( [ <radius>{2} ]? [ at <position> ]? ) | "
     "polygon( [ <fill-rule> , ]? [ <lp> <lp> ]# ) | path( [ <fill-rule> , ]? <string> )"},
    {"easing",
     "linear | ease | ease-in | ease-out | ease-in-out | step-start | step-end | cubic-bezier( <number>#{4} ) | "
     "steps( <integer> [ , [ jump-start | jump-end | jump-none | jump-both | start | end ] ]? ) | "
     "linear( [ <number> && <percentage>{0,2} ]# )"},
};

// ---- Grammars ----

// Value definition syntax, with <name+> for numbers that are not negative. The first
// alternative that fits is taken, so longer ones have to come first.
struct Node {
  enum class Op : uint8_t { Sequence, First, Any, All, Word, Type, Production, Function, Comma, Slash } op;
  std::string_view text;
  std::vector<Node> parts;
  unsigned min = 1, max = 1;
  bool hasCommas = false;  // between repetitions
};

class GrammarParser {
 public:
  explicit GrammarParser(std::string_view s) : rest_(s) { next(); }

  Node parse() {
    Node n = alternatives();
    TWB_CHECK(token_.empty()) << "grammar: " << token_;
    return n;
  }

 private:
  void next() {
    while (rest_.starts_with(' ')) rest_.remove_prefix(1);
    size_t n = 0;
    while (n < rest_.size() && rest_[n] != ' ') ++n;
    token_ = rest_.substr(0, n);
    rest_.remove_prefix(n);
  }

  template <typename Inner>
  Node joined(std::string_view separator, Node::Op op, Inner inner) {
    Node first = inner();
    if (token_ != separator) return first;
    Node n{op, {}, {}};
    n.parts.push_back(std::move(first));
    while (token_ == separator) {
      next();
      n.parts.push_back(inner());
    }
    return n;
  }
  Node alternatives() {
    return joined("|", Node::Op::First, [&] {
      return joined("||", Node::Op::Any, [&] { return joined("&&", Node::Op::All, [&] { return sequence(); }); });
    });
  }
  Node sequence() {
    Node n{Node::Op::Sequence, {}, {}};
    while (!token_.empty() && token_[0] != '|' && token_ != "&&" && token_[0] != ']' && token_[0] != ')') n.parts.push_back(repeated());
    TWB_CHECK(!n.parts.empty());
    return n.parts.size() == 1 ? Node(n.parts[0]) : n;
  }

  // What says how often comes right after a thing.
  static void setCount(Node& n, std::string_view s) {
    if (s.starts_with('#')) {
      n.hasCommas = true;
      n.max = UINT32_MAX;
      s.remove_prefix(1);
    }
    if (s == "?") {
      n.min = 0;
    } else if (s == "+") {
      n.max = UINT32_MAX;
    } else if (s.starts_with('{')) {
      n.min = n.max = 0;
      size_t i = 1;
      for (; isAsciiDigit(s[i]); ++i) n.min = n.min * 10 + static_cast<unsigned>(s[i] - '0');
      n.max = n.min;
      if (s[i] == ',') {
        n.max = 0;
        for (++i; isAsciiDigit(s[i]); ++i) n.max = n.max * 10 + static_cast<unsigned>(s[i] - '0');
      }
    } else {
      TWB_CHECK(s.empty()) << "grammar: " << s;
    }
  }

  Node repeated() {
    Node n{Node::Op::Word, {}, {}};
    const std::string_view t = token_;
    next();
    std::string_view count;
    if (t == "[") {
      n = alternatives();
      TWB_CHECK(token_.starts_with(']'));
      count = token_.substr(1);
      next();
      if (!count.empty() && (n.min != 1 || n.max != 1)) {
        Node outer{Node::Op::Sequence, {}, {}};
        outer.parts.push_back(std::move(n));
        n = std::move(outer);
      }
      if (count.empty()) return n;
    } else if (t == ",") {
      n.op = Node::Op::Comma;
    } else if (t == "/") {
      n.op = Node::Op::Slash;
    } else if (t[0] == '<') {
      const size_t end = t.find('>');
      n.text = t.substr(1, end - 1);
      n.op = std::any_of(std::begin(kProductions), std::end(kProductions), [&](const auto& p) { return p.first == n.text; })
                 ? Node::Op::Production
                 : Node::Op::Type;
      count = t.substr(end + 1);
    } else if (t.ends_with('(')) {
      n.op = Node::Op::Function;
      n.text = t.substr(0, t.size() - 1);
      n.parts.push_back(alternatives());
      TWB_CHECK(token_.starts_with(')'));
      count = token_.substr(1);
      next();
    } else {
      size_t end = 0;
      while (end < t.size() && (isAsciiAlnum(t[end]) || t[end] == '-')) ++end;
      n.text = t.substr(0, end);
      count = t.substr(end);
    }
    setCount(n, count);
    return n;
  }

  std::string_view rest_, token_;
};

const Node& compiled(std::string_view grammar) {
  static thread_local std::unordered_map<std::string_view, Node> all;
  const auto it = all.find(grammar);
  if (it != all.end()) return it->second;
  Node n = GrammarParser(grammar).parse();
  return all.emplace(grammar, std::move(n)).first->second;
}

const Node& production(std::string_view name) {
  for (const auto& [n, grammar] : kProductions) {
    if (n == name) return compiled(grammar);
  }
  TWB_CHECK(false) << name;
  __builtin_unreachable();
}

class Matcher {
 public:
  explicit Matcher(ParseContext& context) : context_(context) {}

  // Consumes what fits, or nothing.
  bool match(const Node& n, Reader& c, Terms& out) {
    const Reader before = c;
    const size_t size = out.size();
    unsigned count = 0;
    while (count < n.max) {
      const Reader last = c;
      const size_t lastSize = out.size();
      if (count > 0 && n.hasCommas) {
        if (!c.consume(TokenType::Comma)) break;
        out.push_back(Term::comma());
      }
      if (!once(n, c, out) || out.size() > kMaxTerms) {
        c = last;
        out.resize(lastSize);
        break;
      }
      ++count;
      // Something empty fits any number of times.
      if (out.size() == lastSize) break;
    }
    if (count >= n.min) return true;
    c = before;
    out.resize(size);
    return false;
  }

 private:
  bool once(const Node& n, Reader& c, Terms& out) {
    switch (n.op) {
      case Node::Op::Sequence:
        return std::all_of(n.parts.begin(), n.parts.end(), [&](const Node& p) { return match(p, c, out); });
      case Node::Op::First:
        return std::any_of(n.parts.begin(), n.parts.end(), [&](const Node& p) { return match(p, c, out); });
      case Node::Op::Any:
      case Node::Op::All: return inAnyOrder(n, c, out);
      case Node::Op::Word:
        if (!c.consumeIdent(lower(n.text))) return false;
        out.push_back(Term::word(n.text));
        return true;
      case Node::Op::Type: return type(n.text, c, out);
      case Node::Op::Production: return match(production(n.text), c, out);
      case Node::Op::Function: {
        if (c.done() || !isFunction(*c.peek(), lower(n.text))) return false;
        Reader inside(c.contents());
        Term t = Term::word(n.text);
        t.kind = Term::Kind::Function;
        if (!match(n.parts[0], inside, t.parts) || !inside.done()) return false;
        out.push_back(std::move(t));
        c.next();
        return true;
      }
      case Node::Op::Comma:
        if (!c.consume(TokenType::Comma)) return false;
        out.push_back(Term::comma());
        return true;
      case Node::Op::Slash:
        if (!c.consumeDelim('/')) return false;
        out.push_back(Term::numeric(Term::Kind::Slash, 0));
        return true;
    }
    return false;
  }

  // The results are in the order of the grammar.
  bool inAnyOrder(const Node& n, Reader& c, Terms& out) {
    std::vector<Terms> found(n.parts.size());
    size_t count = 0;
    for (bool again = true; again;) {
      again = false;
      for (size_t i = 0; i < n.parts.size() && !again; ++i) {
        if (!found[i].empty()) continue;
        if (match(n.parts[i], c, found[i]) && !found[i].empty()) again = ++count;
      }
    }
    if (count == 0) return false;
    if (n.op == Node::Op::All) {
      for (size_t i = 0; i < n.parts.size(); ++i) {
        if (found[i].empty() && n.parts[i].min > 0) return false;
      }
    }
    for (Terms& f : found) out.insert(out.end(), std::make_move_iterator(f.begin()), std::make_move_iterator(f.end()));
    return true;
  }

  static std::string_view lower(std::string_view s) {
    // Only a few names in the grammars have capitals.
    if (std::none_of(s.begin(), s.end(), [](char c) { return c >= 'A' && c <= 'Z'; })) return s;
    static thread_local std::unordered_map<std::string_view, std::string> all;
    const auto it = all.find(s);
    return it != all.end() ? it->second : all.emplace(s, toAsciiLower(s)).first->second;
  }

  bool number(Reader& c, unsigned flags, Term::Kind kind, Terms& out) {
    if (c.done()) return false;
    const Token first = *c.peek();
    const Tokens source = c.current();
    Value v;
    const bool quirks = context_.allowQuirks;
    context_.allowQuirks = false;
    const bool ok = parseNumeric(c, flags, context_, v);
    context_.allowQuirks = quirks;
    if (!ok) return false;
    // calc() can have infinite results.
    Term t = Term::numeric(kind, std::clamp(v.number, -1e12, 1e12), v.unit);
    if (first.is(TokenType::Dimension)) t.text = toAsciiLower(first.text);
    if (v.kind == Value::Kind::Calc) {
      t.calc = v.data;
      t.nonNegative = v.nonNegative;
      t.text = written(source);
    } else if (first.is(TokenType::Function)) {
      t.text = "calc";
    }
    out.push_back(std::move(t));
    return true;
  }

  // Tokens in the way they are always written.
  std::string written(Tokens tokens) const {
    std::string s;
    for (const Token& t : tokens) {
      switch (t.type) {
        case TokenType::Whitespace: s += ' '; break;
        case TokenType::Number: s += serialize(t.number); break;
        case TokenType::Percentage: s += serialize(t.number) + "%"; break;
        case TokenType::Dimension: s += serialize(t.number) + toAsciiLower(t.text); break;
        case TokenType::Function: s += toAsciiLower(t.text) + "("; break;
        case TokenType::OpenParen: s += "("; break;
        case TokenType::CloseParen: s += ")"; break;
        case TokenType::Comma: s += ","; break;
        case TokenType::Delim: s += t.delim; break;
        default: s += toAsciiLower(t.text);
      }
    }
    return s;
  }

  bool type(std::string_view name, Reader& c, Terms& out) {
    using Kind = Term::Kind;
    if (c.done()) return false;
    const Token& t = *c.peek();
    unsigned sign = 0;
    if (name.ends_with('+')) {
      sign = kNonNegative;
      name.remove_suffix(1);
    }
    if (name == "lp") return number(c, kLength | kPercent | sign, Kind::Length, out);
    if (name == "length") return number(c, kLength | sign, Kind::Length, out);
    if (name == "percentage") return number(c, kPercent | sign, Kind::Length, out);
    if (name == "number") return number(c, kNumber | sign, Kind::Number, out);
    if (name == "integer") {
      if (t.is(TokenType::Number) && !t.isInteger) return false;
      if (!number(c, kNumber | sign, Kind::Number, out)) return false;
      out.back().number = std::floor(out.back().number + 0.5);  // of a calc()
      return true;
    }
    if (name == "angle") return number(c, kAngle, Kind::Angle, out);
    if (name == "time") return number(c, kTime | sign, Kind::Time, out);
    if (name == "resolution") {
      if (!t.is(TokenType::Dimension)) return false;
      const std::string unit = toAsciiLower(t.text);
      const double factor = unit == "x" || unit == "dppx" ? 1 : unit == "dpi" ? 1.0 / 96 : unit == "dpcm" ? 2.54 / 96 : 0;
      if (factor == 0 || t.number < 0) return false;
      out.push_back(Term::numeric(Kind::Resolution, t.number * factor));
      out.back().text = unit;
      c.next();
      return true;
    }
    if (name == "color") {
      Value v;
      const bool quirks = context_.allowQuirks;
      context_.allowQuirks = false;
      const bool ok = parseColor(c, context_, v);
      context_.allowQuirks = quirks;
      if (!ok) return false;
      Term color;
      color.kind = v.kind == Value::Kind::CurrentColor ? Kind::CurrentColor : Kind::Color;
      color.color = v.color;
      if (v.data && v.data->deferred) {
        // Worked out with the colour of the element, when it is computed.
        color.deferredColor = v.data;
        color.text = v.data->text;
      } else if (v.data) {
        color.colorData = v.data->color;
      }
      if (t.is(TokenType::Ident)) color.text = toAsciiLower(t.text);
      out.push_back(std::move(color));
      return true;
    }
    if (name == "url") {
      std::string url;
      if (!parseUrl(c, context_, url)) return false;
      out.push_back(Term::word(url));
      out.back().kind = Kind::Url;
      return true;
    }
    if (name == "string") {
      if (!t.is(TokenType::String)) return false;
      out.push_back(Term::word(t.text));
      out.back().kind = Kind::String;
      c.next();
      return true;
    }
    if (name == "ident" || name == "property") {
      if (!t.is(TokenType::Ident)) return false;
      const std::string s = toAsciiLower(t.text);
      for (const std::string_view w : {"inherit", "initial", "unset", "revert", "revert-layer", "default", "none"}) {
        if (s == w) return false;
      }
      out.push_back(Term::word(name == "property" && !t.text.starts_with("--") ? std::string_view(s) : t.text));
      c.next();
      return true;
    }
    if (name == "position") return position(c, out, context_.allowsThreePartPlaces);
    if (name == "bg-position") return position(c, out, true);
    if (name == "origin") return origin(c, out);
    TWB_CHECK(false) << "no type " << name;
    return false;
  }

  // One to four words and lengths. The horizontal place comes first in the result.
  bool position(Reader& c, Terms& out, bool allowsThree) {
    struct Part {
      Term term, offset;
      bool hasOffset = false;
      int axis = -1;  // 0: horizontal, 1: vertical; else either
    };
    const auto one = [&](Part& p) {
      Terms found;
      for (const std::string_view w : {"left", "right", "top", "bottom", "center"}) {
        if (!c.consumeIdent(w)) continue;
        p.term = Term::word(w);
        p.axis = w == "left" || w == "right" ? 0 : w == "center" ? -1 : 1;
        return true;
      }
      if (!number(c, kLength | kPercent, Term::Kind::Length, found)) return false;
      p.term = std::move(found[0]);
      return true;
    };
    const auto offset = [&](Part& p) {
      Terms found;
      if (!p.term.is(Term::Kind::Word) || p.term.isWord("center") || !number(c, kLength | kPercent, Term::Kind::Length, found)) return;
      p.offset = std::move(found[0]);
      p.hasOffset = true;
    };
    const Reader start = c;
    Part a, b;
    if (!one(a)) return false;
    // With offsets: each word may be followed by one.
    Reader plain = c;
    offset(a);
    if (one(b) && b.term.is(Term::Kind::Word) && !(a.axis >= 0 && a.axis == b.axis) && a.term.is(Term::Kind::Word)) {
      offset(b);
      if ((a.hasOffset || b.hasOffset) && ((a.axis < 0 && b.axis < 0) || (a.hasOffset != b.hasOffset && !allowsThree))) {
        c = start;
        return false;
      }
    } else {
      // Without: two values at most, of which lengths have a fixed place.
      a.hasOffset = b.hasOffset = false;
      c = plain;
      b = {};
      const Reader second = c;
      if (one(b)) {
        const bool swaps = a.axis == 1 || b.axis == 0;
        const bool fits = !(a.axis >= 0 && a.axis == b.axis) &&
                          !(swaps && (a.term.is(Term::Kind::Length) || b.term.is(Term::Kind::Length)));
        if (!fits) {
          b = {};
          c = second;
        }
      }
      if (b.term.text.empty() && b.term.is(Term::Kind::Word)) b.term = Term::word("center");
    }
    if (a.axis == 1 || b.axis == 0) std::swap(a, b);
    Term p;
    p.kind = Term::Kind::Position;
    if (a.hasOffset != b.hasOffset) {
      // Both or none, to be read again in the same way.
      Part& other = a.hasOffset ? b : a;
      if (!other.term.isWord("center")) {
        other.offset = Term::length(0);
        other.offset.unit = Unit::Percent;
        other.hasOffset = true;
      }
    }
    for (Part* x : {&a, &b}) {
      p.parts.push_back(std::move(x->term));
      if (x->hasOffset) p.parts.push_back(std::move(x->offset));
    }
    out.push_back(std::move(p));
    return true;
  }

  // As a position with at most two values, but with a depth.
  bool origin(Reader& c, Terms& out) {
    const Reader start = c;
    Terms place;
    if (!position(c, place, true)) return false;
    if (place[0].parts.size() > 2) {
      // Not an offset, but the depth.
      c = start;
      size_t words = 0;
      for (Reader w = c; !w.done() && w.peek()->is(TokenType::Ident); w.next()) ++words;
      if (words != 2) return false;
      // Two words first, which cannot be confused with anything.
      const Tokens all = c.rest();
      c.next();
      c.next();
      const Tokens two = trimSpace(all.first(all.size() - c.rest().size()));
      Reader r(two);
      place.clear();
      if (!position(r, place, false) || !r.done()) return false;
    }
    out.push_back(std::move(place[0]));
    number(c, kLength, Term::Kind::Length, out);
    return true;
  }

  ParseContext& context_;
};

const Spec* specOf(Prop p) {
  static const auto* const all = [] {
    auto* a = new std::array<const Spec*, kPhysicalCount>{};
    for (const Spec& s : kSpecs) (*a)[static_cast<size_t>(s.prop)] = &s;
    return a;
  }();
  return static_cast<size_t>(p) < kPhysicalCount ? (*all)[static_cast<size_t>(p)] : nullptr;
}

std::shared_ptr<const TermSet>& setFor(ComputedStyle& s, Prop p) { return css::isInherited(p) ? s.inheritedTerms : s.terms; }
const std::shared_ptr<const TermSet>& setFor(const ComputedStyle& s, Prop p) {
  return css::isInherited(p) ? s.inheritedTerms : s.terms;
}

const TermSet::Entry* entryOf(const ComputedStyle& s, Prop p) {
  const auto& set = setFor(s, p);
  if (!set) return nullptr;
  const auto it = std::lower_bound(set->entries.begin(), set->entries.end(), p, [](const TermSet::Entry& e, Prop q) { return e.prop < q; });
  return it != set->entries.end() && it->prop == p ? &*it : nullptr;
}

// Null: the initial value.
void put(ComputedStyle& s, Prop p, std::shared_ptr<const Terms> terms) {
  auto& set = setFor(s, p);
  if (!terms && !entryOf(s, p)) return;
  auto next = set ? std::make_shared<TermSet>(*set) : std::make_shared<TermSet>();
  auto& list = next->entries;
  const auto it = std::lower_bound(list.begin(), list.end(), p, [](const TermSet::Entry& e, Prop q) { return e.prop < q; });
  const bool isThere = it != list.end() && it->prop == p;
  if (!terms) {
    list.erase(it);
  } else if (isThere) {
    it->terms = std::move(terms);
  } else {
    list.insert(it, {p, std::move(terms)});
  }
  if (list.empty()) {
    set = nullptr;
  } else {
    set = std::move(next);
  }
}

// ---- Computing ----

Term computed(const Term& t, const LengthContext& context);

Term computedLength(const Term& t, const LengthContext& context) {
  Value v = Value::numeric(t.number, t.unit);
  if (t.calc) {
    v.kind = Value::Kind::Calc;
    v.data = t.calc;
    v.nonNegative = t.nonNegative;
  }
  const Length l = toLength(v, context);
  Term out = Term::length(static_cast<double>(l.px), l.percent);
  if (!t.calc && t.unit == Unit::Percent && t.number == 0) out.text = "%";  // to be written in the same way
  return out;
}
Term noPercent() {
  Term out = Term::length(0);
  out.text = "%";
  return out;
}

// The words and lengths of one axis.
Term place(std::span<const Term> parts, const LengthContext& context) {
  if (parts.empty()) return Term::length(0, 50);
  if (parts[0].is(Term::Kind::Length)) return computedLength(parts[0], context);
  const std::string& side = parts[0].text;
  const Term offset = parts.size() > 1 ? computedLength(parts[1], context) : noPercent();
  if (side == "center") return Term::length(0, 50);
  if (side == "right" || side == "bottom" || side == "x-end" || side == "y-end") return Term::length(-offset.number, 100 - offset.percent);
  return offset;
}

Term computed(const Term& t, const LengthContext& context) {
  using Kind = Term::Kind;
  switch (t.kind) {
    case Kind::Length: return computedLength(t, context);
    case Kind::Number:
    case Kind::Angle:
    case Kind::Time:
    case Kind::Resolution: return Term::numeric(t.kind, t.number, t.unit);
    case Kind::Color:
    case Kind::CurrentColor: {
      Term c;
      c.kind = t.kind;
      c.color = t.color;
      c.colorData = t.colorData;
      c.deferredColor = t.deferredColor;
      return c;
    }
    case Kind::Position: {
      Term p;
      p.kind = Kind::Position;
      // Where the vertical part begins.
      const size_t second = t.parts.size() == 4 || (t.parts.size() == 3 && !t.parts[0].isWord("center")) ? 2 : 1;
      const std::span<const Term> all(t.parts);
      p.parts = {place(all.first(second), context), place(all.subspan(second), context)};
      return p;
    }
    case Kind::Function: {
      // There is only a light scheme, so the light image is the one.
      if (t.text == "light-dark" && t.parts.size() == 3) return computed(t.parts[0], context);
      Term f;
      f.kind = Kind::Function;
      f.text = t.text;
      f.parts.reserve(t.parts.size());
      for (const Term& p : t.parts) f.parts.push_back(computed(p, context));
      // The amounts of filters are numbers.
      constexpr std::string_view kAmounts[] = {"brightness", "contrast", "grayscale", "invert", "opacity", "saturate", "sepia"};
      if (std::find(std::begin(kAmounts), std::end(kAmounts), t.text) != std::end(kAmounts)) {
        for (Term& p : f.parts) {
          if (p.is(Kind::Length)) p = Term::numeric(Kind::Number, static_cast<double>(p.percent) / 100);
        }
      }
      return f;
    }
    default: return t;
  }
}

// "a" for "a a".
void dropSecond(Terms& t) {
  if (t.size() == 2 && t[0] == t[1]) t.pop_back();
}

// Of one layer, or of all if the property has none.
void finish(Prop p, Terms& t, const LengthContext& context) {
  using Kind = Term::Kind;
  switch (p) {
    case Prop::BackgroundPositionX:
    case Prop::BackgroundPositionY: {
      t = {place(t, context)};
      return;
    }
    case Prop::BoxShadow:
    case Prop::TextShadow: {
      Terms out;
      const size_t lengths = p == Prop::BoxShadow ? 4 : 3;
      for (const auto layer : layersOf(t)) {
        if (layer.size() == 1) return;  // none
        if (!out.empty()) out.push_back(Term::comma());
        size_t i = 0;
        if (layer[0].is(Kind::Color) || layer[0].is(Kind::CurrentColor)) {
          out.push_back(layer[i++]);
        } else {
          out.push_back(Term::numeric(Kind::CurrentColor, 0));
        }
        size_t n = 0;
        for (; i < layer.size() && layer[i].is(Kind::Length); ++i, ++n) out.push_back(layer[i]);
        for (; n < lengths; ++n) out.push_back(Term::length(0));
        for (; i < layer.size(); ++i) out.push_back(layer[i]);
      }
      t = std::move(out);
      return;
    }
    case Prop::OutlineWidth: {
      const float scale = context.viewport.scale > 0 ? context.viewport.scale : 1;
      float px = t[0].isWord("thin") ? 1.f : t[0].isWord("medium") ? 3.f : t[0].isWord("thick") ? 5.f : t[0].toLength().px;
      px *= scale;
      t = {Term::length(static_cast<double>(px <= 0 ? 0 : std::max(1.f, std::floor(px)) / scale))};
      return;
    }
    case Prop::BorderImageSlice:
    case Prop::BorderImageWidth:
    case Prop::BorderImageOutset: {
      Terms sides;
      std::copy_if(t.begin(), t.end(), std::back_inserter(sides), [](const Term& x) { return !x.isWord("fill"); });
      const bool isFilled = sides.size() != t.size();
      if (sides.size() == 4 && sides[3] == sides[1]) sides.pop_back();
      if (sides.size() == 3 && sides[2] == sides[0]) sides.pop_back();
      dropSecond(sides);
      if (isFilled) sides.push_back(Term::word("fill"));
      t = std::move(sides);
      return;
    }
    case Prop::Scale:
      for (Term& x : t) {
        if (x.is(Kind::Length)) x = Term::numeric(Kind::Number, static_cast<double>(x.percent) / 100);
      }
      if (t.size() == 3 && t[2] == Term::numeric(Kind::Number, 1)) t.pop_back();
      return dropSecond(t);
    case Prop::Translate:
      if (t.size() == 3 && t[2] == Term::length(0)) t.pop_back();
      if (t.size() == 2 && t[1] == Term::length(0)) t.pop_back();
      return;
    case Prop::Rotate: {
      // Around the z axis is what happens without one.
      if (t.size() == 2 && t[0].isWord("z")) t.erase(t.begin());
      if (t.size() == 4) {
        const double x = t[0].number, y = t[1].number, z = t[2].number;
        const std::string_view axis = x > 0 && y == 0 && z == 0 ? "x" : x == 0 && y > 0 && z == 0 ? "y" : x == 0 && y == 0 && z > 0 ? "z" : "";
        if (axis == "z") {
          t.erase(t.begin(), t.begin() + 3);
        } else if (!axis.empty()) {
          t = {Term::word(axis), t[3]};
        }
      }
      return;
    }
    case Prop::StrokeDasharray: {
      // With or without commas is the same.
      std::erase_if(t, [](const Term& x) { return x.is(Kind::Comma); });
      for (size_t i = 1; i < t.size(); i += 2) t.insert(t.begin() + static_cast<ptrdiff_t>(i), Term::comma());
      [[fallthrough]];
    }
    case Prop::StrokeWidth:
    case Prop::StrokeDashoffset:
    case Prop::BaselineShift:
      for (Term& x : t) {
        if (x.is(Kind::Number)) x = Term::length(x.number);
      }
      return;
    case Prop::FillOpacity:
    case Prop::StrokeOpacity:
    case Prop::StopOpacity:
    case Prop::FloodOpacity:
      t = {Term::numeric(Kind::Number, std::clamp(t[0].is(Kind::Length) ? static_cast<double>(t[0].percent) / 100 : t[0].number, 0.0, 1.0))};
      return;
    case Prop::RadiusTopLeft:
    case Prop::RadiusTopRight:
    case Prop::RadiusBottomRight:
    case Prop::RadiusBottomLeft: return dropSecond(t);
    case Prop::BackgroundSize:
    case Prop::MaskSize:
      if (t.size() == 2 && t[0].isWord("auto") && t[1].isWord("auto")) t.pop_back();
      return;
    default: return;
  }
}

// The same for what has been written, as far as that has only one way to be written.
void toNumber(Term& t) {
  if (!t.is(Term::Kind::Length) || t.calc) return;
  const std::string text = t.text == "calc" ? "calc" : "";
  t = Term::numeric(Term::Kind::Number, t.number / 100);
  t.text = text;
}

// Leaves out what says nothing.
void tidy(Term& f) {
  using Kind = Term::Kind;
  if (!f.is(Kind::Function)) return;
  Terms& t = f.parts;
  for (Term& x : t) tidy(x);
  const auto drop = [&](size_t at, size_t n) { t.erase(t.begin() + static_cast<std::ptrdiff_t>(at), t.begin() + static_cast<std::ptrdiff_t>(at + n)); };
  if (f.text == "-webkit-image-set") f.text = "image-set";
  if (f.text.starts_with("scale")) {
    for (Term& x : t) toNumber(x);
    if (f.text == "scale" && t.size() == 3 && t[0] == t[2]) t.resize(1);
  }
  if ((f.text == "opacity" || f.text == "grayscale" || f.text == "invert" || f.text == "sepia") && t.size() == 1 && t[0].text != "calc" && !t[0].calc) {
    t[0].number = std::min(t[0].number, t[0].is(Kind::Length) ? 100.0 : 1.0);
  }
  if (f.text == "circle" && !t.empty() && t[0].isWord("closest-side")) drop(0, 1);
  if (f.text == "ellipse" && t.size() >= 2 && t[0].isWord("closest-side") && t[1].isWord("closest-side")) drop(0, 2);
  if ((f.text == "polygon" || f.text == "path") && t[0].isWord("nonzero")) drop(0, 2);
  if (!f.text.ends_with("gradient") || f.text.starts_with("-webkit-")) return;
  const auto end = [&] { return static_cast<size_t>(std::find_if(t.begin(), t.end(), [](const Term& x) { return x.is(Kind::Comma); }) - t.begin()); };
  for (size_t i = 0; i < end(); ++i) {
    if (t[i].is(Kind::Color) || t[i].is(Kind::CurrentColor)) return;  // of the first stop
  }
  for (size_t i = 0; i < end();) {
    const bool hasNext = i + 1 < end();
    if (t[i].isWord("shorter") && hasNext) {
      drop(i, 2);
    } else if (t[i].isWord("farthest-corner") || t[i].isWord("ellipse")) {
      drop(i, 1);
    } else if (t[i].isWord("circle") && hasNext && t[i + 1].is(Kind::Length)) {
      drop(i, 1);
    } else if (t[i].isWord("to") && hasNext && t[i + 1].isWord("bottom") && !(i + 2 < end() && t[i + 2].is(Kind::Word) && !t[i + 2].isWord("in"))) {
      drop(i, 2);
    } else if (t[i].isWord("from") && hasNext && t[i + 1].number == 0 && t[i + 1].text != "calc" && !t[i + 1].calc) {
      drop(i, 2);
    } else if (t[i].isWord("at") && hasNext && t[i + 1].parts.size() == 2 && t[i + 1].parts[0].isWord("center") && t[i + 1].parts[1].isWord("center")) {
      drop(i, 2);
    } else {
      ++i;
    }
  }
  if (t[0].is(Kind::Comma)) drop(0, 1);
}

void tidy(Prop p, Terms& t) {
  for (Term& x : t) tidy(x);
  const auto isZero = [](const Term& x) { return x.number == 0 && x.unit == Unit::Px && x.text != "calc" && !x.calc; };
  switch (p) {
    case Prop::BackgroundSize:
    case Prop::MaskSize:
      if (t.size() == 1 && t[0].is(Term::Kind::Length)) t.push_back(Term::word("auto"));
      if (t.size() == 2 && t[0].isWord("auto") && t[1].isWord("auto")) t.pop_back();
      return;
    case Prop::Scale:
      for (Term& x : t) toNumber(x);
      if (t.size() == 3 && t[2].number == 1 && t[2].text.empty()) t.pop_back();
      return dropSecond(t);
    case Prop::Translate:
      if (t.size() == 3 && isZero(t[2])) t.pop_back();
      if (t.size() == 2 && isZero(t[1])) t.pop_back();
      return;
    case Prop::Rotate: {
      // An axis of the space has a name.
      const auto one = [](std::string_view name, Term angle, bool isBack) {
        if (isBack) angle.number *= -1;
        return name == "z" ? Terms{angle} : Terms{Term::word(name), angle};
      };
      if (t.size() == 2 && t[0].isWord("z")) t = one("z", t[1], false);
      if (t.size() != 4) return;
      for (size_t i = 0; i < 3; ++i) {
        if (t[i].number != 0 && t[(i + 1) % 3].number == 0 && t[(i + 2) % 3].number == 0) {
          t = one(i == 0 ? "x" : i == 1 ? "y" : "z", t[3], t[i].number < 0);
          return;
        }
      }
      return;
    }
    case Prop::BackgroundRepeat:
    case Prop::MaskRepeat: {
      if (t.size() == 2 && t[0].isWord("repeat") && t[1].isWord("no-repeat")) t = {Term::word("repeat-x")};
      if (t.size() == 2 && t[0].isWord("no-repeat") && t[1].isWord("repeat")) t = {Term::word("repeat-y")};
      return dropSecond(t);
    }
    case Prop::BorderImageRepeat:
    case Prop::RadiusTopLeft:
    case Prop::RadiusTopRight:
    case Prop::RadiusBottomRight:
    case Prop::RadiusBottomLeft: return dropSecond(t);
    case Prop::TransitionTimingFunction:
    case Prop::AnimationTimingFunction:
      for (Term& x : t) {
        if (x.isWord("step-start") || x.isWord("step-end")) {
          Term f = Term::word("steps");
          f.kind = Term::Kind::Function;
          f.parts = {Term::numeric(Term::Kind::Number, 1)};
          if (x.isWord("step-start")) f.parts.insert(f.parts.end(), {Term::comma(), Term::word("start")});
          x = std::move(f);
        } else if (x.isFunction("steps") && x.parts.size() == 3 && (x.parts[2].isWord("end") || x.parts[2].isWord("jump-end"))) {
          x.parts.resize(1);
        }
      }
      return;
    default: return;
  }
}

// What the grammar cannot say.
bool isAllowed(const Terms& terms);

bool isAllowed(const Term& t) {
  using Kind = Term::Kind;
  if (!t.is(Kind::Function)) return true;
  if (t.text == "steps") {
    const bool isNone = t.parts.size() == 3 && t.parts[2].isWord("jump-none");
    return t.parts[0].number >= (isNone ? 2 : 1);
  }
  if (t.text == "cubic-bezier") {
    return t.parts[0].number >= 0 && t.parts[0].number <= 1 && t.parts[4].number >= 0 && t.parts[4].number <= 1;
  }
  if (t.text == "linear") return true;
  if (!t.text.ends_with("gradient")) return isAllowed(t.parts);
  if (t.parts[0].is(Kind::Comma)) return false;
  // Two colours at least, and hints only between colours.
  size_t colors = 0;
  bool wasHint = true, isFirst = true;
  for (const auto layer : layersOf(t.parts)) {
    const bool hasColor = std::any_of(layer.begin(), layer.end(), [](const Term& x) { return x.is(Kind::Color) || x.is(Kind::CurrentColor); });
    const bool isHint = !hasColor && layer.size() == 1 && (layer[0].is(Kind::Length) || (layer[0].is(Kind::Angle) && !isFirst));
    if (isHint && wasHint) return false;
    if (hasColor || isHint) wasHint = isHint;
    colors += hasColor;
    isFirst = false;
  }
  if (wasHint) return false;
  // A circle has one radius, an ellipse has two.
  if (t.text.find("radial") != std::string::npos) {
    size_t lengths = 0;
    bool isCircle = false, isEllipse = false, hasPercent = false;
    const auto first = layersOf(t.parts)[0];
    for (const Term& x : first) {
      if (x.is(Kind::Color) || x.is(Kind::CurrentColor)) return colors >= 1;  // of the first stop
      lengths += x.is(Kind::Length);
      hasPercent |= x.is(Kind::Length) && x.unit == Unit::Percent;
      isCircle |= x.isWord("circle");
      isEllipse |= x.isWord("ellipse");
    }
    if ((isCircle && lengths > 1) || (lengths == 1 && (isEllipse || hasPercent))) return false;
  }
  return colors >= 1;
}

bool isAllowed(const Terms& terms) {
  return std::all_of(terms.begin(), terms.end(), [](const Term& t) { return isAllowed(t); });
}

bool parseSpec(const Spec& s, bool isOne, Reader& c, ParseContext& context, Terms& out) {
  Matcher m(context);
  const Node& n = compiled(s.grammar);
  const Reader before = c;
  do {
    if (!out.empty()) out.push_back(Term::comma());
    Terms layer;
    if (!m.match(n, c, layer) || layer.empty() || !isAllowed(layer)) {
      c = before;
      return false;
    }
    tidy(s.prop, layer);
    out.insert(out.end(), std::make_move_iterator(layer.begin()), std::make_move_iterator(layer.end()));
  } while (s.isList && !isOne && out.size() < kMaxTerms && c.consume(TokenType::Comma));
  if (s.prop == Prop::LineClamp && out[0].is(Term::Kind::Number) && out[0].number < 1) {
    c = before;
    return false;
  }
  return true;
}

// ---- Writing ----

std::string_view writtenUnit(Unit u) {
  switch (u) {
    case Unit::Px: return "px";
    case Unit::Percent: return "%";
    case Unit::Em: return "em";
    case Unit::Rem: return "rem";
    case Unit::Vw: return "vw";
    case Unit::Vh: return "vh";
    case Unit::Vmin: return "vmin";
    case Unit::Vmax: return "vmax";
    case Unit::Deg: return "deg";
    case Unit::Ms: return "s";
    default: return "";
  }
}

std::string write(const Term& t, const gfx::Color* current, bool keepsCase);

// `keepsCase`: "translateX" as it is, and not all in small letters.
std::string write(std::span<const Term> terms, const gfx::Color* current, bool keepsCase = false) {
  std::string out;
  for (size_t i = 0; i < terms.size(); ++i) {
    if (terms[i].is(Term::Kind::Comma)) {
      out += ", ";
      continue;
    }
    if (i > 0 && !terms[i - 1].is(Term::Kind::Comma)) out += ' ';
    out += write(terms[i], current, keepsCase);
  }
  return out;
}

std::string write(const Term& t, const gfx::Color* current, bool keepsCase) {
  using Kind = Term::Kind;
  switch (t.kind) {
    case Kind::Word: return escapeIdentifier(t.text);
    case Kind::Number: return t.text == "calc" ? "calc(" + serialize(t.number) + ")" : serialize(t.number);
    case Kind::Length: {
      if (t.calc) return t.text;
      if (t.text == "%") return "0%";
      if (t.unit == Unit::Px && t.percent != 0) return serialize(Length{false, finite(t.number), t.percent}, "");
      [[fallthrough]];
    }
    case Kind::Angle:
    case Kind::Time:
    case Kind::Resolution: {
      if (t.text == "calc") return "calc(" + serialize(t.is(Kind::Time) ? t.number / 1000 : t.number) + std::string(writtenUnit(t.unit)) + ")";
      if (!t.text.empty()) return serialize(t.is(Kind::Resolution) ? t.number / (t.text == "dpi" ? 1.0 / 96 : t.text == "dpcm" ? 2.54 / 96 : 1) : t.number / unitFactor(t.text)) + t.text;
      if (t.is(Kind::Resolution)) return serialize(t.number) + "dppx";
      return serialize(t.is(Kind::Time) ? t.number / 1000 : t.number) + std::string(writtenUnit(t.unit));
    }
    case Kind::Color:
      if (t.colorData) return serialize(*t.colorData);
      return t.text.empty() ? serialize(t.color) : t.text;
    case Kind::CurrentColor: return current ? serialize(*current) : "currentcolor";
    case Kind::Url: return "url(" + quoted(t.text) + ")";
    case Kind::String: return quoted(t.text);
    case Kind::Function: return (keepsCase ? t.text : toAsciiLower(t.text)) + "(" + write(t.parts, current, keepsCase) + ")";
    case Kind::Comma: return ",";
    case Kind::Slash: return "/";
    case Kind::Position: return write(t.parts, current, keepsCase);
  }
  return "";
}

}  // namespace

bool hasTerms(Prop prop) { return specOf(prop) != nullptr; }

std::vector<std::span<const Term>> layersOf(std::span<const Term> terms) {
  std::vector<std::span<const Term>> out;
  size_t start = 0;
  for (size_t i = 0; i <= terms.size(); ++i) {
    if (i < terms.size() && !terms[i].is(Term::Kind::Comma)) continue;
    out.push_back(terms.subspan(start, i - start));
    start = i + 1;
  }
  return out;
}

const Terms& initialTerms(Prop prop) {
  static thread_local std::array<std::unique_ptr<const Terms>, kPhysicalCount> all;
  std::unique_ptr<const Terms>& t = all[static_cast<size_t>(prop)];
  if (t) return *t;
  const Spec* s = specOf(prop);
  TWB_CHECK(s) << static_cast<int>(prop);
  const TokenList tokens = tokenize(s->initial);
  Reader c(tokens.tokens);
  ParseContext context;
  Terms specified;
  const bool ok = parseSpec(*s, false, c, context, specified) && c.done();
  TWB_CHECK(ok) << s->initial;
  t = std::make_unique<const Terms>(computeTerms(prop, specified, {}));
  return *t;
}

const Terms& termsOf(const ComputedStyle& style, Prop prop) {
  const TermSet::Entry* e = entryOf(style, prop);
  return e ? *e->terms : initialTerms(prop);
}

bool isInitial(const ComputedStyle& style, Prop prop) { return entryOf(style, prop) == nullptr; }

void setTerms(ComputedStyle& style, Prop prop, Terms terms) {
  put(style, prop, terms == initialTerms(prop) ? nullptr : std::make_shared<const Terms>(std::move(terms)));
}

void copyTerms(Prop prop, const ComputedStyle& from, ComputedStyle& to) {
  const TermSet::Entry* e = entryOf(from, prop);
  put(to, prop, e ? e->terms : nullptr);
}

// Names of animations need quotes only if they mean something else without.
static bool fixNames(Terms& names) {
  for (Term& t : names) {
    if (!t.is(Term::Kind::String)) continue;
    if (t.text.empty()) return false;
    const std::string s = toAsciiLower(t.text);
    constexpr std::string_view kReserved[] = {"none", "inherit", "initial", "unset", "revert", "revert-layer", "default"};
    if (std::find(std::begin(kReserved), std::end(kReserved), s) == std::end(kReserved)) t.kind = Term::Kind::Word;
  }
  return true;
}

bool parseTerms(Prop prop, Reader& c, ParseContext& context, Terms& out) {
  const Spec* s = specOf(prop);
  return s && parseSpec(*s, false, c, context, out) && (prop != Prop::AnimationName || fixNames(out));
}

bool parseLayer(Prop prop, Reader& c, ParseContext& context, Terms& out) {
  const Spec* s = specOf(prop);
  return s && parseSpec(*s, true, c, context, out) && (prop != Prop::AnimationName || fixNames(out));
}

bool parseGrammar(std::string_view grammar, Reader& c, ParseContext& context, Terms& out) {
  Matcher m(context);
  return m.match(compiled(grammar), c, out);
}

bool parseValueOf(std::string_view grammar, Reader& c, ParseContext& context, Terms& out) {
  Terms found;
  const Reader before = c;
  if (!Matcher(context).match(compiled(grammar), c, found) || found.empty() || !isAllowed(found)) {
    c = before;
    return false;
  }
  for (Term& t : found) tidy(t);
  out.insert(out.end(), std::make_move_iterator(found.begin()), std::make_move_iterator(found.end()));
  return true;
}

Terms computeValue(const Terms& specified, const LengthContext& context) {
  Terms out;
  out.reserve(specified.size());
  for (const Term& t : specified) out.push_back(computed(t, context));
  return out;
}

namespace {

Term resolvedColor(const Term& t, const CurrentColorValue& current, const LengthContext& lengths) {
  if (!t.deferredColor) return t;
  Value v;
  v.kind = Value::Kind::Color;
  v.data = t.deferredColor;
  const Value out = resolveColor(v, current, lengths);
  Term c = t;
  c.deferredColor = nullptr;
  c.text.clear();
  c.color = out.kind == Value::Kind::CurrentColor ? current.color : out.color;
  c.colorData = out.data ? out.data->color : nullptr;
  if (out.kind == Value::Kind::CurrentColor) c.kind = Term::Kind::CurrentColor;
  return c;
}

}  // namespace

bool hasDeferredColor(const Terms& terms) {
  return std::any_of(terms.begin(), terms.end(), [](const Term& t) { return t.deferredColor || hasDeferredColor(t.parts); });
}

Terms resolveDeferredColors(const Terms& terms, const CurrentColorValue& current, const LengthContext& lengths) {
  Terms out;
  out.reserve(terms.size());
  for (const Term& t : terms) {
    Term r = t.kind == Term::Kind::Color ? resolvedColor(t, current, lengths) : t;
    if (!t.parts.empty()) {
      // Colours can be in functions, such as gradients and filters.
      r.parts = resolveDeferredColors(t.parts, current, lengths);
    }
    out.push_back(std::move(r));
  }
  return out;
}

Terms computeTerms(Prop prop, const Terms& specified, const LengthContext& context) {
  const bool isPlace = prop == Prop::BackgroundPositionX || prop == Prop::BackgroundPositionY;
  Terms all;
  all.reserve(specified.size());
  for (const Term& t : specified) all.push_back(isPlace ? t : computed(t, context));
  if (prop == Prop::AnimationDuration) {
    for (Term& t : all) {
      if (t.isWord("auto")) t = initialTerms(prop)[0];
    }
  }
  const Spec* s = specOf(prop);
  if (!s || !s->isList) {
    finish(prop, all, context);
    return all;
  }
  Terms out;
  out.reserve(all.size());
  for (const auto layer : layersOf(all)) {
    if (!out.empty()) out.push_back(Term::comma());
    Terms one(layer.begin(), layer.end());
    finish(prop, one, context);
    out.insert(out.end(), std::make_move_iterator(one.begin()), std::make_move_iterator(one.end()));
  }
  return out;
}

void shorten(Prop prop, Terms& terms) {
  const Spec* s = specOf(prop);
  if (!s || !s->isList) return finish(prop, terms, {});
  Terms out;
  for (const auto layer : layersOf(terms)) {
    if (!out.empty()) out.push_back(Term::comma());
    Terms one(layer.begin(), layer.end());
    finish(prop, one, {});
    out.insert(out.end(), one.begin(), one.end());
  }
  terms = std::move(out);
}

std::string serializeCustom(std::span<const Term> terms) { return write(terms, nullptr, true); }
std::string serialize(std::span<const Term> terms) { return write(terms, nullptr); }
std::string serialize(std::span<const Term> terms, gfx::Color current) { return write(terms, &current); }

}  // namespace twb::css
