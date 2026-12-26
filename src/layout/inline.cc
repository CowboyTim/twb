#include <unicode/casemap.h>
#include <unicode/ubidi.h>
#include <unicode/ubrk.h>
#include <unicode/uchar.h>
#include <unicode/utext.h>
#include <unicode/utf16.h>
#include <unicode/utf8.h>

#include <array>
#include <bitset>
#include <cmath>
#include <map>

#include "css/properties.h"
#include "css/terms.h"
#include "base/log.h"
#include "layout/layout.h"

namespace twb::layout {

using namespace css;

namespace {

constexpr std::string_view kObjectReplacement = "\uFFFC";
constexpr uint32_t kNoSource = UINT32_MAX;
constexpr std::string_view kZeroWidthSpace = "\u200B";

// The smallest unit that line breaking moves around.
struct Piece {
  enum class Kind { Text, Atomic, Open, Close, Break, Float, OutOfFlow };
  Kind kind = Kind::Text;
  Box* box = nullptr;
  uint32_t begin = 0, end = 0;  // in InlineContent::text
  bool breakBefore = false;     // a line may end just before this
  uint8_t level = 0;            // bidi level; odd is right to left
  const gfx::Font* font = nullptr;
  gfx::ShapedText shaped;
  float width = 0;
  float spaceWidth = 0;  // part of width that vanishes at the end of a line
  uint32_t source = 0;   // Break: where it was in the text of a form control
};

struct FontMetrics {
  float ascent = 0, descent = 0, lineHeight = 0;
};

FontMetrics metricsOf(BlockLayout& layout, const ComputedStyle& s) {
  FontMetrics m;
  const gfx::Font* f = layout.fonts().fontFor(s, FontProvider::kAnyCharacter);
  if (f && s.fontSize > 0) m = {f->ascent(s.fontSize), f->descent(s.fontSize), f->lineHeight(s.fontSize)};
  if (s.lineHeight.kind == LineHeight::Kind::Number) m.lineHeight = s.lineHeight.value * s.fontSize;
  if (s.lineHeight.kind == LineHeight::Kind::Pixels) m.lineHeight = s.lineHeight.value;
  return m;
}

bool collapsesSpaces(WhiteSpace w) {
  return w == WhiteSpace::Normal || w == WhiteSpace::Nowrap || w == WhiteSpace::PreLine;
}
bool keepsNewlines(WhiteSpace w) {
  return w == WhiteSpace::Pre || w == WhiteSpace::PreWrap || w == WhiteSpace::PreLine ||
         w == WhiteSpace::BreakSpaces;
}
bool wraps(WhiteSpace w) { return w != WhiteSpace::Nowrap && w != WhiteSpace::Pre; }

float leftEdge(const Box& b) { return b.margin.left + b.borderWidth.left + b.padding.left; }
float rightEdge(const Box& b) { return b.margin.right + b.borderWidth.right + b.padding.right; }

std::string transformed(const std::string& text, TextTransform transform) {
  if (transform == TextTransform::None) return text;
  std::string out;
  icu::StringByteSink<std::string> sink(&out);
  UErrorCode error = U_ZERO_ERROR;
  const icu::StringPiece in(text.data(), static_cast<int32_t>(text.size()));
  switch (transform) {
    case TextTransform::Uppercase:
      icu::CaseMap::utf8ToUpper("", 0, in, sink, nullptr, error);
      break;
    case TextTransform::Lowercase:
      icu::CaseMap::utf8ToLower("", 0, in, sink, nullptr, error);
      break;
    default:
      icu::CaseMap::utf8ToTitle("", U_TITLECASE_NO_LOWERCASE, nullptr, in, sink, nullptr, error);
      break;
  }
  return U_SUCCESS(error) ? out : text;
}

// Characters that need no glyph, so that no fallback font is looked for.
bool isInvisible(char32_t c) {
  return c <= 0x20 || c == 0xA0 || u_hasBinaryProperty(static_cast<UChar32>(c), UCHAR_DEFAULT_IGNORABLE_CODE_POINT);
}

// The offsets at which a line may be broken.
std::vector<bool> breakOpportunities(const std::string& text) {
  static UBreakIterator* const iterator = [] {
    UErrorCode error = U_ZERO_ERROR;
    UBreakIterator* it = ubrk_open(UBRK_LINE, "en", nullptr, 0, &error);
    TWB_CHECK(U_SUCCESS(error)) << u_errorName(error);
    return it;
  }();
  std::vector<bool> out(text.size() + 1);
  UErrorCode error = U_ZERO_ERROR;
  UText* source = utext_openUTF8(nullptr, text.data(), static_cast<int64_t>(text.size()), &error);
  ubrk_setUText(iterator, source, &error);
  if (U_SUCCESS(error)) {
    for (int32_t at = ubrk_first(iterator); at != UBRK_DONE; at = ubrk_next(iterator)) {
      out[static_cast<size_t>(at)] = true;
    }
  }
  utext_close(source);
  return out;
}

// The bidi level of every byte, or nothing if all text runs left to right.
std::vector<uint8_t> bidiLevels(const std::string& text, bool rtl) {
  const auto size = static_cast<int32_t>(text.size());
  bool needed = rtl;
  std::u16string wide;
  std::vector<int32_t> source;  // the byte offset of every UTF-16 unit
  for (int32_t i = 0; i < size;) {
    const int32_t start = i;
    UChar32 c;
    U8_NEXT_OR_FFFD(text.data(), i, size, c);
    needed |= c >= 0x590;
    for (const int unit : {0, 1}) {
      if (unit == 0) wide.push_back(U_IS_BMP(c) ? static_cast<char16_t>(c) : U16_LEAD(c));
      if (unit == 1 && !U_IS_BMP(c)) wide.push_back(U16_TRAIL(c));
      if (unit == 0 || !U_IS_BMP(c)) source.push_back(start);
    }
  }
  if (!needed || wide.empty()) return {};
  std::vector<uint8_t> out(text.size());
  UErrorCode error = U_ZERO_ERROR;
  UBiDi* bidi = ubidi_open();
  ubidi_setPara(bidi, wide.data(), static_cast<int32_t>(wide.size()), rtl ? 1 : 0, nullptr, &error);
  if (const UBiDiLevel* levels = ubidi_getLevels(bidi, &error); U_SUCCESS(error)) {
    source.push_back(size);
    for (size_t i = 0; i < wide.size(); ++i) {
      for (int32_t b = source[i]; b < source[i + 1]; ++b) out[static_cast<size_t>(b)] = levels[i];
    }
  }
  ubidi_close(bidi);
  return out;
}

}  // namespace

struct InlineContent {
  std::string text;
  std::vector<Piece> pieces;
  // Where each byte was in the text of its node or form control.
  std::vector<uint32_t> sources;
};

namespace {

gfx::ShapedText shapeText(const gfx::Font& font, const ComputedStyle& s, std::string_view text, bool isRtl) {
  if (!(s.fontSize > 0)) return {};
  gfx::ShapedText out = font.shape(text, s.fontSize, isRtl);
  if (s.letterSpacing == 0 && s.wordSpacing == 0) return out;
  float shift = 0;
  for (size_t i = 0; i < out.glyphs.size(); ++i) {
    gfx::ShapedGlyph& g = out.glyphs[i];
    g.x += shift;
    const bool endsCluster = i + 1 == out.glyphs.size() || out.glyphs[i + 1].cluster != g.cluster;
    float extra = endsCluster ? s.letterSpacing : 0;
    if (g.cluster < text.size() && text[g.cluster] == ' ') extra += s.wordSpacing;
    g.advance += extra;
    shift += extra;
  }
  out.width += shift;
  return out;
}

// Turns the inline boxes in a block into pieces.
class Collector {
 public:
  Collector(BlockLayout& layout, const Box& block, InlineContent& out)
      : layout_(layout), block_(block), out_(out) {}

