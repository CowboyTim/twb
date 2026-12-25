#include <algorithm>
#include <cmath>
#include <numbers>

#include "css/terms.h"
#include "layout/svg.h"

// https://www.w3.org/TR/SVG2/text.html#TextLayoutAlgorithm

namespace twb::layout::svg {
namespace {

using namespace css;
using dom::Element;
using gfx::Affine;
using gfx::Path;
using gfx::Rect;

constexpr size_t kMaxCharacters = 20'000;

// Text within one element, which looks the same all over.
struct Piece {
  const Element* element = nullptr;
  std::shared_ptr<const ComputedStyle> style;
  float up = 0;  // from baseline-shift
  int path = -1;
  TextDecoration lines;  // also those of what is around it
};

struct Character {
  std::string text;  // in UTF-8
  size_t piece = 0;
  std::optional<double> x, y, dx, dy, rotate;
};

struct Guide {
  gfx::PathMeasure measure;
  double start = 0;
};

class TextLayout {
 public:
  TextLayout(const Room& room, TextTree& tree) : room_(room), tree_(tree) {}

  void run(const Element& text, const std::shared_ptr<const ComputedStyle>& style, std::vector<SvgNode>& out) {
    collect(text, style, 0, -1, 0, {});
    // Spaces at the end are not there.
    while (!all_.empty() && all_.back().text == " " && !keepsSpace(*pieces_[all_.back().piece].style)) all_.pop_back();
    if (all_.empty()) return;
    if (const auto wanted = lengthOf(text)) fit(*wanted, text.attributeOrEmpty("lengthAdjust") == "spacingAndGlyphs");
    place(out);
  }

 private:
  static bool keepsSpace(const ComputedStyle& s) { return s.whiteSpace != WhiteSpace::Normal && s.whiteSpace != WhiteSpace::Nowrap && s.whiteSpace != WhiteSpace::PreLine; }

  Room roomOf(const ComputedStyle& style) const {
    Room out = room_;
    out.style = &style;
    return out;
  }
  std::optional<double> lengthOf(const Element& e) const {
    const std::string* const s = e.attribute("textLength");
    const auto l = s ? parseLength(*s, room_, basisOf(room_, Along::X)) : std::nullopt;
    return l && *l > 0 ? l : std::nullopt;
  }

  void collect(const Element& e, const std::shared_ptr<const ComputedStyle>& style, float up, int path, int depth, TextDecoration lines) {
    if (depth > 50) return;
    lines.underline |= style->textDecoration.underline;
    lines.overline |= style->textDecoration.overline;
    lines.lineThrough |= style->textDecoration.lineThrough;
    const size_t begin = all_.size();
    const bool isPreserved = keepsSpace(*style) || e.attributeOrEmpty("xml:space") == "preserve";
    const Term& shift = termsOf(*style, Prop::BaselineShift)[0];
    if (depth > 0) {
      up += shift.isWord("super") ? style->fontSize * 0.33f
            : shift.isWord("sub") ? -style->fontSize * 0.2f
                                  : shift.is(Term::Kind::Length) ? finite(shift.number + static_cast<double>(shift.percent) / 100 * static_cast<double>(style->fontSize)) : 0;
    }
    if (e.name() == "textPath") {
      double scale = 1;
      auto shape = tree_.pathOf(e, scale);
      if (!shape || shape->empty()) return;
      Guide a{gfx::PathMeasure(*shape), 0};
      if (const std::string* const s = e.attribute("startOffset")) {
        const bool isPart = s->find('%') != std::string::npos;
        a.start = parseLength(*s, roomOf(*style), a.measure.length()).value_or(0) * (isPart ? 1 : scale);
      }
      path = static_cast<int>(paths_.size());
      paths_.push_back(std::move(a));
    }
    for (const dom::Node* n = e.firstChild(); n; n = n->nextSibling()) {
      if (const dom::Text* t = dom::asText(n)) {
        pieces_.push_back({&e, style, up, path, lines});
        addText(t->data, isPreserved);
      } else if (const Element* child = dom::asElement(n); child && child->ns() == dom::Namespace::Svg) {
        if (child->name() != "tspan" && child->name() != "a" && (child->name() != "textPath" || path >= 0)) continue;
        const auto own = tree_.styleOf(*child, *style);
        if (own->display != Display::None) collect(*child, own, up, path, depth + 1, lines);
      }
    }
    if (e.name() == "a") return;
    // What is said further inside counts more.
    const Room room = roomOf(*style);
    const auto spread = [&](std::string_view name, Along along, std::optional<double> Character::* to) {
      const std::string* const s = e.attribute(name);
      if (!s) return;
      size_t at = begin;
      for (const std::string_view part : partsOf(*s)) {
        const auto v = parseLength(part, room, basisOf(room, along));
        if (!v || at >= all_.size()) return;
        if (!(all_[at].*to)) all_[at].*to = v;
        ++at;
      }
    };
    spread("x", Along::X, &Character::x);
    spread("y", Along::Y, &Character::y);
    spread("dx", Along::X, &Character::dx);
    spread("dy", Along::Y, &Character::dy);
    if (const auto turns = numbersOf(e.attributeOrEmpty("rotate")); !turns.empty()) {
      for (size_t i = begin; i < all_.size(); ++i) {
        if (!all_[i].rotate) all_[i].rotate = turns[std::min(i - begin, turns.size() - 1)];
      }
    }
  }

