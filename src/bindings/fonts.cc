// document.fonts, and the fonts that scripts add to it.

#include <algorithm>

#include "bindings/glue.h"
#include "css/font_face.h"
#include "css/serialize.h"

namespace twb::bindings {

using namespace js;
using State = FontBook::State;

namespace {

struct Descriptor {
  const char *name, *css;
};
constexpr Descriptor kDescriptors[] = {{"style", "font-style"},
                                       {"weight", "font-weight"},
                                       {"stretch", "font-stretch"},
                                       {"unicodeRange", "unicode-range"},
                                       {"featureSettings", "font-feature-settings"},
                                       {"variationSettings", "font-variation-settings"},
                                       {"display", "font-display"},
                                       {"ascentOverride", "ascent-override"},
                                       {"descentOverride", "descent-override"},
                                       {"lineGapOverride", "line-gap-override"},
                                       {"sizeAdjust", "size-adjust"}};

const char* textOf(State s) {
  return s == State::Loaded ? "loaded" : s == State::Failed ? "error" : s == State::Loading ? "loading" : "unloaded";
}

FontFaceSet* setOf(Context& c) {
  return c.single("fonts", [&] {
    auto* s = c.make<FontFaceSet>(Id::FontFaceSet);
    s->ready = newPromise(c.vm());
    return s;
  });
}

State stateOf(Context& c, const FontFace& f) {
  FontBook* const book = c.client().fonts();
  return f.number && book ? book->state(f.number) : f.known;
}

std::string get(Context& c, FontFace& f, const char* name) {
  FontBook* const book = c.client().fonts();
  const css::FontFaceRule* r = book && f.number ? book->rule(f.number) : nullptr;
  return r ? r->text(name) : css::FontFaceRule().text(name);
}

void set(Context& c, FontFace& f, const char* name, const std::string& value) {
  FontBook* const book = c.client().fonts();
  const css::FontFaceRule* r = book && f.number ? book->rule(f.number) : nullptr;
  css::FontFaceRule next = r ? *r : css::FontFaceRule();
  if (!css::setDescriptor(next, name, value, nullptr)) return domError(c, "SyntaxError", "'" + value + "' is no valid " + name);
  if (r) book->change(f.number, std::move(next));
}

// Settles the promise of one whose state is different now.
void look(Context& c, FontFace& f) {
  const State now = stateOf(c, f);
  if (now == f.known) return;
  f.known = now;
  if (now == State::Loaded) resolvePromise(c.vm(), f.loaded, &f);
  if (now == State::Failed) {
    FontBook* const book = c.client().fonts();
    const css::FontFaceRule* r = book ? book->rule(f.number) : nullptr;
    const bool isData = r && r->sources.empty();  // the script gave the file itself
    rejectPromise(c.vm(), f.loaded, isData ? c.domException("SyntaxError", "this is no font") : c.domException("NetworkError", "the font cannot be loaded"));
    f.loaded->isHandled = true;  // nobody has to care
  }
}

FontFace* make(Context& c, uint32_t number) {
  auto* f = c.make<FontFace>(Id::FontFace, number);
  f->loaded = newPromise(c.vm());
  // The set keeps it as long as anything may come of it.
  if (number) setOf(c)->faces[number] = f;
  return f;
}

// Those that are being loaded. Some are there before anybody gets to look again.
void noteLoading(FontFaceSet& s, FontBook& book) {
  for (const uint32_t n : book.faces()) {
    if (book.state(n) == State::Loading && std::find(s.loadingNow.begin(), s.loadingNow.end(), n) == s.loadingNow.end()) s.loadingNow.push_back(n);
  }
}

Event* loadEvent(Context& c, const char* type, const std::vector<FontFace*>& faces) {
  Array* list = c.vm().array();
  for (FontFace* f : faces) list->push(f);
  return c.event(Id::FontFaceSetLoadEvent, type, false, false, {{"fontfaces", list}});
}

}  // namespace

FontFace* FontFaceSet::face(Context& c, uint32_t number) {
  const auto it = faces.find(number);
  FontFace* f = it == faces.end() ? make(c, number) : it->second;
  look(c, *f);
  return f;
}

void Context::fontsChanged() {
  auto* s = static_cast<FontFaceSet*>(findSingle("fonts"));
  FontBook* const book = client_->fonts();
  if (!s || !book) return;
  const Entry entry(*this);
  // Handlers may change what is in there.
  std::vector<FontFace*> all;
  ValueList kept(vm_);
  for (const auto& [number, f] : s->faces) {
    all.push_back(f);
    kept.push(f);
  }
  for (FontFace* f : all) look(*this, *f);
  noteLoading(*s, *book);
  const bool isLoading = std::any_of(s->loadingNow.begin(), s->loadingNow.end(), [&](uint32_t n) { return book->state(n) == State::Loading; });
  if (!s->loadingNow.empty() && !s->isLoading) {
    s->isLoading = true;
    if (std::exchange(s->isReady, false)) s->ready = newPromise(vm_);
    std::vector<FontFace*> faces;
    for (const uint32_t n : s->loadingNow) faces.push_back(s->face(*this, n));
    dispatch(*loadEvent(*this, "loading", faces), *s);
  }
  if (isLoading || readyState == "loading") return;
  if (!s->isReady) {
    s->isReady = true;
    resolvePromise(vm_, s->ready, s);
  }
  if (!std::exchange(s->isLoading, false)) return;
  std::vector<FontFace*> good, bad;
  for (const uint32_t n : std::exchange(s->loadingNow, {})) {
    if (book->rule(n)) (book->state(n) == State::Loaded ? good : bad).push_back(s->face(*this, n));
  }
  dispatch(*loadEvent(*this, "loadingdone", good), *s);
  if (!bad.empty()) dispatch(*loadEvent(*this, "loadingerror", bad), *s);
}

// ---- FontFace ----

FontFace* FontFace_new(Context& c, const std::string& family, Value source, Value init) {
  VM& vm = c.vm();
  FontBook* const book = c.client().fonts();
  css::FontFaceRule rule;
  std::string problem;
  // Written as a string, so that every name is valid.
  if (!css::setDescriptor(rule, "font-family", css::quoted(family), nullptr)) problem = "family";
  for (const Descriptor& d : kDescriptors) {
    const Value v = member(vm, init, d.name);
    if (vm.hasException()) return nullptr;
    if (v.isUndefined()) continue;
    const std::string text = toText(vm, v);
    if (vm.hasException()) return nullptr;
    if (!css::setDescriptor(rule, d.css, text, nullptr)) problem = d.name;
  }
  std::optional<std::string> file;
  std::span<uint8_t> bytes;
  if (js::bytesOf(source, bytes)) {
    file = std::string(bytes.begin(), bytes.end());
  } else {
    const std::string text = toText(vm, source);
    if (vm.hasException()) return nullptr;
    const auto resolve = [&](std::string_view u) {
      const auto url = c.resolve(u);
      return url ? url->href() : std::string();
    };
    if (!css::setDescriptor(rule, "src", text, resolve)) problem = "source";
  }
  if (!problem.empty() || !book) {
    FontFace* f = make(c, 0);
    f->known = State::Failed;
    rejectPromise(vm, f->loaded, c.domException("SyntaxError", "the " + problem + " of the font is not valid"));
    f->loaded->isHandled = true;
    return f;
  }
  FontFace* f = make(c, book->create(std::move(rule), std::move(file)));
  look(c, *f);
  return f;
}

std::string FontFace_family(Context& c, FontFace& self) { return get(c, self, "font-family"); }
void FontFace_set_family(Context& c, FontFace& self, const std::string& v) { set(c, self, "font-family", css::quoted(v)); }
#define X(name, css)                                                                        \
  std::string FontFace_##name(Context& c, FontFace& self) { return get(c, self, css); }     \
  void FontFace_set_##name(Context& c, FontFace& self, const std::string& v) { set(c, self, css, v); }
X(style, "font-style")
X(weight, "font-weight")
X(stretch, "font-stretch")
X(unicodeRange, "unicode-range")
X(featureSettings, "font-feature-settings")
X(variationSettings, "font-variation-settings")
X(display, "font-display")
X(ascentOverride, "ascent-override")
X(descentOverride, "descent-override")
X(lineGapOverride, "line-gap-override")
X(sizeAdjust, "size-adjust")
#undef X
std::string FontFace_status(Context& c, FontFace& self) {
  look(c, self);
  return textOf(self.known);
}
Value FontFace_loaded(Context&, FontFace& self) { return self.loaded; }
Value FontFace_load(Context& c, FontFace& self) {
  if (FontBook* const book = c.client().fonts(); book && self.number) {
    book->load(self.number);
    look(c, self);
    noteLoading(*setOf(c), *book);
    c.post([&c] { c.fontsChanged(); });
  }
  return self.loaded;
}

// ---- FontFaceSet ----

FontFaceSet* Document_fonts(Context& c, dom::Document&) { return setOf(c); }
FontFaceSet* WorkerGlobalScope_fonts(Context& c, EventTarget&) { return setOf(c); }

uint32_t FontFaceSet_size(Context& c, FontFaceSet&) {
  FontBook* const book = c.client().fonts();
  return book ? static_cast<uint32_t>(book->faces().size()) : 0;
}
FontFaceSet* FontFaceSet_add(Context& c, FontFaceSet& self, FontFace* font) {
  FontBook* const book = c.client().fonts();
  if (!book || !font->number) return &self;
  if (book->isFromSheet(font->number)) {
    domError(c, "InvalidModificationError", "the font is that of a stylesheet");
    return nullptr;
  }
  book->use(font->number, true);
  noteLoading(self, *book);
  c.post([&c] { c.fontsChanged(); });
  return &self;
}
bool FontFaceSet_has(Context& c, FontFaceSet&, FontFace* font) {
  FontBook* const book = c.client().fonts();
  const auto all = book ? book->faces() : std::vector<uint32_t>();
  return font->number && std::find(all.begin(), all.end(), font->number) != all.end();
}
bool FontFaceSet_delete(Context& c, FontFaceSet& self, FontFace* font) {
  FontBook* const book = c.client().fonts();
  if (!FontFaceSet_has(c, self, font) || book->isFromSheet(font->number)) return false;
  book->use(font->number, false);
  return true;
}
void FontFaceSet_clear(Context& c, FontFaceSet&) {
  FontBook* const book = c.client().fonts();
  if (!book) return;
  for (const uint32_t n : book->faces()) book->use(n, false);
}
void FontFaceSet_pairs(Context& c, FontFaceSet& self, ValueList& keys, ValueList& values) {
  FontBook* const book = c.client().fonts();
  if (!book) return;
  for (const uint32_t n : book->faces()) {
    FontFace* f = self.face(c, n);
    keys.push(f);
    values.push(f);
  }
}

Value FontFaceSet_load(Context& c, FontFaceSet& self, const std::string& font, const std::string& text) {
  VM& vm = c.vm();
  FontBook* const book = c.client().fonts();
  const auto style = css::parseFont(font);
  if (!style || !book) {
    PromiseObject* p = newPromise(vm);
    rejectPromise(vm, p, c.domException("SyntaxError", "'" + font + "' is no valid font"));
    return p;
  }
  ValueList promises(vm);
  for (const uint32_t n : book->matching(*style, text)) {
    book->load(n);
    promises.push(self.face(c, n)->loaded);
  }
  noteLoading(self, *book);
  c.post([&c] { c.fontsChanged(); });
  Object* const type = vm.intrinsic(Intrinsic::Promise);
  return call(vm, type->get(vm, vm.key("all")), type, {Value(vm.arrayFrom(promises))});
}
bool FontFaceSet_check(Context& c, FontFaceSet&, const std::string& font, const std::string& text) {
  FontBook* const book = c.client().fonts();
  const auto style = css::parseFont(font);
  if (!style) {
    domError(c, "SyntaxError", "'" + font + "' is no valid font");
    return false;
  }
  if (!book) return true;
  const auto wanted = book->matching(*style, text);
  return std::all_of(wanted.begin(), wanted.end(), [&](uint32_t n) { return book->state(n) == State::Loaded; });
}
Value FontFaceSet_ready(Context& c, FontFaceSet& self) {
  FontBook* const book = c.client().fonts();
  // What is in the document now may want more of them.
  if (self.isReady && book && !book->isSettled()) {
    self.isReady = false;
    self.ready = newPromise(c.vm());
  }
  c.client().scheduleFrame();
  return self.ready;
}
std::string FontFaceSet_status(Context& c, FontFaceSet&) {
  FontBook* const book = c.client().fonts();
  if (!book) return "loaded";
  const auto all = book->faces();
  return std::any_of(all.begin(), all.end(), [&](uint32_t n) { return book->state(n) == State::Loading; }) ? "loading" : "loaded";
}

}  // namespace twb::bindings
