// Text in a <canvas>.

#include <algorithm>
#include <cmath>

#include "base/strings.h"
#include "bindings/canvas.h"
#include "bindings/glue.h"
#include "css/font_face.h"
#include "css/serialize.h"

namespace twb::bindings {

using namespace js;
using gfx::Affine;

namespace {

// Outlines are made at this size, and are as exact at every other one.
constexpr float kOutlineSize = 256;
constexpr float kLargest = 512, kSmallest = 1;  // that text is shaped at

struct Prepared {
  gfx::TextLine line;
  double scale = 1;  // from what it was shaped at
  double width = 0, x = 0, y = 0;  // where the baseline starts, from the place that was asked for
  double ascent = 0, descent = 0, emAscent = 0, emDescent = 0, hanging = 0, ideographic = 0;  // of the font
};

bool isRtl(const CanvasContext& self) {
  const std::string& direction = self.states.back().direction;
  if (direction != "inherit") return direction == "rtl";
  for (const dom::Node* n = self.element(); n; n = n->parent()) {
    const dom::Element* e = dom::asElement(n);
    const std::string* dir = e ? e->attribute("dir") : nullptr;
    if (dir && equalsIgnoreAsciiCase(*dir, "rtl")) return true;
    if (dir && equalsIgnoreAsciiCase(*dir, "ltr")) return false;
  }
  return false;
}

Prepared prepare(Context& c, CanvasContext& self, std::string text) {
  const CanvasState& s = self.states.back();
  std::erase(text, '\0');
  for (char& ch : text) {
    if (ch == '\t' || ch == '\n' || ch == '\f' || ch == '\r') ch = ' ';
  }
  Prepared out;
  css::ComputedStyle font = s.font;
  const bool rtl = isRtl(self);
  font.direction = rtl ? css::Direction::Rtl : css::Direction::Ltr;
  const float size = font.fontSize;
  font.fontSize = std::clamp(size, kSmallest, kLargest);
  out.scale = static_cast<double>(size / font.fontSize);
  if (out.scale > 0) {
    font.letterSpacing /= static_cast<float>(out.scale);
    font.wordSpacing /= static_cast<float>(out.scale);
  }
  out.line = c.client().shapeText(font, text);
  out.width = static_cast<double>(out.line.width) * out.scale;
  if (const gfx::Font* f = c.client().fontOf(font)) {
    out.ascent = static_cast<double>(f->ascent(font.fontSize)) * out.scale;
    out.descent = static_cast<double>(f->descent(font.fontSize)) * out.scale;
    out.emAscent = static_cast<double>(f->emAscent(size));
    out.emDescent = static_cast<double>(f->emDescent(size));
    out.hanging = static_cast<double>(f->hangingBaseline(font.fontSize)) * out.scale;
    out.ideographic = static_cast<double>(f->ideographicBaseline(font.fontSize)) * out.scale;
  }

  const bool isRight = s.align == "right" || s.align == (rtl ? "start" : "end");
  out.x = s.align == "center" ? -out.width / 2 : isRight ? -out.width : 0;
  if (s.baseline == "top") out.y = out.emAscent;
  if (s.baseline == "hanging") out.y = out.hanging;
  if (s.baseline == "middle") out.y = (out.emAscent - out.emDescent) / 2;
  if (s.baseline == "ideographic") out.y = out.ideographic;
  if (s.baseline == "bottom") out.y = -out.emDescent;
  return out;
}

// As it was shaped, with the start of the baseline at the origin.
gfx::Path outlineOf(const gfx::TextLine& line, float fontSize) {
  const double by = static_cast<double>(std::clamp(fontSize, kSmallest, kLargest) / kOutlineSize);
  gfx::Path out;
  for (const auto& run : line.runs) {
    for (const gfx::ShapedGlyph& g : run.text.glyphs) {
      const Affine place = Affine::translation(static_cast<double>(run.x + g.x), static_cast<double>(g.y));
      out.append(run.font->outline(g.id, kOutlineSize), place * Affine::scaling(by, by));
    }
  }
  return out;
}

}  // namespace

void drawText(Context& c, CanvasContext& self, const std::string& text, double x, double y, std::optional<double> maxWidth, bool isStroke) {
  if (!std::isfinite(x) || !std::isfinite(y) || (maxWidth && !(*maxWidth > 0 && std::isfinite(*maxWidth)))) return;
  const CanvasState& s = self.state();
  const Prepared p = prepare(c, self, text);
  if (p.line.runs.empty() || !(s.font.fontSize > 0)) return;
  const gfx::Path shape = outlineOf(p.line, s.font.fontSize);
  const double narrower = maxWidth && p.width > *maxWidth ? *maxWidth / p.width : 1;
  const Affine place = Affine::translation(x + p.x * narrower, y + p.y) * Affine::scaling(narrower * p.scale, p.scale);
  if (isStroke) return paintShape(c, self, strokeOf(s, shape.transformed(place)), gfx::FillRule::NonZero, s.stroke);
  paintShape(c, self, shape.transformed(s.transform * place).flatten(kCanvasTolerance), gfx::FillRule::NonZero, s.fill);
}

TextMetrics* Canvas2D_measureText(Context& c, CanvasContext& self, const std::string& text) {
  const Prepared p = prepare(c, self, text);
  auto* m = c.make<TextMetrics>(Id::TextMetrics);
  m->width = p.width;
  const gfx::Path shape = outlineOf(p.line, self.state().font.fontSize);
  if (const auto box = shape.transformed(Affine::scaling(p.scale, p.scale)).bounds()) {
    m->left = -(p.x + static_cast<double>(box->x));
    m->right = p.x + static_cast<double>(box->right());
    m->ascent = -(p.y + static_cast<double>(box->y));
    m->descent = p.y + static_cast<double>(box->bottom());
  }
  m->fontAscent = p.ascent - p.y;
  m->fontDescent = p.descent + p.y;
  m->emAscent = p.emAscent - p.y;
  m->emDescent = p.emDescent + p.y;
  m->hanging = p.hanging - p.y;
  m->alphabetic = -p.y;
  m->ideographic = p.ideographic - p.y;
  return m;
}
void Canvas2D_fillText(Context& c, CanvasContext& self, const std::string& text, double x, double y, const std::optional<double>& maxWidth) {
  drawText(c, self, text, x, y, maxWidth, false);
}
void Canvas2D_strokeText(Context& c, CanvasContext& self, const std::string& text, double x, double y, const std::optional<double>& maxWidth) {
  drawText(c, self, text, x, y, maxWidth, true);
}

double TextMetrics_width(Context&, TextMetrics& self) { return self.width; }
double TextMetrics_actualBoundingBoxLeft(Context&, TextMetrics& self) { return self.left; }
double TextMetrics_actualBoundingBoxRight(Context&, TextMetrics& self) { return self.right; }
double TextMetrics_fontBoundingBoxAscent(Context&, TextMetrics& self) { return self.fontAscent; }
double TextMetrics_fontBoundingBoxDescent(Context&, TextMetrics& self) { return self.fontDescent; }
double TextMetrics_actualBoundingBoxAscent(Context&, TextMetrics& self) { return self.ascent; }
double TextMetrics_actualBoundingBoxDescent(Context&, TextMetrics& self) { return self.descent; }
double TextMetrics_emHeightAscent(Context&, TextMetrics& self) { return self.emAscent; }
double TextMetrics_emHeightDescent(Context&, TextMetrics& self) { return self.emDescent; }
double TextMetrics_hangingBaseline(Context&, TextMetrics& self) { return self.hanging; }
double TextMetrics_alphabeticBaseline(Context&, TextMetrics& self) { return self.alphabetic; }
double TextMetrics_ideographicBaseline(Context&, TextMetrics& self) { return self.ideographic; }

// ---- The font ----

namespace {

css::ComputedStyle parentStyle(Context& c, const CanvasContext& self) {
  dom::Element* const e = self.element();
  std::optional<css::ComputedStyle> style;
  if (e && e->isConnected()) style = c.client().style(*e, std::nullopt);
  if (style) return *style;
  css::ComputedStyle other;
  other.fontSize = 10;
  other.fontFamilies = {"sans-serif"};
  return other;
}

std::string textOf(const css::ComputedStyle& font) {
  std::string out;
  if (font.italic) out += "italic ";
  if (font.fontWeight == 700) {
    out += "bold ";
  } else if (font.fontWeight != 400) {
    out += std::to_string(font.fontWeight) + " ";
  }
  return out + css::serialize(css::Prop::FontSize, font) + " " + css::serialize(css::Prop::FontFamily, font);
}

std::string_view cssTrimmed(std::string_view s) {
  constexpr std::string_view kSpace = " \t\n\r\f";
  const size_t begin = s.find_first_not_of(kSpace);
  return begin == std::string_view::npos ? std::string_view() : s.substr(begin, s.find_last_not_of(kSpace) + 1 - begin);
}

// "0px" and so on. Nothing if it is no length.
std::optional<double> lengthFrom(Context& c, CanvasContext& self, const std::string& text, std::string& out) {
  const css::TokenList tokens = css::tokenize(text);
  css::Reader r(tokens.tokens);
  css::ParseContext context;
  css::Value v;
  if (!css::parseNumeric(r, css::kLength, context, v) || !r.done()) return std::nullopt;
  css::LengthContext lengths;
  lengths.em = self.state().font.fontSize;
  lengths.viewport = c.client().viewport();
  const css::Length l = css::toLength(v, lengths);
  out = toAsciiLower(cssTrimmed(text));
  if (out == "0") out = "0px";
  return static_cast<double>(l.px);
}

}  // namespace

bool setCanvasFont(Context& c, CanvasContext& self, const std::string& text) {
  // Only some of them depend on what is around the canvas.
  const std::string lower = toAsciiLower(text);
  static constexpr std::string_view kRelative[] = {"em", "ex", "ch", "%", "larger", "smaller", "bolder", "lighter", "ic", "cap", "lh"};
  const bool isRelative = std::any_of(std::begin(kRelative), std::end(kRelative), [&](std::string_view s) { return lower.find(s) != std::string::npos; });
  const css::ComputedStyle parent = isRelative ? parentStyle(c, self) : css::ComputedStyle();
  auto style = css::parseFont(text, parent);
  if (!style) return false;
  CanvasState& s = self.state();
  s.font = std::move(*style);
  s.fontText = textOf(s.font);
  // These may be in em.
  std::string same;
  if (const auto px = lengthFrom(c, self, s.letterSpacing, same)) s.font.letterSpacing = static_cast<float>(*px);
  if (const auto px = lengthFrom(c, self, s.wordSpacing, same)) s.font.wordSpacing = static_cast<float>(*px);
  return true;
}
std::string Canvas2D_font(Context&, CanvasContext& self) { return self.state().fontText; }
void Canvas2D_set_font(Context& c, CanvasContext& self, const std::string& value) {
  if (value != self.state().fontText) setCanvasFont(c, self, value);
}

std::string Canvas2D_letterSpacing(Context&, CanvasContext& self) { return self.state().letterSpacing; }
void Canvas2D_set_letterSpacing(Context& c, CanvasContext& self, const std::string& value) {
  std::string text;
  const auto px = lengthFrom(c, self, value, text);
  if (!px) return;
  self.state().letterSpacing = text;
  self.state().font.letterSpacing = static_cast<float>(*px);
}
std::string Canvas2D_wordSpacing(Context&, CanvasContext& self) { return self.state().wordSpacing; }
void Canvas2D_set_wordSpacing(Context& c, CanvasContext& self, const std::string& value) {
  std::string text;
  const auto px = lengthFrom(c, self, value, text);
  if (!px) return;
  self.state().wordSpacing = text;
  self.state().font.wordSpacing = static_cast<float>(*px);
}

// Attributes that are one of a few words. Others are ignored.
#define TWB_CANVAS_WORD(name, field, ...)                                                          \
  std::string Canvas2D_##name(Context&, CanvasContext& self) { return self.state().field; }        \
  void Canvas2D_set_##name(Context&, CanvasContext& self, const std::string& value) {              \
    static constexpr std::string_view kWords[] = {__VA_ARGS__};                                    \
    if (std::find(std::begin(kWords), std::end(kWords), value) != std::end(kWords)) self.state().field = value; \
  }