  void run() {
    for (const auto& child : block_.children) collect(*child);
    const auto breaks = breakOpportunities(out_.text);
    const auto levels = bidiLevels(out_.text, block_.style->direction == Direction::Rtl);
    std::vector<Piece> raw = std::move(out_.pieces);
    out_.pieces.clear();
    for (Piece& p : raw) {
      if (!levels.empty() && p.begin < levels.size()) p.level = levels[p.begin];
      if (p.kind == Piece::Kind::Text) {
        splitText(p, breaks, levels);
      } else {
        if (p.kind == Piece::Kind::Atomic) markBreak(p, breaks[p.begin]);
        out_.pieces.push_back(std::move(p));
      }
      if (out_.pieces.empty()) continue;
      const Piece& last = out_.pieces.back();
      const bool takesPart = last.kind == Piece::Kind::Text || last.kind == Piece::Kind::Atomic;
      if (takesPart) lastWraps_ = wraps(styleAround(last).whiteSpace);
    }
  }

 private:
  static const ComputedStyle& styleAround(const Piece& p) {
    return p.kind == Piece::Kind::Atomic ? *p.box->parent->style : *p.box->style;
  }

  Piece& add(Piece::Kind kind, Box& box) {
    Piece p;
    p.kind = kind;
    p.box = &box;
    p.begin = p.end = static_cast<uint32_t>(out_.text.size());
    out_.pieces.push_back(std::move(p));
    return out_.pieces.back();
  }

  void collect(Box& box) {
    if (box.isOutOfFlow()) {
      add(Piece::Kind::OutOfFlow, box);
    } else if (box.isFloating()) {
      add(Piece::Kind::Float, box);
    } else if (box.kind == Box::Kind::Text) {
      collectText(box);
    } else if (box.kind == Box::Kind::Break) {
      add(Piece::Kind::Break, box);
      afterSpace_ = true;
    } else if (box.kind == Box::Kind::WordBreak) {
      Piece& p = add(Piece::Kind::Text, box);
      out_.text += kZeroWidthSpace;
      p.end = static_cast<uint32_t>(out_.text.size());
    } else if (box.isAtomic()) {
      Piece& p = add(Piece::Kind::Atomic, box);
      out_.text += kObjectReplacement;
      p.end = static_cast<uint32_t>(out_.text.size());
      afterSpace_ = false;
    } else {
      add(Piece::Kind::Open, box);
      for (const auto& child : box.children) collect(*child);
      add(Piece::Kind::Close, box);
    }
  }

