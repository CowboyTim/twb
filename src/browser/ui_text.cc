#include "browser/ui_text.h"

#include <cmath>

namespace twb::browser {
namespace {

constexpr size_t kMaxFonts = 24;
constexpr size_t kMaxKnown = 20'000;

// The text is valid UTF-8.
char32_t characterAt(std::string_view s, size_t& at) {
  const auto b = [&](size_t i) { return static_cast<char32_t>(static_cast<uint8_t>(s[i])); };
  const char32_t c = b(at);
  const size_t n = c < 0x80 ? 1 : c < 0xE0 ? 2 : c < 0xF0 ? 3 : 4;
  if (at + n > s.size()) return at = s.size(), 0xFFFD;
  char32_t out = n == 1 ? c : c & (0x7Fu >> n);
  for (size_t i = 1; i < n; ++i) out = out << 6 | (b(at + i) & 0x3F);
  at += n;
  return out;
}

bool isRtl(char32_t c) {
  return (c >= 0x590 && c < 0x900) || (c >= 0xFB1D && c < 0xFE00) || (c >= 0xFE70 && c < 0xFF00) ||
         (c >= 0x10800 && c < 0x11000) || (c >= 0x1E800 && c < 0x1F000);
}
// These join the run they are in.
bool isNeutral(char32_t c) {
  return c == ' ' || (c >= 0x300 && c < 0x370) || (c >= 0x200B && c < 0x2010) || (c >= 0xFE00 && c < 0xFE10);
}

}  // namespace

UiFonts::UiFonts(gfx::FontMatcher& matcher) : matcher_(matcher) {
  if (auto f = matcher_.match("sans-serif", 400, false)) {
    if (auto font = gfx::Font::create(f->fd, f->faceIndex)) fonts_.push_back(std::move(font));
  }
}

const gfx::Font* UiFonts::fontFor(char32_t c) {
  if (fonts_.empty()) return nullptr;
  if (c < 0x80) return fonts_[0].get();
  if (const auto it = known_.find(c); it != known_.end()) return it->second;
  if (known_.size() > kMaxKnown) known_.clear();
  const gfx::Font* found = nullptr;
  for (const auto& f : fonts_) {
    if (!found && f->hasGlyph(c)) found = f.get();
  }
  if (!found && fonts_.size() < kMaxFonts) {
    if (auto f = matcher_.fallbackFor(c, 400, false)) {
      if (auto font = gfx::Font::create(f->fd, f->faceIndex); font && font->hasGlyph(c)) {
        fonts_.push_back(std::move(font));
        found = fonts_.back().get();
      }
    }
  }
  return known_[c] = found ? found : fonts_[0].get();
}

UiFonts::Line UiFonts::shape(std::string_view text, float size) {
  Line line;
  line.size = size;
  const gfx::Font* font = nullptr;
  bool rtl = false;
  size_t begin = 0;
  const auto flush = [&](size_t end) {
    if (!font || end == begin) return;
    auto shaped = font->shape(text.substr(begin, end - begin), size, rtl);
    const float width = shaped.width;
    line.runs.push_back({font, std::move(shaped), line.width, begin, end, rtl});
    line.width += width;
  };
  for (size_t at = 0; at < text.size();) {
    const size_t start = at;
    const char32_t c = characterAt(text, at);
    if (font && isNeutral(c)) continue;
    const gfx::Font* needed = fontFor(c);
    if (needed == font && isRtl(c) == rtl) continue;
    flush(start);
    font = needed;
    rtl = isRtl(c);
    begin = start;
  }
  flush(text.size());
  return line;
}

float UiFonts::Line::xOf(size_t offset) const {
  for (const Run& r : runs) {
    if (offset >= r.end) continue;
    float x = r.x;
    for (const gfx::ShapedGlyph& g : r.text.glyphs) {
      const bool isBefore = r.rtl ? r.begin + g.cluster > offset : r.begin + g.cluster < offset;
      if (isBefore) x += g.advance;
    }
    // In text from right to left the cursor stands on the right of the character.
    if (r.rtl) {
      for (const gfx::ShapedGlyph& g : r.text.glyphs) {
        if (r.begin + g.cluster == offset) x += g.advance;
      }
    }
    return x;
  }
  return width;
}

size_t UiFonts::Line::offsetAt(float x, std::string_view text) const {
  size_t best = 0;
  float distance = std::abs(x);
  for (size_t at = 0; at < text.size();) {
    characterAt(text, at);
    const float d = std::abs(xOf(at) - x);
    if (d < distance) {
      distance = d;
      best = at;
    }
  }
  return best;
}

void UiFonts::Line::draw(gfx::Canvas& canvas, float x, float baseline, gfx::Color color) const {
  for (const Run& r : runs) canvas.drawText(*r.font, size, x + r.x, baseline, color, r.text);
}

}  // namespace twb::browser
