#pragma once

#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <vector>

#include "base/unique_fd.h"

namespace twb::gfx {

// A face to open with Font::create(), passing on the weight that was asked for.
struct FontFile {
  UniqueFd fd;
  int faceIndex = 0;
  bool syntheticBold = false, syntheticItalic = false;
};

// Finds installed fonts with fontconfig. For the browser process: it needs
// files. The arguments may come from a renderer.
class FontMatcher {
 public:
  FontMatcher();
  ~FontMatcher();
  FontMatcher(const FontMatcher&) = delete;
  FontMatcher& operator=(const FontMatcher&) = delete;

  // Where the fonts are that this may open from now on.
  std::vector<std::string> directories() const;

  // Returns nullopt if the family is not installed, nor one that fontconfig is
  // configured to treat as the same, such as Liberation Sans for Arial. The
  // generic families of CSS always give a font, if there is any at all.
  std::optional<FontFile> match(const std::string& family, uint16_t weight, bool italic);

  // A font for a character that the page's own choices lack.
  std::optional<FontFile> fallbackFor(char32_t codepoint, uint16_t weight, bool italic);

 private:
  struct Impl;
  std::unique_ptr<Impl> impl_;
};

}  // namespace twb::gfx