  void collectText(Box& box) {
    const ComputedStyle& s = *box.style;
    const bool collapse = collapsesSpaces(s.whiteSpace);
    const bool newlines = keepsNewlines(s.whiteSpace);
    std::string text = transformed(box.text, s.textTransform);
    // Positions in the text have to stay the same.
    if (box.isControlText && text.size() != box.text.size()) text = box.text;
    const bool hasSource = box.isControlText || dom::asText(box.node);
    if (hasSource) out_.sources.resize(out_.text.size(), kNoSource);
    auto start = static_cast<uint32_t>(out_.text.size());
    const auto flush = [&] {
      const auto end = static_cast<uint32_t>(out_.text.size());
      if (end > start) {
        Piece& p = add(Piece::Kind::Text, box);
        p.begin = start;
        p.end = end;
      }
    };
    size_t column = 0;
    for (size_t i = 0; i < text.size(); ++i) {
      const char c = text[i];
      if (c == '\r' && i + 1 < text.size() && text[i + 1] == '\n') continue;
      if (newlines && (c == '\n' || c == '\r')) {
        flush();
        add(Piece::Kind::Break, box).source = static_cast<uint32_t>(i);
        start = static_cast<uint32_t>(out_.text.size());
        afterSpace_ = true;
        column = 0;
      } else if (dom::isHtmlSpace(c) && collapse) {
        if (!afterSpace_) out_.text += ' ';
        afterSpace_ = true;
      } else if (c == '\t') {
        const size_t tab = std::max<size_t>(s.tabSize, 1);
        const size_t count = tab - column % tab;
        out_.text.append(count, ' ');
        column += count;
        afterSpace_ = false;
      } else if (text.compare(i, 2, "\u00AD") == 0) {
        ++i;  // soft hyphens are not supported yet, so leave them out
      } else {
        out_.text += dom::isHtmlSpace(c) ? ' ' : c;
        column += U8_IS_TRAIL(c) ? 0 : 1;
        afterSpace_ = false;
      }
      if (hasSource) out_.sources.resize(out_.text.size(), static_cast<uint32_t>(std::min(i, box.text.size() - 1)));
    }
    flush();
  }

  // A break before a piece comes before the tags that open around it, too.
  void markBreak(Piece& piece, bool allowed) {
    if (!allowed || !lastWraps_ || out_.pieces.empty()) return;
    size_t at = out_.pieces.size();
    while (at > 0 && out_.pieces[at - 1].kind == Piece::Kind::Open) --at;
    (at == out_.pieces.size() ? piece : out_.pieces[at]).breakBefore = true;
  }

  void splitText(const Piece& whole, const std::vector<bool>& breaks,
                 const std::vector<uint8_t>& levels) {
    const std::string& text = out_.text;
    uint32_t start = whole.begin;
    const gfx::Font* font = nullptr;
    const auto emit = [&](uint32_t end) {
      if (end == start) return;
      Piece p;
      p.box = whole.box;
      p.begin = start;
      p.end = end;
      p.level = levels.empty() ? 0 : levels[start];
      p.font = font;
      shapePiece(p, text);
      markBreak(p, breaks[start]);
      out_.pieces.push_back(std::move(p));
      lastWraps_ = wraps(whole.box->style->whiteSpace);
      start = end;
    };
    const ComputedStyle& s = *whole.box->style;
    // Each character gets the first font that has it, also after one that needed
    // another. The answers for the last ones are kept.
    struct Known {
      char32_t character;
      const gfx::Font* font;
    };
    std::array<Known, 128> known;
    std::bitset<128> isKnown;
    const auto fontFor = [&](char32_t c) {
      const size_t at = c % known.size();
      if (!isKnown[at] || known[at].character != c) {
        known[at] = {c, layout_.fonts().fontFor(s, c)};
        isKnown[at] = true;
      }
      return known[at].font;
    };
    for (auto i = static_cast<int32_t>(whole.begin); i < static_cast<int32_t>(whole.end);) {
      const auto at = static_cast<uint32_t>(i);
      UChar32 c;
      U8_NEXT_OR_FFFD(text.data(), i, static_cast<int32_t>(whole.end), c);
      if (at > start && (breaks[at] || (!levels.empty() && levels[at] != levels[at - 1]))) emit(at);
      const auto character = static_cast<char32_t>(c);
      if (font && isInvisible(character)) continue;
      const gfx::Font* better = fontFor(isInvisible(character) ? U' ' : character);
      if (font && better != font) emit(at);
      font = better;
    }
    emit(whole.end);
  }

 public:
  static void shapePiece(Piece& p, const std::string& text) {
    const ComputedStyle& s = *p.box->style;
    const std::string_view part = std::string_view(text).substr(p.begin, p.end - p.begin);
    p.shaped = p.font ? shapeText(*p.font, s, part, p.level & 1) : gfx::ShapedText();
    p.width = p.shaped.width;
    p.spaceWidth = 0;
    if (s.whiteSpace == WhiteSpace::BreakSpaces || s.whiteSpace == WhiteSpace::Pre) return;
    const size_t content = part.find_last_not_of(' ');
    const size_t spaces = content == std::string_view::npos ? 0 : content + 1;
    if (spaces == part.size()) return;
    for (const gfx::ShapedGlyph& g : p.shaped.glyphs) {
      if (g.cluster >= spaces) p.spaceWidth += g.advance;
    }
  }

