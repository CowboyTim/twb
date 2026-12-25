#pragma once

#include <map>
#include <memory>
#include <set>
#include <tuple>
#include <vector>

#include "layout/layout.h"
#include "renderer/page_host.h"

namespace twb::renderer {

// The fonts of a page. Those not at hand are requested from the browser, and
// something else is used until they arrive.
class FontSet final : public layout::FontProvider {
 public:
  explicit FontSet(PageHost& host) : host_(host) {}

  const gfx::Font* fontFor(const css::ComputedStyle& style, char32_t character) override {
    return fontFor(style.fontFamilies, style.fontWeight, style.italic, character);
  }
  const gfx::Font* fontFor(const std::vector<std::string>& families, uint16_t weight, bool italic, char32_t character);
  // The first of these that is there. Null if there is none, or it is not here yet.
  // Of `changes`, only the sizes count.
  const gfx::Font* installed(const std::vector<std::string>& families, uint16_t weight, bool italic, const gfx::FontOptions& changes = {});

  // Fonts are under way, and layout has to be repeated once they are here.
  bool isWaiting() const { return !pending_.empty(); }
  // `file` is invalid if there is no such font.
  void onFont(uint32_t request, const UniqueFd& file, gfx::FontOptions options);

 private:
  using Look = std::pair<uint16_t, bool>;  // weight, italic
  struct Key {
    std::vector<std::string> families;
    Look look;
    bool isExact = false;
    float sizeAdjust = 1;
    std::optional<float> ascent, descent, lineGap;
    auto operator<=>(const Key&) const = default;
  };
  struct Request {
    Look look;
    const gfx::Font** slot = nullptr;  // for a font by name
    char32_t codepoint = 0;            // for a fallback
    const Key* key = nullptr;
  };
  struct Fallbacks {
    std::vector<const gfx::Font*> fonts;
    std::set<char32_t> wanted;  // the first of these has been requested
    std::set<char32_t> missing;
    size_t requests = 0;
  };

  const gfx::Font* byName(Key key);
  void requestNext(const Look& look, Fallbacks& f);

  PageHost& host_;
  std::vector<std::unique_ptr<gfx::Font>> fonts_;
  std::map<Key, const gfx::Font*> byName_;
  std::map<Look, Fallbacks> fallbacks_;
  std::map<uint32_t, Request> pending_;
  uint32_t nextRequest_ = 1;
};

}  // namespace twb::renderer
