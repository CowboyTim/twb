#include "renderer/font_set.h"

namespace twb::renderer {
namespace {
// Per weight and slant. No text uses more scripts than this.
constexpr size_t kMaxFallbackRequests = 100;
constexpr size_t kMaxFamilies = 16;       // of one style
constexpr size_t kMaxFamilyLength = 100;  // in bytes
constexpr size_t kMaxNamedFonts = 500;    // per page
}  // namespace

const gfx::Font* FontSet::byName(Key key) {
  const auto it = byName_.find(key);
  if (it != byName_.end()) return it->second;
  if (byName_.size() >= kMaxNamedFonts) return key.isExact ? nullptr : byName_.begin()->second;
  ipc::RequestFont r;
  r.request = nextRequest_++;
  for (const std::string& family : key.families) {
    if (family.size() <= kMaxFamilyLength && r.families.size() < kMaxFamilies) r.families.push_back(family);
  }
  r.weight = key.look.first;
  r.italic = key.look.second;
  r.isExact = key.isExact;
  const auto added = byName_.emplace(std::move(key), nullptr).first;
  pending_[r.request] = {added->first.look, &added->second, 0, &added->first};
  host_.requestFont(std::move(r));
  return nullptr;
}

const gfx::Font* FontSet::installed(const std::vector<std::string>& families, uint16_t weight, bool italic, const gfx::FontOptions& changes) {
  return byName({families, {weight, italic}, true, changes.sizeAdjust, changes.ascent, changes.descent, changes.lineGap});
}

const gfx::Font* FontSet::fontFor(const std::vector<std::string>& families, uint16_t weight, bool italic, char32_t character) {
  const Look look{weight, italic};
  const gfx::Font* font = byName({families, look, false, 1, {}, {}, {}});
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
  pending_[r.request] = {look, nullptr, c, nullptr};
  host_.requestFont(std::move(r));
}

void FontSet::onFont(uint32_t request, const UniqueFd& file, gfx::FontOptions options) {
  const auto it = pending_.find(request);
  if (it == pending_.end()) return;
  const Request r = it->second;
  pending_.erase(it);
  options.weight = r.look.first;
  if (r.key) {
    options.sizeAdjust = r.key->sizeAdjust;
    options.ascent = r.key->ascent;
    options.descent = r.key->descent;
    options.lineGap = r.key->lineGap;
  }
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
