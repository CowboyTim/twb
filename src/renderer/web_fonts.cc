#include "renderer/web_fonts.h"

#include <unicode/utf8.h>

#include <algorithm>

#include "base/strings.h"
#include "renderer/data_url.h"

namespace twb::renderer {
namespace {

constexpr size_t kMaxFaces = 5000;
constexpr size_t kMaxFile = 60u << 20;
constexpr size_t kMaxInstances = 50;  // of one face

// How far the weights of a face are from the one that is wanted, in the order in
// which CSS wants them to be tried.
int distance(const css::FontFaceRule& r, int wanted) {
  const int nearest = std::clamp<int>(wanted, r.minWeight, r.maxWeight);
  if (nearest == wanted) return 0;
  const int away = std::abs(nearest - wanted);
  if (wanted >= 400 && wanted <= 500) return nearest > wanted && nearest <= 500 ? away : nearest < wanted ? 1000 + away : 2000 + away;
  return (nearest < wanted) == (wanted < 400) ? away : 1000 + away;
}

bool isGeneric(std::string_view family) {
  return family == "serif" || family == "sans-serif" || family == "monospace" || family == "cursive" || family == "fantasy" ||
         family == "system-ui" || family.starts_with("ui-");
}

}  // namespace

WebFonts::Face* WebFonts::find(uint32_t id) {
  const auto it = std::find_if(faces_.begin(), faces_.end(), [&](const auto& f) { return f->id == id; });
  return it == faces_.end() ? nullptr : it->get();
}

void WebFonts::setRules(const std::vector<std::shared_ptr<const css::FontFaceRule>>& rules) {
  const size_t old = static_cast<size_t>(std::count_if(faces_.begin(), faces_.end(), [](const auto& f) { return f->isFromSheet && f->isUsed; }));
  size_t i = 0;
  if (rules.size() == old && std::all_of(rules.begin(), rules.end(), [&](const auto& r) {
        while (!faces_[i]->isFromSheet || !faces_[i]->isUsed) ++i;
        const auto& mine = faces_[i++]->rule;
        return mine == r || *mine == *r;
      })) {
    return;
  }
  // Those of sheets stand before the others.
  std::deque<std::unique_ptr<Face>> before = std::exchange(faces_, {});
  for (const auto& r : rules) {
    if (faces_.size() >= kMaxFaces) break;
    const auto same = std::find_if(before.begin(), before.end(), [&](const auto& f) { return f && f->isFromSheet && (f->rule == r || *f->rule == *r); });
    if (same != before.end()) {
      faces_.push_back(std::move(*same));
    } else {
      faces_.push_back(std::make_unique<Face>());
      faces_.back()->id = ++lastId_;
      faces_.back()->rule = r;
      faces_.back()->isFromSheet = true;
    }
    faces_.back()->isUsed = true;
  }
  for (auto& f : before) {
    if (!f) continue;
    // Scripts may still have an object for a rule that is gone.
    if (f->isFromSheet) f->isUsed = false;
    if (f->isFromSheet && faces_.size() >= kMaxFaces) {
      if (f->state == State::Loading) --loading_;
      for (Instance& one : f->instances) oldFonts_.push_back(std::move(one.font));
      continue;
    }
    faces_.push_back(std::move(f));
  }
  facesChanged();
}

void WebFonts::facesChanged() {
  steps_.clear();
  lastSteps_ = nullptr;
}

// ---- Choosing ----

// The faces that differ only in their characters.
std::vector<WebFonts::Face*> WebFonts::bestOf(const std::string& family, uint16_t weight, bool italic) {
  std::vector<Face*> out;
  int best = 0;
  for (const auto& f : faces_) {
    if (!f->isUsed || !equalsIgnoreAsciiCase(f->rule->family, family)) continue;
    const int d = distance(*f->rule, weight) + (f->rule->italic == italic ? 0 : 10000);
    if (!out.empty() && d > best) continue;
    if (out.empty() || d < best || f->rule->minWeight != out[0]->rule->minWeight || f->rule->maxWeight != out[0]->rule->maxWeight) out.clear();
    best = d;
    out.push_back(f.get());
  }
  return out;
}

const std::vector<WebFonts::Step>& WebFonts::stepsFor(const css::ComputedStyle& style) {
  if (lastSteps_ && std::get<1>(lastKey_) == style.fontWeight && std::get<2>(lastKey_) == style.italic &&
      std::get<0>(lastKey_) == style.fontFamilies) {
    return *lastSteps_;
  }
  if (steps_.size() > 1000) facesChanged();
  lastKey_ = {style.fontFamilies, style.fontWeight, style.italic};
  const auto [it, isNew] = steps_.try_emplace(lastKey_);
  std::vector<Step>& steps = it->second;
  lastSteps_ = &steps;
  if (!isNew) return steps;
  for (const std::string& family : style.fontFamilies) {
    auto faces = isGeneric(family) ? std::vector<Face*>() : bestOf(family, style.fontWeight, style.italic);
    if (!faces.empty()) {
      steps.push_back({std::move(faces), {}});
    } else {
      if (steps.empty() || steps.back().families.empty()) steps.emplace_back();
      steps.back().families.push_back(family);
    }
  }
  return steps;
}

const gfx::Font* WebFonts::fontFor(const css::ComputedStyle& style, char32_t character) {
  const bool isAny = character == kAnyCharacter;
  if (isAny) character = U' ';
  if (faces_.empty()) return system_ ? system_->fontFor(style, character) : nullptr;
  const std::vector<Step>& steps = stepsFor(style);
  for (size_t i = 0; i < steps.size(); ++i) {
    const Step& s = steps[i];
    for (size_t k = s.faces.size(); k-- > 0;) {
      Face& f = *s.faces[k];
      if (!f.rule->covers(character)) continue;
      if (f.state == State::Unloaded) start(f);
      if (f.state != State::Loaded) continue;
      const gfx::Font* font = fontOf(f, style);
      if (font && (isAny || font->hasGlyph(character))) return font;
    }
    if (s.families.empty() || !system_) continue;
    if (i + 1 == steps.size()) return system_->fontFor(s.families, style.fontWeight, style.italic, character);
    const gfx::Font* font = system_->installed(s.families, style.fontWeight, style.italic);
    if (font && font->hasGlyph(character)) return font;
  }
  if (!system_) return nullptr;
  static const std::vector<std::string> kAny{"serif"};
  return system_->fontFor(kAny, style.fontWeight, style.italic, character);
}

const gfx::Font* WebFonts::fontOf(Face& f, const css::ComputedStyle& style) {
  const css::FontFaceRule& r = *f.rule;
  const uint16_t weight = std::clamp(style.fontWeight, r.minWeight, r.maxWeight);
  const bool bold = style.fontWeight >= 600 && r.maxWeight < 600, italic = style.italic && !r.italic;
  if (!f.local.empty()) {
    gfx::FontOptions changes;
    changes.sizeAdjust = r.sizeAdjust;
    changes.ascent = r.ascent;
    changes.descent = r.descent;
    changes.lineGap = r.lineGap;
    return system_ ? system_->installed({f.local}, style.fontWeight, style.italic, changes) : nullptr;
  }
  for (const Instance& one : f.instances) {
    if (one.weight == weight && one.bold == bold && one.italic == italic) return one.font.get();
  }
  if (f.instances.size() >= kMaxInstances) return f.instances[0].font.get();
  gfx::FontOptions options;
  options.weight = weight;
  options.syntheticBold = bold;
  options.syntheticItalic = italic;
  options.sizeAdjust = r.sizeAdjust;
  options.ascent = r.ascent;
  options.descent = r.descent;
  options.lineGap = r.lineGap;
  f.instances.push_back({weight, bold, italic, gfx::Font::create(f.data, options)});
  return f.instances.back().font.get();
}

// ---- Loading ----

void WebFonts::start(Face& f) {
  if (f.state != State::Unloaded) return;
  f.state = State::Loading;
  ++loading_;
  tryNext(f);
}

void WebFonts::finish(Face& f, State state) {
  if (f.state == State::Loading) --loading_;
  f.state = state;
}

bool WebFonts::useFile(Face& f, std::vector<uint8_t> file) {
  gfx::FontData data = gfx::Font::unpack(std::move(file));
  if (!data || !gfx::Font::create(data, gfx::FontOptions())) return false;
  f.data = std::move(data);
  finish(f, State::Loaded);
  return true;
}

void WebFonts::tryNext(Face& f) {
  while (f.next < f.rule->sources.size()) {
    const css::FontFaceRule::Source& source = f.rule->sources[f.next++];
    if (source.isLocal) {
      if (!system_) continue;
      const gfx::Font* font = system_->installed({source.name}, f.rule->minWeight, f.rule->italic);
      if (!font && system_->isWaiting()) {
        --f.next;  // systemChanged() comes back to it
        return;
      }
      if (!font) continue;
      f.local = source.name;
      return finish(f, State::Loaded);
    }
    ipc::StartFetch request{.kind = ipc::FetchKind::Font,
                            .url = source.name,
                            .mode = ipc::RequestMode::Cors,
                            .credentials = ipc::Credentials::SameOrigin};
    const auto url = url::Url::parse(source.name);
    if (!url) continue;
    if (url->isHttp()) {
      f.file.clear();
      f.isUseless = false;
      fetching_[fetch_(std::move(request))] = f.id;
      return;
    }
    if (!mayLoad_(request)) continue;
    if (url->scheme() == "data") {
      auto data = parseDataUrl(*url);
      if (data && useFile(f, std::move(data->bytes))) return;
    } else if (url->scheme() == "blob") {
      const auto blob = blobs_(url->href(false));
      if (blob && useFile(f, {blob->begin(), blob->end()})) return;
    }
  }
  finish(f, State::Failed);
}

void WebFonts::systemChanged() {
  if (loading_ == 0) return;
  for (const auto& f : faces_) {
    if (f->state != State::Loading || f->next >= f->rule->sources.size() || !f->rule->sources[f->next].isLocal) continue;
    if (std::any_of(fetching_.begin(), fetching_.end(), [&](const auto& one) { return one.second == f->id; })) continue;
    tryNext(*f);
  }
}

bool WebFonts::onResponseStart(const ipc::ResponseStart& m) {
  const auto it = fetching_.find(m.fetch);
  if (it == fetching_.end()) return false;
  if (Face* f = find(it->second)) f->isUseless |= m.status >= 400;
  return true;
}

bool WebFonts::onResponseData(ipc::FetchId fetch, std::span<const uint8_t> bytes) {
  const auto it = fetching_.find(fetch);
  if (it == fetching_.end()) return false;
  Face* f = find(it->second);
  if (!f || f->isUseless) return true;
  f->isUseless = f->file.size() + bytes.size() > kMaxFile;
  if (f->isUseless) {
    f->file = {};
  } else {
    f->file.insert(f->file.end(), bytes.begin(), bytes.end());
  }
  return true;
}

bool WebFonts::onResponseEnd(const ipc::ResponseEnd& m) {
  const auto it = fetching_.find(m.fetch);
  if (it == fetching_.end()) return false;
  Face* f = find(it->second);
  fetching_.erase(it);
  if (!f) return true;
  auto file = std::exchange(f->file, {});
  if (!m.error.empty() || f->isUseless || !useFile(*f, std::move(file))) tryNext(*f);
  if (f->state == State::Loaded && f->isUsed) onChange_();
  return true;
}

// ---- For scripts ----

std::vector<uint32_t> WebFonts::faces() {
  std::vector<uint32_t> out;
  for (const auto& f : faces_) {
    if (f->isUsed) out.push_back(f->id);
  }
  return out;
}

const css::FontFaceRule* WebFonts::rule(uint32_t id) {
  const Face* f = find(id);
  return f ? f->rule.get() : nullptr;
}

bindings::FontBook::State WebFonts::state(uint32_t id) {
  const Face* f = find(id);
  return f ? f->state : State::Failed;
}

bool WebFonts::isFromSheet(uint32_t id) {
  const Face* f = find(id);
  return f && f->isFromSheet;
}

uint32_t WebFonts::create(css::FontFaceRule rule, std::optional<std::string> file) {
  if (faces_.size() >= kMaxFaces) return 0;
  faces_.push_back(std::make_unique<Face>());
  Face& f = *faces_.back();
  f.id = ++lastId_;
  f.rule = std::make_shared<const css::FontFaceRule>(std::move(rule));
  if (file && !useFile(f, {file->begin(), file->end()})) f.state = State::Failed;
  return f.id;
}

void WebFonts::change(uint32_t id, css::FontFaceRule rule) {
  Face* f = find(id);
  if (!f) return;
  f->rule = std::make_shared<const css::FontFaceRule>(std::move(rule));
  for (Instance& one : f->instances) oldFonts_.push_back(std::move(one.font));
  f->instances.clear();
  facesChanged();
  if (f->isUsed) onChange_();
}

void WebFonts::load(uint32_t id) {
  if (Face* f = find(id)) {
    start(*f);
    if (f->state == State::Loaded && f->isUsed) onChange_();
  }
}

void WebFonts::use(uint32_t id, bool isUsed) {
  Face* f = find(id);
  if (!f || f->isFromSheet || f->isUsed == isUsed) return;
  f->isUsed = isUsed;
  facesChanged();
  onChange_();
}

std::vector<uint32_t> WebFonts::matching(const css::ComputedStyle& font, const std::string& text) {
  std::vector<uint32_t> out;
  for (const std::string& family : font.fontFamilies) {
    for (Face* f : bestOf(family, font.fontWeight, font.italic)) {
      int32_t at = 0;
      const auto size = static_cast<int32_t>(text.size());
      while (at < size) {
        UChar32 character;
        U8_NEXT_OR_FFFD(text.data(), at, size, character);
        if (f->rule->covers(static_cast<char32_t>(character))) {
          out.push_back(f->id);
          break;
        }
      }
    }
  }
  return out;
}

bool WebFonts::isSettled() {
  bringUpToDate_();
  return loading_ == 0;
}

}  // namespace twb::renderer
