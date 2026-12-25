#pragma once

#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "base/unique_fd.h"
#include "gfx/path.h"

namespace twb::gfx {

struct ShapedGlyph {
  uint32_t id = 0;
  float x = 0, y = 0;  // offset from the start of the text, y down
  uint32_t cluster = 0;  // UTF-8 byte offset of the first character it stands for
  float advance = 0;     // from this glyph's pen position to the next one's
};

struct ShapedText {
  std::vector<ShapedGlyph> glyphs;
  float width = 0;
};

struct GlyphBitmap {
  int left = 0, top = 0;  // from the pen position to the bitmap's top left, y down
  uint16_t width = 0, height = 0;
  std::vector<uint8_t> coverage;
};

struct FontOptions {
  int faceIndex = 0;  // for collections (.ttc)
  // From 1 to 1000. Has an effect on variable fonts with a weight axis only.
  uint16_t weight = 400;
  // Imitate a bold or italic face with a font that is neither.
  bool syntheticBold = false, syntheticItalic = false;
  // Glyphs and all sizes are this much larger.
  float sizeAdjust = 1;
  // Instead of what the font says, as a part of the font size.
  std::optional<float> ascent, descent, lineGap;
};

using FontData = std::shared_ptr<const std::vector<uint8_t>>;

// One face of a font file, shaped with HarfBuzz and rasterised with FreeType. Works on
// data in memory, so it can be used inside the renderer sandbox.
class Font {
 public:
  // Returns null if the file is not a scalable TrueType or OpenType font, or
  // has no such face.
  static std::unique_ptr<Font> create(const UniqueFd& file, int faceIndex = 0);
  static std::unique_ptr<Font> create(const UniqueFd& file, const FontOptions& options);
  static std::unique_ptr<Font> create(FontData data, const FontOptions& options);
  // Fonts from the web may be packed as WOFF or WOFF2. Returns the font as it was
  // before, or null if this is no font that create() can use.
  static FontData unpack(std::vector<uint8_t> file);
  ~Font();
  Font(const Font&) = delete;
  Font& operator=(const Font&) = delete;

  uint32_t id() const { return id_; }  // unique within the process

  // The face as it is in use, without synthetic styles. Where a style was asked
  // for that it lacks, create the font again with the synthetic one.
  uint16_t weight() const;
  bool italic() const;
  bool needsSyntheticBold(uint16_t requested) const { return requested >= 600 && weight() < 600; }
  bool needsSyntheticItalic(bool requested) const { return requested && !italic(); }

  bool hasGlyph(char32_t codepoint) const;

  // A single line in a single direction and script. Invalid UTF-8 becomes
  // U+FFFD. Glyphs come from left to right for either direction.
  ShapedText shape(std::string_view utf8, float size, bool rtl = false) const;
  // Rasterises with the glyph moved right by `subpixel` pixels, in [0, 1).
  std::optional<GlyphBitmap> rasterize(uint32_t glyph, float size, float subpixel) const;

  // The shape itself, around the pen position with y down. Empty if there is none.
  Path outline(uint32_t glyph, float size) const;

  float ascent(float size) const;
  float descent(float size) const;  // positive below the baseline
  // The parts of the em square above and below the baseline.
  float emAscent(float size) const;
  float emDescent(float size) const { return size - emAscent(size); }
  // How far they are above the baseline.
  float hangingBaseline(float size) const;
  float ideographicBaseline(float size) const;
  float lineHeight(float size) const;
  float xHeight(float size) const;
  // From the baseline down to the top of the line.
  float underlinePosition(float size) const;
  float underlineThickness(float size) const;

 private:
  struct Impl;
  explicit Font(std::unique_ptr<Impl> impl);
  static std::unique_ptr<Font> create(std::unique_ptr<Impl> impl, const FontOptions& options);
  std::unique_ptr<Impl> impl_;
  uint32_t id_;
};

// One line of text, perhaps in several fonts, from left to right.
struct TextLine {
  struct Run {
    const Font* font = nullptr;
    ShapedText text;
    float x = 0;
  };
  std::vector<Run> runs;
  float width = 0;
};

// Opens a font installed on the system. For the browser process.
UniqueFd openSystemFont();

}  // namespace twb::gfx
