#include "gfx/font_matcher.h"

#include <fcntl.h>
#include <fontconfig/fontconfig.h>

#include <algorithm>
#include <filesystem>
#include <map>
#include <set>
#include <system_error>
#include <tuple>
#include <unordered_map>
#include <vector>

#include "base/log.h"

namespace twb::gfx {
namespace {

struct Destroy {
  void operator()(FcConfig* c) const { FcConfigDestroy(c); }
  void operator()(FcPattern* p) const { FcPatternDestroy(p); }
  void operator()(FcFontSet* s) const { FcFontSetDestroy(s); }
};
using PatternPtr = std::unique_ptr<FcPattern, Destroy>;
using FontSetPtr = std::unique_ptr<FcFontSet, Destroy>;

// A renderer can ask for anything, so the caches start over at some size.
constexpr size_t kMaxFamilies = 2000;
constexpr size_t kMaxCodepoints = 50'000;
constexpr size_t kMaxFamilyLength = 200;

const FcChar8* fc(const char* s) { return reinterpret_cast<const FcChar8*>(s); }

std::string stringOf(const FcPattern* p, const char* object, int n = 0) {
  FcChar8* value = nullptr;
  if (FcPatternGetString(p, object, n, &value) != FcResultMatch) return {};
  return reinterpret_cast<const char*>(value);
}

struct Style {
  uint16_t weight;
  bool italic;
  auto operator<=>(const Style&) const = default;
};

// fontconfig's name for a generic family of CSS, or null.
const char* genericFamily(const std::string& family) {
  static constexpr std::pair<const char*, const char*> kNames[] = {
      {"serif", "serif"},          {"sans-serif", "sans-serif"},    {"monospace", "monospace"},
      {"cursive", "cursive"},      {"fantasy", "fantasy"},          {"system-ui", "system-ui"},
      {"ui-serif", "serif"},       {"ui-sans-serif", "sans-serif"}, {"ui-monospace", "monospace"},
      {"ui-rounded", "system-ui"},
  };
  for (const auto& [css, name] : kNames) {
    if (FcStrCmpIgnoreCase(fc(css), fc(family.c_str())) == 0) return name;
  }
  return nullptr;
}

// The PostScript and Microsoft fonts with the same metrics. fontconfig links
// them only weakly, which find() cannot tell from an unrelated alternative.
const char* counterpart(const std::string& family) {
  static constexpr std::pair<const char*, const char*> kNames[] = {
      {"Helvetica", "Arial"}, {"Times", "Times New Roman"}, {"Courier", "Courier New"}};
  for (const auto& [a, b] : kNames) {
    if (FcStrCmpIgnoreCase(fc(a), fc(family.c_str())) == 0) return b;
    if (FcStrCmpIgnoreCase(fc(b), fc(family.c_str())) == 0) return a;
  }
  return nullptr;
}

// Whether class Font can use it.
bool usable(const FcPattern* p) {
  FcBool scalable = FcFalse, color = FcFalse;
  FcPatternGetBool(p, FC_SCALABLE, 0, &scalable);
  FcPatternGetBool(p, FC_COLOR, 0, &color);
  const std::string format = stringOf(p, FC_FONTFORMAT);
  return scalable && !color && (format == "TrueType" || format == "CFF") &&
         !stringOf(p, FC_FONT_WRAPPER).starts_with("WOFF");
}

// The range of a variable font, or a single number twice.
std::pair<double, double> rangeOf(const FcPattern* p, const char* object, double otherwise) {
  double low = otherwise, high = otherwise;
  FcRange* range = nullptr;
  if (FcPatternGetDouble(p, object, 0, &low) == FcResultMatch) {
    high = low;
  } else if (FcPatternGetRange(p, object, 0, &range) == FcResultMatch) {
    FcRangeGetDouble(range, &low, &high);
  }
  return {low, high};
}

}  // namespace

struct FontMatcher::Impl {
  struct Match {
    std::string path;  // empty: there is none
    int faceIndex = 0;
    bool syntheticBold = false, syntheticItalic = false;
  };
  struct Fallbacks {
    FontSetPtr all;                 // owns the patterns below
    std::vector<FcPattern*> fonts;  // best first
    std::unordered_map<char32_t, FcPattern*> byCodepoint;
  };

  std::unique_ptr<FcConfig, Destroy> config{FcInitLoadConfigAndFonts()};
  std::map<std::tuple<std::string, Style>, Match> families;
  std::map<Style, Fallbacks> fallbacks;

  PatternPtr patternFor(const char* family, Style style) const {
    PatternPtr p(FcPatternCreate());
    FcPatternAddString(p.get(), FC_FAMILY, fc(family));
    FcPatternAddDouble(p.get(), FC_WEIGHT, FcWeightFromOpenTypeDouble(style.weight));
    FcPatternAddInteger(p.get(), FC_SLANT, style.italic ? FC_SLANT_ITALIC : FC_SLANT_ROMAN);
    FcPatternAddBool(p.get(), FC_SCALABLE, FcTrue);
    FcConfigSubstitute(config.get(), p.get(), FcMatchPattern);
    FcDefaultSubstitute(p.get());
    return p;
  }

  // Every installed font, the best match first.
  FontSetPtr sorted(FcPattern* p) const {
    FcResult result = FcResultMatch;
    return FontSetPtr(FcFontSort(config.get(), p, FcFalse, nullptr, &result));
  }

  static Match describe(const FcPattern* p, Style style) {
    Match m;
    m.path = stringOf(p, FC_FILE);
    FcPatternGetInteger(p, FC_INDEX, 0, &m.faceIndex);
    m.faceIndex &= 0xFFFF;  // above that is a variable font's named instance
    const double heaviest = rangeOf(p, FC_WEIGHT, FC_WEIGHT_REGULAR).second;
    m.syntheticBold = style.weight >= 600 && FcWeightToOpenTypeDouble(heaviest) < 600;
    m.syntheticItalic =
        style.italic && rangeOf(p, FC_SLANT, FC_SLANT_ROMAN).first <= FC_SLANT_ROMAN;
    return m;
  }