 private:
  BlockLayout& layout_;
  const Box& block_;
  InlineContent& out_;
  bool afterSpace_ = true;  // so that spaces at the start vanish
  bool lastWraps_ = true;
};

}  // namespace

gfx::TextLine shapeLine(FontProvider& fonts, const ComputedStyle& style, const std::string& text) {
  const auto levels = bidiLevels(text, style.direction == Direction::Rtl);
  gfx::TextLine out;
  std::vector<UBiDiLevel> order;  // of each run
  const gfx::Font* font = nullptr;
  size_t start = 0;
  const auto emit = [&](size_t end) {
    if (end == start || !font) return;
    const uint8_t level = levels.empty() ? 0 : levels[start];
    out.runs.push_back({font, shapeText(*font, style, std::string_view(text).substr(start, end - start), level & 1), 0});
    order.push_back(level);
    start = end;
  };
  const auto size = static_cast<int32_t>(text.size());
  for (int32_t i = 0; i < size;) {
    const auto at = static_cast<size_t>(i);
    UChar32 c;
    U8_NEXT_OR_FFFD(text.data(), i, size, c);
    if (at > start && !levels.empty() && levels[at] != levels[at - 1]) emit(at);
    const auto character = static_cast<char32_t>(c);
    if (font && isInvisible(character)) continue;
    const gfx::Font* better = fonts.fontFor(style, isInvisible(character) ? U' ' : character);
    if (font && better != font) emit(at);
    font = better;
  }
  emit(text.size());
  std::vector<int32_t> map(order.size());
  ubidi_reorderVisual(order.data(), static_cast<int32_t>(order.size()), map.data());
  std::vector<gfx::TextLine::Run> runs;
  for (const int32_t from : map) {
    gfx::TextLine::Run& r = runs.emplace_back(std::move(out.runs[static_cast<size_t>(from)]));
    r.x = out.width;
    out.width += r.text.width;
  }
  out.runs = std::move(runs);
  return out;
}

namespace {

InlineContent& contentOf(BlockLayout& layout, Box& block) {
  if (!block.inlineContent) {
    block.inlineContent = std::make_unique<InlineContent>();
    Collector(layout, block, *block.inlineContent).run();
  }
  return *block.inlineContent;
}

void resolveInlineEdges(Box& box, float containerWidth) {
  const ComputedStyle& s = *box.style;
  const auto one = [&](const Length& l) { return l.isAuto ? 0.f : l.resolve(containerWidth); };
  // Vertical margins have no effect on inline boxes.
  box.margin = {0, one(s.margin.right), 0, one(s.margin.left)};
  box.padding = {one(s.padding.top), one(s.padding.right), one(s.padding.bottom), one(s.padding.left)};
  box.borderWidth = {s.border.top.width, s.border.right.width, s.border.bottom.width,
                     s.border.left.width};
}

class LineBuilder {
 public:
  LineBuilder(BlockLayout& layout, Box& block, float innerHeight, Floats& floats, float originX,
              float originY)
      : layout_(layout),
        block_(block),
        content_(takeContent(layout, block)),
        pieces_(content_.pieces),
        innerHeight_(innerHeight),
        floats_(floats),
        originX_(originX),
        originY_(originY),
        left_(block.contentX()),
        width_(block.contentWidth()),
        y_(block.contentY()) {}

  float run() {
    for (Piece& p : pieces_) measure(p);
    indent_ = block_.anonymous && block_.parent && block_.parent->blocks.size() > 0
                  ? 0
                  : block_.style->textIndent.resolve(width_);
    for (size_t i = 0; i < pieces_.size();) i = buildLine(i);
    return y_;
  }

 private:
  // Line breaking uses the pieces up.
  static InlineContent takeContent(BlockLayout& layout, Box& block) {
    InlineContent content = std::move(contentOf(layout, block));
    block.inlineContent.reset();
    return content;
  }

  // Makes room after a piece of text, or takes it away.
  static void widen(Piece& p, float by) {
    p.width += by;
    if (p.level & 1) {  // its end is on the left
      for (gfx::ShapedGlyph& g : p.shaped.glyphs) g.x += by;
    }
  }

  void measure(Piece& p) {
    switch (p.kind) {
      case Piece::Kind::Atomic:
        layout_.layoutAtomic(*p.box, width_, innerHeight_);
        p.width = p.box->width + p.box->margin.left + p.box->margin.right;
        break;
      case Piece::Kind::Open:
        resolveInlineEdges(*p.box, width_);
        p.width = leftEdge(*p.box);
        break;
      case Piece::Kind::Close:
        p.width = rightEdge(*p.box);
        break;
      default:
        break;
    }
  }

  static bool isVisible(const Piece& p) {
    return p.kind == Piece::Kind::Text || p.kind == Piece::Kind::Atomic || p.width != 0;
  }

  // One past the pieces that have to stay together with the first.
  size_t runEnd(size_t from) const {
    size_t i = from;
    while (i < pieces_.size()) {
      const Piece& p = pieces_[i];
      if (i > from && (p.breakBefore || p.kind == Piece::Kind::Break)) break;
      ++i;
      if (p.kind == Piece::Kind::Break) break;
    }
    return i;
  }

  void findSpace() {
    const float strut = metrics(*block_.style).lineHeight;
    const auto band = floats_.bandAt(originY_ + y_, strut, originX_ + left_, originX_ + left_ + width_);
    lineLeft_ = band.left - originX_;
    lineRight_ = std::max(lineLeft_, band.right - originX_);
    isNarrowed_ = band.left > originX_ + left_ || band.right < originX_ + left_ + width_;
  }