TWB_CANVAS_WORD(textAlign, align, "start", "end", "left", "right", "center")
TWB_CANVAS_WORD(textBaseline, baseline, "top", "hanging", "middle", "alphabetic", "ideographic", "bottom")
TWB_CANVAS_WORD(direction, direction, "ltr", "rtl", "inherit")
TWB_CANVAS_WORD(fontKerning, kerning, "auto", "normal", "none")
TWB_CANVAS_WORD(fontStretch, stretch, "ultra-condensed", "extra-condensed", "condensed", "semi-condensed", "normal", "semi-expanded", "expanded",
                "extra-expanded", "ultra-expanded")
TWB_CANVAS_WORD(fontVariantCaps, caps, "normal", "small-caps", "all-small-caps", "petite-caps", "all-petite-caps", "unicase", "titling-caps")
TWB_CANVAS_WORD(textRendering, rendering, "auto", "optimizeSpeed", "optimizeLegibility", "geometricPrecision")
TWB_CANVAS_WORD(imageSmoothingQuality, smoothing, "low", "medium", "high")
#undef TWB_CANVAS_WORD
std::string Canvas2D_lang(Context&, CanvasContext& self) { return self.state().lang; }
void Canvas2D_set_lang(Context&, CanvasContext& self, const std::string& value) { self.state().lang = value; }

}  // namespace twb::bindings