  static std::vector<std::string_view> partsOf(std::string_view s) {
    std::vector<std::string_view> out;
    const auto isBetween = [](char c) { return dom::isHtmlSpace(c) || c == ','; };
    for (size_t i = 0; i < s.size();) {
      while (i < s.size() && isBetween(s[i])) ++i;
      size_t end = i;
      while (end < s.size() && !isBetween(s[end])) ++end;
      if (end > i) out.push_back(s.substr(i, end - i));
      i = end;
    }
    return out;
  }

  void addText(const std::string& text, bool isPreserved) {
    for (size_t i = 0; i < text.size() && all_.size() < kMaxCharacters;) {
      size_t end = i + 1;
      while (end < text.size() && (static_cast<uint8_t>(text[end]) & 0xC0) == 0x80) ++end;
      std::string one = text.substr(i, end - i);
      i = end;
      if (one.size() == 1 && dom::isHtmlSpace(one[0])) {
        if (!isPreserved && (all_.empty() || all_.back().text == " ")) continue;
        one = " ";
      }
      all_.push_back({std::move(one), pieces_.size() - 1, {}, {}, {}, {}, {}});
    }
  }

  // ---- Where it goes ----

  struct Segment {
    size_t begin = 0, end = 0;
    double x = 0, y = 0, rotate = 0;
    double width = 0;
    gfx::TextLine line;
    double scale = 1;  // from what it was shaped at
    const gfx::Font* font = nullptr;
    bool isShown = true;
  };

  // Text that is tiny in its own coordinates may still be large on the screen.
  void shape(Segment& s) const {
    const Piece& p = pieces_[all_[s.begin].piece];
    std::string text;
    for (size_t i = s.begin; i < s.end; ++i) text += all_[i].text;
    ComputedStyle style = *p.style;
    if (!(style.fontSize > 0)) return;
    const float by = style.fontSize < 48 ? 48 / style.fontSize : 1;
    style.fontSize *= by;
    style.letterSpacing = (style.letterSpacing + extra_) * by;
    style.wordSpacing *= by;
    s.line = shapeLine(tree_.fonts(), style, text);
    s.scale = 1 / static_cast<double>(by);
    s.width = static_cast<double>(s.line.width) * s.scale * stretch_;
    s.font = s.line.runs.empty() ? nullptr : s.line.runs[0].font;
  }

  bool startsSegment(size_t i) const {
    const Character& c = all_[i];
    return c.x || c.y || c.dx || c.dy || c.rotate || c.piece != all_[i - 1].piece || pieces_[c.piece].path >= 0;
  }

  std::vector<Segment> segments() const {
    std::vector<Segment> out;
    for (size_t i = 0; i < all_.size(); ++i) {
      if (i == 0 || startsSegment(i)) out.push_back({.begin = i, .end = i, .line = {}});
      out.back().end = i + 1;
    }
    for (Segment& s : out) shape(s);
    return out;
  }

  // So that all of it is this long.
  void fit(double wanted, bool stretches) {
    double width = 0;
    for (const Segment& s : segments()) width += s.width;
    if (!(width > 0)) return;
    if (stretches) {
      stretch_ = wanted / width;
    } else if (all_.size() > 1) {
      extra_ = finite((wanted - width) / static_cast<double>(all_.size() - 1));
    }
  }

  // How far the baseline is moved down so that another line of the text is there.
  static double baselineOf(const ComputedStyle& s, const gfx::Font& font) {
    const Term& own = termsOf(s, Prop::AlignmentBaseline)[0];
    const std::string& word = own.isWord("auto") || own.isWord("baseline") ? termsOf(s, Prop::DominantBaseline)[0].text : own.text;
    const float size = s.fontSize;
    float up = 0;
    if (word == "middle") up = font.xHeight(size) / 2;
    if (word == "central") up = (font.emAscent(size) - font.emDescent(size)) / 2;
    if (word == "mathematical") up = font.ascent(size) / 2;
    if (word == "hanging") up = font.hangingBaseline(size);
    if (word == "text-top" || word == "text-before-edge" || word == "before-edge") up = font.ascent(size);
    if (word == "text-bottom" || word == "text-after-edge" || word == "after-edge") up = -font.descent(size);
    if (word == "ideographic") up = font.ideographicBaseline(size);
    return static_cast<double>(up);
  }