  // Builds one line and returns the index of the first piece after it.
  size_t buildLine(size_t begin) {
    findSpace();
    std::vector<Box*> laterFloats;
    float x = indent_;
    bool hasContent = false;
    size_t i = begin;
    while (i < pieces_.size()) {
      const size_t end = runEnd(i);
      float runWidth = 0, trailing = 0;
      for (size_t k = i; k < end; ++k) {
        const Piece& p = pieces_[k];
        runWidth += p.width;
        if (p.kind == Piece::Kind::Text && p.width > 0) {
          trailing = p.spaceWidth == p.width ? trailing + p.width : p.spaceWidth;
        } else if (isVisible(p)) {
          trailing = 0;
        }
      }
      // Rounding must not break what was measured to fit exactly.
      const float available = lineRight_ - lineLeft_ - x + 0.01f;
      if (runWidth > trailing && runWidth - trailing > available) {
        if (splitWord(i, end, available, hasContent)) continue;
        if (hasContent) break;
        if (isNarrowed_) {
          // Not even one word fits next to the floats, so go below them.
          const float next = floats_.nextEdge(originY_ + y_) - originY_;
          if (next > y_) {
            y_ = next;
            findSpace();
            continue;
          }
        }
      }
      for (size_t k = i; k < end; ++k) {
        Piece& p = pieces_[k];
        if (p.kind == Piece::Kind::Float) {
          // Beside this line if there is room, else below it.
          const ContentSizes sizes = layout_.contentSizes(*p.box);
          const float outer = sizes.max + p.box->margin.left + p.box->margin.right;
          if (!hasContent || x + outer <= lineRight_ - lineLeft_) {
            layout_.placeFloat(*p.box, block_, floats_, originX_, originY_, y_);
            findSpace();
          } else {
            laterFloats.push_back(p.box);
          }
        } else if (p.kind == Piece::Kind::OutOfFlow) {
          layout_.addOutOfFlow(*p.box, block_, lineLeft_ + x, y_);
        }
        x += p.width;
        hasContent |= isVisible(p);
      }
      i = end;
      if (pieces_[end - 1].kind == Piece::Kind::Break) {
        hasContent = true;
        break;
      }
    }
    finishLine(begin, i, hasContent);
    if (hasContent) indent_ = 0;
    for (Box* f : laterFloats) {
      layout_.placeFloat(*f, block_, floats_, originX_, originY_, y_);
    }
    return i;
  }

  // Splits a word that is too long, if its style permits. Returns whether the
  // pieces changed.
  bool splitWord(size_t begin, size_t end, float available, bool lineHasContent) {
    for (size_t k = begin; k < end; ++k) {
      Piece& p = pieces_[k];
      if (p.kind != Piece::Kind::Text || p.width - p.spaceWidth <= available) {
        available -= p.width;
        continue;
      }
      const ComputedStyle& s = *p.box->style;
      const bool anywhere = s.wordBreak == WordBreak::BreakAll;
      const bool ifNeeded = s.overflowWrap != OverflowWrap::Normal && !lineHasContent && !isNarrowed_;
      if (!wraps(s.whiteSpace) || (!anywhere && !ifNeeded)) return false;
      // Widths by cluster, in the order of the text.
      std::map<uint32_t, float> clusters;
      for (const auto& g : p.shaped.glyphs) clusters[g.cluster] += g.advance;
      uint32_t cut = 0;
      float width = 0;
      const bool mustAdvance = !lineHasContent && k == begin;
      for (auto it = clusters.begin(); it != clusters.end(); ++it) {
        width += it->second;
        if (width > available && !(mustAdvance && it == clusters.begin())) {
          cut = it->first;
          break;
        }
      }
      if (cut == 0) return false;
      Piece rest = p;
      rest.begin = p.begin + cut;
      p.end = rest.begin;
      rest.breakBefore = true;
      Collector::shapePiece(p, content_.text);
      Collector::shapePiece(rest, content_.text);
      pieces_.insert(pieces_.begin() + static_cast<std::ptrdiff_t>(k) + 1, std::move(rest));
      return true;
    }
    return false;
  }

  // ---- Vertical metrics ----

  FontMetrics metrics(const ComputedStyle& s) { return metricsOf(layout_, s); }

  // How far down a box's baseline is from that of the line.
  float baselineShift(const Box& box) {
    if (&box == &block_ || box.kind == Box::Kind::Block) return 0;
    const Box& parent = *box.parent;
    return (&parent == &block_ ? 0 : baselineShift(parent)) + ownShift(box);
  }

  float ownShift(const Box& box) {
    const ComputedStyle& s = *box.style;
    const ComputedStyle& around = *box.parent->style;
    switch (s.verticalAlign) {
      case VerticalAlign::Sub:
        return around.fontSize * 0.2f;
      case VerticalAlign::Super:
        return -around.fontSize * 0.34f;
      case VerticalAlign::Length:
        return -s.verticalAlignLength.resolve(metrics(s).lineHeight);
      case VerticalAlign::TextTop:
        return metrics(s).ascent - metrics(around).ascent;
      case VerticalAlign::TextBottom:
        return metrics(around).descent - metrics(s).descent;
      default:
        return 0;
    }
  }

  // The distance from an inline-block's margin top to its baseline: that of
  // its last line, or its bottom edge if it has none.
  static std::optional<float> lastBaseline(const Box& box) {
    if (box.inside != Box::Inside::Flow) return firstBaseline(box);
    if (!box.lines.empty()) return box.lines.back().baseline;
    for (auto it = box.blocks.rbegin(); it != box.blocks.rend(); ++it) {
      if (const auto b = lastBaseline(**it)) return (*it)->y + *b;
    }
    return std::nullopt;
  }

  struct Extent {
    float top = 0, bottom = 0;  // relative to the line's baseline
    void include(float t, float b) {
      top = std::min(top, t);
      bottom = std::max(bottom, b);
    }
  };

  void includeText(Extent& e, const ComputedStyle& s, float shift) {
    const FontMetrics m = metrics(s);
    const float half = (m.lineHeight - m.ascent - m.descent) / 2;
    e.include(shift - m.ascent - half, shift + m.descent + half);
  }

