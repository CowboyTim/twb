#pragma once

#include <memory>
#include <string_view>
#include <unordered_map>
#include <vector>

#include "gfx/canvas.h"
#include "gfx/font_matcher.h"

namespace twb::browser {

// Text in the browser's own interface: single lines in the system's font, with
// other fonts for the characters it lacks. Runs go from left to right, which
// is not quite right for titles that mix directions.
class UiFonts {
 public:
  explicit UiFonts(gfx::FontMatcher& matcher);

  struct Line {
    struct Run {
      const gfx::Font* font;
      gfx::ShapedText text;
      float x;
      size_t begin, end;  // in the string
      bool rtl;
    };
    std::vector<Run> runs;
    float size = 0;
    float width = 0;

    // Where the cursor goes for a position in the string, and back.
    float xOf(size_t offset) const;
    size_t offsetAt(float x, std::string_view text) const;
    void draw(gfx::Canvas& canvas, float x, float baseline, gfx::Color color) const;
  };
  Line shape(std::string_view text, float size);

 private:
  const gfx::Font* fontFor(char32_t c);

  gfx::FontMatcher& matcher_;
  std::vector<std::unique_ptr<gfx::Font>> fonts_;  // the main one comes first
  std::unordered_map<char32_t, const gfx::Font*> known_;
};

}  // namespace twb::browser
