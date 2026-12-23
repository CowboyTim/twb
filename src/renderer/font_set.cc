#include "renderer/font_set.h"

namespace twb::renderer {
namespace {
// Per weight and slant. No text uses more scripts than this.
constexpr size_t kMaxFallbackRequests = 100;
constexpr size_t kMaxFamilies = 16;       // of one style
constexpr size_t kMaxFamilyLength = 100;  // in bytes
constexpr size_t kMaxNamedFonts = 500;    // per page
}  // namespace

const gfx::Font* FontSet::fontFor(const css::ComputedStyle& style, char32_t character) {
  const Look look{style.fontWeight, style.italic};
  Key key{style.fontFamilies, look};
  auto it = byName_.find(key);
  if (it == byName_.end()) {
    if (byName_.size() >= kMaxNamedFonts) {
      it = byName_.begin();
    } else {
      it = byName_.emplace(std::move(key), nullptr).first;
      ipc::RequestFont r;
      r.request = nextRequest_++;
      for (const std::string& family : style.fontFamilies) {
        if (family.size() <= kMaxFamilyLength && r.families.size() < kMaxFamilies) {
          r.families.push_back(family);
        }
      }
      r.weight = look.first;
      r.italic = look.second;
      pending_[r.request] = {look, &it->second, 0};
      host_.requestFont(std::move(r));
    }
  }
  const gfx::Font* font = it->second;
  if (!font) return fonts_.empty() ? nullptr : fonts_.front().get();
  if (font->hasGlyph(character)) return font;

  Fallbacks& f = fallbacks_[look];
  for (const gfx::Font* other : f.fonts) {
    if (other->hasGlyph(character)) return other;
  }
  if (!f.missing.contains(character) && f.wanted.insert(character).second && f.wanted.size() == 1) {
    requestNext(look, f);
  }
  return font;
}

// One at a time, since a font found for one character often has the others.
void FontSet::requestNext(const Look& look, Fallbacks& f) {
  if (f.wanted.empty()) return;
  if (++f.requests > kMaxFallbackRequests) {
    f.missing.merge(f.wanted);
    f.wanted.clear();
    return;
  }
  const char32_t c = *f.wanted.begin();
  ipc::RequestFont r;
  r.request = nextRequest_++;
  r.codepoint = c;
  r.weight = look.first;
  r.italic = look.second;
  pending_[r.request] = {look, nullptr, c};
  host_.requestFont(std::move(r));
}

void FontSet::onFont(uint32_t request, const UniqueFd& file, gfx::FontOptions options) {
  const auto it = pending_.find(request);
  if (it == pending_.end()) return;
  const Request r = it->second;
  pending_.erase(it);
  options.weight = r.look.first;
  std::unique_ptr<gfx::Font> font;
  if (file) font = gfx::Font::create(file, options);
  const gfx::Font* added = font.get();
  if (font) fonts_.push_back(std::move(font));
  if (r.slot) {
    *r.slot = added;
    return;
  }
  Fallbacks& f = fallbacks_[r.look];
  if (added && added->hasGlyph(r.codepoint)) {
    f.fonts.push_back(added);
    std::erase_if(f.wanted, [&](char32_t c) { return added->hasGlyph(c); });
  } else {
    f.wanted.erase(r.codepoint);
    f.missing.insert(r.codepoint);
  }
  requestNext(r.look, f);
}

}  // namespace twb::renderer