  // The top of an atomic box's margin area relative to the baseline.
  float atomicTop(const Box& box, float marginHeight) {
    const Box& parent = *box.parent;
    const float around = &parent == &block_ ? 0 : baselineShift(parent);
    const ComputedStyle& s = *parent.style;
    switch (box.style->verticalAlign) {
      case VerticalAlign::Middle: {
        const gfx::Font* f = layout_.fonts().fontFor(s, FontProvider::kAnyCharacter);
        return around - (f ? f->xHeight(s.fontSize) / 2 : 0) - marginHeight / 2;
      }
      case VerticalAlign::TextTop:
        return around - metrics(s).ascent;
      case VerticalAlign::TextBottom:
        return around + metrics(s).descent - marginHeight;
      default: {
        float baseline = marginHeight;
        const dom::Element* e = dom::asElement(box.node);
        if (box.kind == Box::Kind::Block && (box.style->overflowX == Overflow::Visible || (e && e->isHtml("input")))) {
          if (const auto b = lastBaseline(box)) baseline = box.margin.top + *b;
        }
        return around + ownShift(box) - baseline;
      }
    }
  }

  static bool alignsToLine(const Box& b) {
    return b.style->verticalAlign == VerticalAlign::Top || b.style->verticalAlign == VerticalAlign::Bottom;
  }

  // ---- Finishing ----

  void finishLine(size_t begin, size_t end, bool hasContent) {
    std::vector<Box*> continued = open_;
    for (size_t i = begin; i < end; ++i) {
      if (pieces_[i].kind == Piece::Kind::Open) open_.push_back(pieces_[i].box);
      if (pieces_[i].kind == Piece::Kind::Close) open_.pop_back();
    }
    if (!hasContent) return;

    // White space at the end takes no room.
    for (size_t i = end; i-- > begin;) {
      Piece& p = pieces_[i];
      if (p.kind == Piece::Kind::Text && p.width > 0) {
        const bool onlySpace = p.spaceWidth >= p.width;
        widen(p, -p.spaceWidth);
        p.spaceWidth = 0;
        if (!onlySpace) break;
      } else if (p.kind == Piece::Kind::Atomic) {
        break;
      }
    }
    align(begin, end);

    // Vertical extent.
    Extent extent;
    includeText(extent, *block_.style, 0);
    float tallest = 0;
    for (Box* b : continued) includeText(extent, *b->style, baselineShift(*b));
    for (size_t i = begin; i < end; ++i) {
      const Piece& p = pieces_[i];
      if (p.kind == Piece::Kind::Open) includeText(extent, *p.box->style, baselineShift(*p.box));
      if (p.kind != Piece::Kind::Atomic) continue;
      const float height = p.box->height + p.box->margin.top + p.box->margin.bottom;
      if (alignsToLine(*p.box)) {
        tallest = std::max(tallest, height);
      } else {
        const float top = atomicTop(*p.box, height);
        extent.include(top, top + height);
      }
    }
    extent.bottom = std::max(extent.bottom, extent.top + tallest);

    Line line;
    line.top = y_;
    line.height = extent.bottom - extent.top;
    line.baseline = y_ - extent.top;
    const std::vector<size_t> order = visualOrder(begin, end);
    std::vector<float> positions(end - begin);
    float x = startX_;
    for (const size_t i : order) {
      positions[i - begin] = x;
      x += pieces_[i].width;
    }
    setSource(line, begin, end);
    if (pieces_[end - 1].kind == Piece::Kind::Break) {
      const bool isAlone = std::none_of(pieces_.begin() + static_cast<ptrdiff_t>(begin), pieces_.begin() + static_cast<ptrdiff_t>(end), [](const Piece& p) {
        return p.kind == Piece::Kind::Atomic || (p.kind == Piece::Kind::Text && p.width > 0);
      });
      if (isAlone) line.loneBreak = pieces_[end - 1].box;
    }
    addInlineBoxes(line, begin, end, continued, positions);
    for (size_t i = begin; i < end; ++i) addFragment(line, pieces_[i], positions[i - begin]);
    y_ += line.height;
    block_.lines.push_back(std::move(line));
  }

  // For the text of form controls.
  void setSource(Line& line, size_t begin, size_t end) const {
    line.startX = startX_;
    if (content_.sources.empty()) return;
    bool isFirst = true;
    for (size_t i = begin; i < end; ++i) {
      const Piece& p = pieces_[i];
      const bool isText = p.kind == Piece::Kind::Text && p.end <= content_.sources.size() && p.end > p.begin;
      if (!isText && p.kind != Piece::Kind::Break) continue;
      const uint32_t from = isText ? content_.sources[p.begin] : p.source;
      if (std::exchange(isFirst, false)) line.sourceBegin = from;
      line.sourceEnd = isText ? content_.sources[p.end - 1] + 1 : p.source;
      line.endsHard = !isText;
    }
  }

