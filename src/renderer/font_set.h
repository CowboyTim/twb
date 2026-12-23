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

  const gfx::Font* fontFor(const css::ComputedStyle& style, char32_t character) override;

  // Fonts are under way, and layout has to be repeated once they are here.
  bool isWaiting() const { return !pending_.empty(); }
  // `file` is invalid if there is no such font.
  void onFont(uint32_t request, const UniqueFd& file, gfx::FontOptions options);

 private:
  using Look = std::pair<uint16_t, bool>;  // weight, italic
  using Key = std::pair<std::vector<std::string>, Look>;
  struct Request {
    Look look;
    const gfx::Font** slot = nullptr;  // for a font by name
    char32_t codepoint = 0;            // for a fallback
  };
  struct Fallbacks {
    std::vector<const gfx::Font*> fonts;
    std::set<char32_t> wanted;  // the first of these has been requested
    std::set<char32_t> missing;
    size_t requests = 0;
  };

  void requestNext(const Look& look, Fallbacks& f);

  PageHost& host_;
  std::vector<std::unique_ptr<gfx::Font>> fonts_;
  std::map<Key, const gfx::Font*> byName_;
  std::map<Look, Fallbacks> fallbacks_;
  std::map<uint32_t, Request> pending_;
  uint32_t nextRequest_ = 1;
};

}  // namespace twb::renderer
