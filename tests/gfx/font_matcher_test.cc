// Works with whatever fonts are installed: expectations about a particular one
// apply only if it is there. DejaVu Sans is needed (fonts-dejavu-core).

#include "gfx/font_matcher.h"

#include <limits.h>
#include <unistd.h>

#include <chrono>
#include <filesystem>
#include <string>

#include "gfx/font.h"
#include "test.h"

using namespace twb;
using namespace twb::gfx;

namespace {

FontMatcher& matcher() {
  static FontMatcher m;
  return m;
}

std::string nameOf(const std::optional<FontFile>& f) {
  if (!f) return "none";
  char path[PATH_MAX];
  const ssize_t n =
      ::readlink(("/proc/self/fd/" + std::to_string(f->fd.get())).c_str(), path, sizeof path);
  return std::filesystem::path(std::string(path, n > 0 ? static_cast<size_t>(n) : 0)).filename();
}

bool installed(const std::string& file) {
  for (const auto& e : std::filesystem::recursive_directory_iterator(
           "/usr/share/fonts", std::filesystem::directory_options::skip_permission_denied)) {
    if (e.path().filename() == file) return true;
  }
  std::cerr << "note: " << file << " is not installed, so this is not tested\n";
  return false;
}

std::unique_ptr<Font> open(const std::optional<FontFile>& f, uint16_t weight = 400) {
  if (!f) return nullptr;
  return Font::create(f->fd, {f->faceIndex, weight, f->syntheticBold, f->syntheticItalic});
}

}  // namespace

TEST(generic_families_always_match) {
  for (const char* family :
       {"serif", "sans-serif", "monospace", "cursive", "fantasy", "system-ui", "ui-serif",
        "ui-sans-serif", "ui-monospace", "ui-rounded", "Sans-Serif"}) {
    for (const uint16_t weight : {0, 100, 400, 700, 65535}) {
      const auto font = open(matcher().match(family, weight, weight == 700), weight);
      EXPECT(font && font->hasGlyph('A'));
    }
  }
  const auto mono = open(matcher().match("monospace", 400, false));
  EXPECT(mono && mono->shape("i", 100).width == mono->shape("W", 100).width);
}

TEST(installed_family) {
  EXPECT_EQ(nameOf(matcher().match("DejaVu Sans", 400, false)), "DejaVuSans.ttf");
  EXPECT_EQ(nameOf(matcher().match("dejavu sans", 700, false)), "DejaVuSans-Bold.ttf");
  const auto bold = matcher().match("DejaVu Sans", 700, false);
  EXPECT(bold && !bold->syntheticBold && !bold->syntheticItalic);
  // There is an oblique face, but not in the core package.
  const auto italic = matcher().match("DejaVu Sans", 400, true);
  EXPECT(italic && italic->syntheticItalic == (nameOf(italic) == "DejaVuSans.ttf"));
}

TEST(missing_family) {
  EXPECT_EQ(nameOf(matcher().match("No Such Font", 400, false)), "none");
  EXPECT_EQ(nameOf(matcher().match("", 400, false)), "none");
  EXPECT_EQ(nameOf(matcher().match(std::string(100'000, 'x'), 400, false)), "none");
  EXPECT_EQ(nameOf(matcher().match("\xFF\xFE", 400, false)), "none");
  // These have an alternative in the configuration, but none that is the same.
  if (!installed("Verdana.ttf")) {
    EXPECT_EQ(nameOf(matcher().match("Verdana", 400, false)), "none");
  }
}

TEST(aliases_with_the_same_metrics) {
  if (!installed("LiberationSans-Regular.ttf") || installed("Arial.ttf")) return;
  EXPECT_EQ(nameOf(matcher().match("Arial", 400, false)), "LiberationSans-Regular.ttf");
  EXPECT_EQ(nameOf(matcher().match("Arial", 700, true)), "LiberationSans-BoldItalic.ttf");
  EXPECT_EQ(nameOf(matcher().match("Times New Roman", 400, false)), "LiberationSerif-Regular.ttf");
  if (!installed("NimbusSans-Regular.otf")) {
    EXPECT_EQ(nameOf(matcher().match("helvetica", 400, false)), "LiberationSans-Regular.ttf");
  }
}

TEST(unusable_formats_are_not_offered) {
  if (installed("NotoColorEmoji.ttf")) {
    EXPECT_EQ(nameOf(matcher().match("Noto Color Emoji", 400, false)), "none");
  }
  if (installed("c0419bt_.pfb")) {
    EXPECT_EQ(nameOf(matcher().match("Courier 10 Pitch", 400, false)), "none");
  }
}

TEST(collection_and_synthetic_styles) {
  if (!installed("wqy-zenhei.ttc")) return;
  const auto mono = matcher().match("WenQuanYi Zen Hei Mono", 700, true);
  EXPECT(mono && mono->faceIndex == 1 && mono->syntheticBold && mono->syntheticItalic);
  EXPECT(open(mono) != nullptr);
}

TEST(fallback_fonts_have_the_character) {
  for (const char32_t c : {U'A', U'\u00E9', U'\u2192', U'\u0416', U'\u4E2D', U'\u3042', U'\uD55C',
                           U'\u0627', U'\u0905', U'\U0001F600'}) {
    for (const bool bold : {false, true}) {
      const auto file = matcher().fallbackFor(c, bold ? 700 : 400, bold);
      if (!file) {
        EXPECT(c > 0x500);  // DejaVu Sans has the others
        continue;
      }
      const auto font = open(file);
      EXPECT(font && font->hasGlyph(c));
    }
  }
  EXPECT(!matcher().fallbackFor(0x10FFFF, 400, false));
  EXPECT(!matcher().fallbackFor(0xD800, 400, false));
  EXPECT(!matcher().fallbackFor(0xFFFFFFFF, 400, false));
}

TEST(repeated_calls_are_fast) {
  EXPECT(matcher().match("sans-serif", 400, false).has_value());
  const auto start = std::chrono::steady_clock::now();
  for (int i = 0; i < 1000; ++i) {
    (void)matcher().match("sans-serif", 400, false);
    (void)matcher().match("No Such Font", 400, false);
    (void)matcher().fallbackFor(U'A', 400, false);
  }
  // Takes about 10 ms; without the cache it would be a second.
  EXPECT(std::chrono::steady_clock::now() - start < std::chrono::milliseconds(300));
}