  void align(size_t begin, size_t end) {
    float used = indent_;
    for (size_t i = begin; i < end; ++i) used += pieces_[i].width;
    const float free = std::max(0.f, lineRight_ - lineLeft_ - used);
    const ComputedStyle& s = *block_.style;
    const bool rtl = s.direction == Direction::Rtl;
    const bool isLast = end == pieces_.size() || pieces_[end - 1].kind == Piece::Kind::Break;
    TextAlign how = s.textAlign;
    if (how == TextAlign::Justify) {
      size_t gaps = 0;
      for (size_t i = begin; i < end; ++i) gaps += pieces_[i].spaceWidth > 0;
      if (!isLast && gaps > 0) {
        for (size_t i = begin; i < end; ++i) {
          if (pieces_[i].spaceWidth > 0) widen(pieces_[i], free / static_cast<float>(gaps));
        }
        startX_ = lineLeft_ + indent_;
        return;
      }
      how = TextAlign::Start;
    }
    if (how == TextAlign::Start) how = rtl ? TextAlign::Right : TextAlign::Left;
    if (how == TextAlign::End) how = rtl ? TextAlign::Left : TextAlign::Right;
    // What does not fit sticks out at the end, which is on the left here.
    if (rtl && used > lineRight_ - lineLeft_) {
      startX_ = lineRight_ - used + indent_;
      return;
    }
    startX_ = lineLeft_ + indent_ + (how == TextAlign::Right ? free : how == TextAlign::Center ? free / 2 : 0);
  }

  std::vector<size_t> visualOrder(size_t begin, size_t end) const {
    std::vector<size_t> order;
    std::vector<UBiDiLevel> levels;
    bool mixed = false;
    for (size_t i = begin; i < end; ++i) {
      order.push_back(i);
      levels.push_back(pieces_[i].level);
      mixed |= pieces_[i].level != 0;
    }
    if (!mixed) return order;
    std::vector<int32_t> map(levels.size());
    ubidi_reorderVisual(levels.data(), static_cast<int32_t>(levels.size()), map.data());
    for (size_t i = 0; i < map.size(); ++i) order[i] = begin + static_cast<size_t>(map[i]);
    return order;
  }

  void addInlineBoxes(Line& line, size_t begin, size_t end, const std::vector<Box*>& continued,
                      const std::vector<float>& positions) {
    struct Active {
      Fragment fragment;
      float left, right;
    };
    const float none = std::numeric_limits<float>::max();
    std::vector<Active> all;
    std::vector<size_t> stack;  // indices into all
    const auto start = [&](Box* box, bool first) {
      Active a{{}, none, -none};
      a.fragment.kind = Fragment::Kind::InlineBox;
      a.fragment.box = box;
      a.fragment.first = first;
      a.fragment.last = false;
      stack.push_back(all.size());
      all.push_back(std::move(a));
    };
    for (Box* b : continued) start(b, false);
    for (size_t i = begin; i < end; ++i) {
      const Piece& p = pieces_[i];
      const float x = positions[i - begin];
      if (p.kind == Piece::Kind::Open) start(p.box, true);
      float from = x, to = x + p.width;
      const bool isEdge = p.kind == Piece::Kind::Open || p.kind == Piece::Kind::Close;
      for (size_t k = 0; k < stack.size(); ++k) {
        Active& a = all[stack[k]];
        // Its own margin is outside the box.
        const bool own = isEdge && k + 1 == stack.size();
        const float l = own && p.kind == Piece::Kind::Open ? from + p.box->margin.left : from;
        const float r = own && p.kind == Piece::Kind::Close ? to - p.box->margin.right : to;
        if (p.kind == Piece::Kind::Break || p.kind == Piece::Kind::Float) continue;
        a.left = std::min(a.left, l);
        a.right = std::max(a.right, r);
      }
      if (p.kind == Piece::Kind::Close) {
        all[stack.back()].fragment.last = true;
        stack.pop_back();
      }
    }
    for (Active& a : all) {
      const Box& b = *a.fragment.box;
      const ComputedStyle& s = *b.style;
      const bool hasLook = s.backgroundColor.a != 0 || !css::isInitial(s, css::Prop::OutlineStyle) || !css::isInitial(s, css::Prop::BoxShadow) || !css::isInitial(s, css::Prop::BackgroundImage) ||
                           b.borderWidth.top + b.borderWidth.right + b.borderWidth.bottom +
                                   b.borderWidth.left > 0;
      if (!hasLook || a.left >= a.right) continue;
      const FontMetrics m = metrics(s);
      const float baseline = line.baseline + baselineShift(b);
      const float top = baseline - m.ascent - b.padding.top - b.borderWidth.top;
      const float bottom = baseline + m.descent + b.padding.bottom + b.borderWidth.bottom;
      a.fragment.rect = {a.left, top, a.right - a.left, bottom - top};
      line.fragments.push_back(std::move(a.fragment));
    }
  }

  void addFragment(Line& line, Piece& p, float x) {
    if (p.kind == Piece::Kind::Atomic) {
      Box& b = *p.box;
      const float height = b.height + b.margin.top + b.margin.bottom;
      float top = line.top;
      if (b.style->verticalAlign == VerticalAlign::Bottom) {
        top = line.top + line.height - height;
      } else if (!alignsToLine(b)) {
        top = line.baseline + atomicTop(b, height);
      }
      b.x = x + b.margin.left;
      b.y = top + b.margin.top;
      Fragment f;
      f.kind = Fragment::Kind::Atomic;
      f.box = &b;
      f.rect = {b.x, b.y, b.width, b.height};
      line.fragments.push_back(std::move(f));
    } else if (p.kind == Piece::Kind::Text && p.font && p.width > 0) {
      const ComputedStyle& s = *p.box->style;
      Fragment f;
      f.box = p.box;
      f.font = p.font;
      const Box& parent = *p.box->parent;
      f.baseline = line.baseline + (&parent == &block_ ? 0 : baselineShift(parent));
      f.rect = {x, f.baseline - p.font->ascent(s.fontSize), p.width,
                p.font->ascent(s.fontSize) + p.font->descent(s.fontSize)};
      f.shaped = std::move(p.shaped);
      f.rtl = p.level & 1;
      const auto& sources = content_.sources;
      if (p.end <= sources.size() && p.end > p.begin && sources[p.begin] != kNoSource) {
        f.source = sources[p.begin];
        f.sourceLength = sources[p.end - 1] + 1 - f.source;
        if (f.sourceLength != p.end - p.begin) {
          f.sources.assign(sources.begin() + p.begin, sources.begin() + p.end);
          f.sources.push_back(f.sourceEnd());
        }
      }
      line.fragments.push_back(std::move(f));
    }
  }