  void place(std::vector<SvgNode>& out) {
    std::vector<Segment> parts = segments();
    double x = 0, y = 0;
    for (size_t first = 0; first < parts.size();) {
      // Up to the next place that is given.
      size_t last = first + 1;
      const auto pathOf = [&](size_t i) { return pieces_[all_[parts[i].begin].piece].path; };
      while (last < parts.size() && !all_[parts[last].begin].x && !all_[parts[last].begin].y && pathOf(last) == pathOf(first)) ++last;
      const int path = pathOf(first);
      const Character& start = all_[parts[first].begin];
      x = path >= 0 ? start.x.value_or(0) + paths_[static_cast<size_t>(path)].start : start.x.value_or(x);
      if (path >= 0) y = 0;
      y = start.y && path < 0 ? *start.y : y;
      double left = 1e30, right = -1e30;
      for (size_t i = first; i < last; ++i) {
        Segment& s = parts[i];
        const Character& c = all_[s.begin];
        x += c.dx.value_or(0);
        y += c.dy.value_or(0);
        s.x = x;
        s.y = y;
        s.rotate = c.rotate.value_or(0) * std::numbers::pi / 180;
        x += s.width;
        left = std::min({left, s.x, x});
        right = std::max({right, s.x, x});
      }
      const ComputedStyle& style = *pieces_[start.piece].style;
      const std::string& anchor = termsOf(style, Prop::TextAnchor)[0].text;
      const bool isRtl = style.direction == Direction::Rtl;
      const double from = left + (right - left) * (anchor == "middle" ? 0.5 : (anchor == "end") != isRtl ? 1 : 0);
      const double by = parts[first].x - from;
      for (size_t i = first; i < last; ++i) parts[i].x += by;
      x += by;
      if (path >= 0) {
        const Guide& a = paths_[static_cast<size_t>(path)];
        for (size_t i = first; i < last; ++i) {
          Segment& s = parts[i];
          const double middle = s.x + s.width / 2;
          s.isShown = middle >= 0 && middle <= a.measure.length();
          const auto at = a.measure.at(std::clamp(middle, 0.0, a.measure.length()));
          s.rotate += at.angle;
          s.x = at.point.x - std::cos(at.angle) * s.width / 2 - std::sin(at.angle) * s.y;
          s.y = at.point.y - std::sin(at.angle) * s.width / 2 + std::cos(at.angle) * s.y;
        }
        x = 0;
      }
      first = last;
    }
    for (const Segment& s : parts) {
      if (s.isShown && s.font && tree_.mayAdd()) emit(s, out);
    }
  }

  void emit(const Segment& s, std::vector<SvgNode>& out) {
    const Piece& p = pieces_[all_[s.begin].piece];
    const ComputedStyle& style = *p.style;
    const float size = style.fontSize;
    const double down = baselineOf(style, *s.font) - static_cast<double>(p.up);
    const Affine to = Affine::translation(s.x, s.y) * Affine::rotation(s.rotate) * Affine::translation(0, down) * Affine::scaling(stretch_, 1);
    SvgNode n;
    n.element = p.element;
    const auto shaped = static_cast<float>(static_cast<double>(size) / s.scale);
    for (const auto& run : s.line.runs) {
      for (const gfx::ShapedGlyph& g : run.text.glyphs) {
        const Path glyph = run.font->outline(g.id, shaped);
        if (!glyph.empty()) n.path.append(glyph, to * Affine::scaling(s.scale, s.scale) * Affine::translation(static_cast<double>(run.x + g.x), static_cast<double>(g.y)));
      }
    }
    const double width = s.width / stretch_;
    const auto line = [&](float y) {
      const auto thick = static_cast<double>(s.font->underlineThickness(size));
      Path r;
      r.addRect(0, static_cast<double>(y), width, thick);
      n.path.append(r, to);
    };
    if (p.lines.underline) line(s.font->underlinePosition(size));
    if (p.lines.overline) line(-s.font->ascent(size));
    if (p.lines.lineThrough) line(-s.font->xHeight(size) / 2);
    const float ascent = s.font->ascent(size);
    n.textBox = mapped({0, -ascent, finite(width), ascent + s.font->descent(size)}, to);
    tree_.look(n, style);
    n.fillRule = gfx::FillRule::NonZero;
    out.push_back(std::move(n));
  }

  const Room& room_;
  TextTree& tree_;
  std::vector<Piece> pieces_;
  std::vector<Character> all_;
  std::vector<Guide> paths_;
  float extra_ = 0;       // between characters
  double stretch_ = 1;    // of the characters themselves
};

}  // namespace

void addText(const Element& text, const std::shared_ptr<const ComputedStyle>& style, const Room& room, TextTree& tree, std::vector<SvgNode>& out) {
  TextLayout(room, tree).run(text, style, out);
}

}  // namespace twb::layout::svg