  Match find(const std::string& family, Style style) const {
    const char* generic = genericFamily(family);
    const PatternPtr pattern = patternFor(generic ? generic : family.c_str(), style);

    // Substitution has added other families. Those that mean the same have the
    // strong binding of the name asked for; mere alternatives have a weak one.
    std::vector<std::string> names;
    FcValue value;
    FcValueBinding binding;
    for (int i = 0;
         FcPatternGetWithBinding(pattern.get(), FC_FAMILY, i, &value, &binding) == FcResultMatch;
         ++i) {
      if (value.type == FcTypeString && binding != FcValueBindingWeak) {
        names.emplace_back(reinterpret_cast<const char*>(value.u.s));
      }
    }
    const auto hasName = [&](const FcPattern* p) {
      for (int i = 0;; ++i) {
        const std::string name = stringOf(p, FC_FAMILY, i);
        if (name.empty()) return false;
        if (std::ranges::any_of(names, [&](const std::string& n) {
              return FcStrCmpIgnoreCase(fc(n.c_str()), fc(name.c_str())) == 0;
            })) {
          return true;
        }
      }
    };
    const FontSetPtr all = sorted(pattern.get());
    for (int i = 0; all && i < all->nfont; ++i) {
      if (usable(all->fonts[i]) && (generic || hasName(all->fonts[i]))) {
        return describe(all->fonts[i], style);
      }
    }
    return {};
  }

  Fallbacks findFallbacks(Style style) const {
    Fallbacks f;
    const PatternPtr pattern = patternFor("sans-serif", style);
    // Fonts for other scripts often do not cover the user's language.
    FcPatternDel(pattern.get(), FC_LANG);
    f.all = sorted(pattern.get());
    for (int i = 0; f.all && i < f.all->nfont; ++i) {
      if (usable(f.all->fonts[i])) f.fonts.push_back(f.all->fonts[i]);
    }
    // Unifont has nearly everything, but as traced bitmaps.
    std::ranges::stable_partition(
        f.fonts, [](FcPattern* p) { return !stringOf(p, FC_FAMILY).starts_with("Unifont"); });
    return f;
  }

  static std::optional<FontFile> open(const Match& m) {
    if (m.path.empty()) return std::nullopt;
    UniqueFd fd(::open(m.path.c_str(), O_RDONLY | O_CLOEXEC));
    if (!fd) return std::nullopt;
    return FontFile{std::move(fd), m.faceIndex, m.syntheticBold, m.syntheticItalic};
  }
};

FontMatcher::FontMatcher() : impl_(std::make_unique<Impl>()) {
  if (!impl_->config) {
    TWB_LOG(Error) << "cannot load the fontconfig configuration";
  }
}
FontMatcher::~FontMatcher() = default;

std::vector<std::string> FontMatcher::directories() const {
  std::set<std::string> out;
  const FcFontSet* all = impl_->config ? FcConfigGetFonts(impl_->config.get(), FcSetSystem) : nullptr;
  for (int i = 0; all && i < all->nfont; ++i) {
    // Links lead to the directory that counts.
    std::error_code error;
    const auto file = std::filesystem::canonical(stringOf(all->fonts[i], FC_FILE), error);
    if (!error) out.insert(file.parent_path().string());
  }
  return {out.begin(), out.end()};
}

std::optional<FontFile> FontMatcher::match(const std::string& family, uint16_t weight,
                                           bool italic) {
  if (!impl_->config || family.empty() || family.size() > kMaxFamilyLength) return std::nullopt;
  const Style style{std::clamp<uint16_t>(weight, 1, 1000), italic};
  auto it = impl_->families.find({family, style});
  if (it == impl_->families.end()) {
    if (impl_->families.size() >= kMaxFamilies) impl_->families.clear();
    Impl::Match found = impl_->find(family, style);
    if (const char* other = counterpart(family); other && found.path.empty()) {
      found = impl_->find(other, style);
    }
    it = impl_->families.emplace(std::tuple(family, style), std::move(found)).first;
  }
  return Impl::open(it->second);
}

std::optional<FontFile> FontMatcher::fallbackFor(char32_t codepoint, uint16_t weight, bool italic) {
  if (!impl_->config) return std::nullopt;
  // In steps of 100, as each style takes a sorted list of all fonts.
  const unsigned rounded = (std::clamp<unsigned>(weight, 100, 900) + 50) / 100 * 100;
  const Style style{static_cast<uint16_t>(rounded), italic};
  auto it = impl_->fallbacks.find(style);
  if (it == impl_->fallbacks.end()) {
    it = impl_->fallbacks.emplace(style, impl_->findFallbacks(style)).first;
  }
  auto& [all, fonts, byCodepoint] = it->second;
  auto known = byCodepoint.find(codepoint);
  if (known == byCodepoint.end()) {
    const auto best = std::ranges::find_if(fonts, [&](FcPattern* p) {
      FcCharSet* characters = nullptr;
      return FcPatternGetCharSet(p, FC_CHARSET, 0, &characters) == FcResultMatch &&
             FcCharSetHasChar(characters, codepoint);
    });
    if (byCodepoint.size() >= kMaxCodepoints) byCodepoint.clear();
    known = byCodepoint.emplace(codepoint, best == fonts.end() ? nullptr : *best).first;
  }
  if (!known->second) return std::nullopt;
  return Impl::open(Impl::describe(known->second, style));
}

}  // namespace twb::gfx