  BlockLayout& layout_;
  Box& block_;
  InlineContent content_;
  std::vector<Piece>& pieces_;
  const float innerHeight_;
  Floats& floats_;
  const float originX_, originY_;
  const float left_, width_;  // of the content box
  float y_;
  float indent_ = 0;
  float lineLeft_ = 0, lineRight_ = 0;
  float startX_ = 0;
  bool isNarrowed_ = false;  // by floats
  std::vector<Box*> open_;   // inline boxes that continue on the next line
};

bool makesLine(const Box& box) {
  switch (box.kind) {
    case Box::Kind::Text:
      return !collapsesSpaces(box.style->whiteSpace) ||
             std::any_of(box.text.begin(), box.text.end(), [&](char c) {
               return !dom::isHtmlSpace(c) || (c == '\n' && keepsNewlines(box.style->whiteSpace));
             });
    case Box::Kind::Inline: {
      const ComputedStyle& s = *box.style;
      const auto isZero = [](const Edges<Length>& e) {
        return (e.left.isAuto || e.left == Length()) && (e.right.isAuto || e.right == Length());
      };
      if (!isZero(s.padding) || !isZero(s.margin) || s.border.left.width || s.border.right.width) {
        return true;
      }
      // Only line layout can deal with floats that are inside inline boxes.
      return std::any_of(box.children.begin(), box.children.end(), [](const auto& c) {
        return c->isFloating() || c->isOutOfFlow() || makesLine(*c);
      });
    }
    case Box::Kind::Break:
      return true;
    case Box::Kind::WordBreak:
      return false;
    default:
      return box.isInlineLevel();
  }
}

}  // namespace


Box::Box() = default;
Box::~Box() = default;

bool hasInlineContent(const Box& block) {
  if (block.inlineState < 0) {
    block.inlineState = std::any_of(block.children.begin(), block.children.end(),
                                    [](const auto& c) { return makesLine(*c); });
  }
  return block.inlineState == 1;
}

float layoutLines(BlockLayout& layout, Box& block, float innerHeight, Floats& floats, float originX,
                  float originY) {
  return LineBuilder(layout, block, innerHeight, floats, originX, originY).run();
}

float emptyLineHeight(BlockLayout& layout, const ComputedStyle& style) { return metricsOf(layout, style).lineHeight; }

ContentSizes inlineContentSizes(BlockLayout& layout, Box& block) {
  ContentSizes out;
  float line = 0, word = 0, lineTrailing = 0, wordTrailing = 0, floating = 0;
  const auto endWord = [&] {
    out.min = std::max(out.min, word - wordTrailing);
    word = wordTrailing = 0;
  };
  const auto endLine = [&] {
    endWord();
    out.max = std::max(out.max, line - lineTrailing + floating);
    line = lineTrailing = floating = 0;
  };
  for (Piece& p : contentOf(layout, block).pieces) {
    if (p.breakBefore) endWord();
    float min = 0, max = 0, trailing = 0;
    switch (p.kind) {
      case Piece::Kind::Text: {
        max = p.width;
        trailing = p.spaceWidth;
        const ComputedStyle& s = *p.box->style;
        const bool splits = wraps(s.whiteSpace) && (s.wordBreak == WordBreak::BreakAll ||
                                                    s.overflowWrap == OverflowWrap::Anywhere);
        min = splits ? std::min(max, s.fontSize) : max;
        break;
      }
      case Piece::Kind::Float:
      case Piece::Kind::Atomic: {
        const ContentSizes c = layout.contentSizes(*p.box);
        const float margins = p.box->margin.left + p.box->margin.right;
        if (p.kind == Piece::Kind::Float) {
          out.min = std::max(out.min, c.min + margins);
          floating += c.max + margins;
          continue;
        }
        min = c.min + margins;
        max = c.max + margins;
        break;
      }
      case Piece::Kind::Open:
        resolveInlineEdges(*p.box, 0);
        min = max = leftEdge(*p.box);
        break;
      case Piece::Kind::Close:
        min = max = rightEdge(*p.box);
        if (max == 0) continue;
        break;
      case Piece::Kind::Break:
        endLine();
        continue;
      case Piece::Kind::OutOfFlow:
        continue;
    }
    word += min;
    line += max;
    if (max > 0) wordTrailing = lineTrailing = trailing;
  }
  endLine();
  if (!block.widest.empty()) {
    if (const gfx::Font* f = layout.fonts().fontFor(*block.style, FontProvider::kAnyCharacter)) {
      out.max = std::max(out.max, f->shape(block.widest, block.style->fontSize).width);
      out.min = out.max;
    }
  }
  // Room for rounding, so that the text fits when it is laid out at this width.
  out.min = std::ceil(out.min * 64) / 64;
  out.max = std::ceil(out.max * 64) / 64;
  return out;
}

}  // namespace twb::layout
