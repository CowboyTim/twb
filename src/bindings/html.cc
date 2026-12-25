#include <algorithm>
#include <cmath>

#include "base/strings.h"
#include "bindings/glue.h"
#include "bindings/node_util.h"
#include "bindings/scripts.h"
#include "bindings/svg.h"
#include "dom/forms.h"

namespace twb::bindings {

using namespace js;
using dom::Element;
using dom::Node;

Id interfaceOfHtml(const std::string& name) {
  static const std::unordered_map<std::string_view, Id> kTags = {
      {"html", Id::HTMLHtmlElement}, {"head", Id::HTMLHeadElement}, {"title", Id::HTMLTitleElement}, {"base", Id::HTMLBaseElement},
      {"link", Id::HTMLLinkElement}, {"meta", Id::HTMLMetaElement}, {"style", Id::HTMLStyleElement}, {"body", Id::HTMLBodyElement},
      {"h1", Id::HTMLHeadingElement}, {"h2", Id::HTMLHeadingElement}, {"h3", Id::HTMLHeadingElement}, {"h4", Id::HTMLHeadingElement},
      {"h5", Id::HTMLHeadingElement}, {"h6", Id::HTMLHeadingElement}, {"p", Id::HTMLParagraphElement}, {"hr", Id::HTMLHRElement},
      {"pre", Id::HTMLPreElement}, {"listing", Id::HTMLPreElement}, {"xmp", Id::HTMLPreElement}, {"blockquote", Id::HTMLQuoteElement},
      {"q", Id::HTMLQuoteElement}, {"ol", Id::HTMLOListElement}, {"ul", Id::HTMLUListElement}, {"li", Id::HTMLLIElement},
      {"dl", Id::HTMLDListElement}, {"menu", Id::HTMLMenuElement}, {"div", Id::HTMLDivElement}, {"span", Id::HTMLSpanElement},
      {"br", Id::HTMLBRElement}, {"ins", Id::HTMLModElement}, {"del", Id::HTMLModElement}, {"time", Id::HTMLTimeElement},
      {"data", Id::HTMLDataElement}, {"picture", Id::HTMLPictureElement}, {"source", Id::HTMLSourceElement}, {"img", Id::HTMLImageElement},
      {"a", Id::HTMLAnchorElement}, {"area", Id::HTMLAreaElement}, {"iframe", Id::HTMLIFrameElement}, {"embed", Id::HTMLEmbedElement}, {"param", Id::HTMLParamElement}, {"track", Id::HTMLTrackElement},
      {"object", Id::HTMLObjectElement}, {"map", Id::HTMLMapElement}, {"video", Id::HTMLVideoElement}, {"audio", Id::HTMLAudioElement},
      {"canvas", Id::HTMLCanvasElement}, {"table", Id::HTMLTableElement}, {"caption", Id::HTMLTableCaptionElement},
      {"col", Id::HTMLTableColElement}, {"colgroup", Id::HTMLTableColElement}, {"tbody", Id::HTMLTableSectionElement},
      {"thead", Id::HTMLTableSectionElement}, {"tfoot", Id::HTMLTableSectionElement}, {"tr", Id::HTMLTableRowElement},
      {"td", Id::HTMLTableCellElement}, {"th", Id::HTMLTableCellElement}, {"template", Id::HTMLTemplateElement}, {"slot", Id::HTMLSlotElement},
      {"details", Id::HTMLDetailsElement}, {"dialog", Id::HTMLDialogElement}, {"script", Id::HTMLScriptElement}, {"form", Id::HTMLFormElement},
      {"input", Id::HTMLInputElement}, {"textarea", Id::HTMLTextAreaElement}, {"button", Id::HTMLButtonElement}, {"select", Id::HTMLSelectElement},
      {"datalist", Id::HTMLDataListElement}, {"optgroup", Id::HTMLOptGroupElement}, {"option", Id::HTMLOptionElement},
      {"label", Id::HTMLLabelElement}, {"fieldset", Id::HTMLFieldSetElement}, {"legend", Id::HTMLLegendElement},
      {"output", Id::HTMLOutputElement}, {"progress", Id::HTMLProgressElement}, {"meter", Id::HTMLMeterElement}};
  static const std::unordered_set<std::string_view> kPlain = {
      "abbr", "acronym", "address", "article", "aside", "b", "basefont", "bdi", "bdo", "big", "center", "cite", "code", "dd", "dfn", "dt",
      "em", "figcaption", "figure", "footer", "header", "hgroup", "i", "kbd", "main", "mark", "nav", "nobr", "noembed", "noframes",
      "noscript", "plaintext", "rb", "rp", "rt", "rtc", "ruby", "s", "samp", "search", "section", "small", "strike", "strong", "sub",
      "summary", "sup", "tt", "u", "var", "wbr"};
  if (const auto it = kTags.find(name); it != kTags.end()) return it->second;
  return kPlain.contains(name) || dom::isCustomName(name) ? Id::HTMLElement : Id::HTMLUnknownElement;
}
Id interfaceOf(const Element& e) {
  if (e.ns() == dom::Namespace::Svg) return svgInterfaceOf(e);
  if (e.ns() == dom::Namespace::MathMl) return Id::MathMLElement;
  if (e.ns() != dom::Namespace::Html) return Id::Element;
  return e.customState == dom::CustomState::Failed && e.isValue().empty() ? Id::HTMLUnknownElement : interfaceOfHtml(e.name().str());
}

// ---- All elements ----

Dataset* HTMLOrSVGElement_dataset(Context& c, Element& self) {
  return c.part(self, "dataset", [&] { return c.make<Dataset>(Id::DOMStringMap, c.wrap(self)); });
}
std::string HTMLOrSVGElement_nonce(Context&, Element& self) { return self.nonce(); }
void HTMLOrSVGElement_set_nonce(Context&, Element& self, const std::string& value) { self.setNonce(value); }
int32_t HTMLOrSVGElement_tabIndex(Context&, Element& self) {
  const bool isFocusable = dom::isListed(self) || dom::linkAddress(self) || self.isHtml("iframe") || self.isHtml("summary");
  return reflectNumber(self, "tabindex", isFocusable ? 0 : -1, true);
}
void HTMLOrSVGElement_set_tabIndex(Context&, Element& self, int32_t value) { self.setAttribute(Atom("tabindex"), std::to_string(value)); }
void HTMLOrSVGElement_focus(Context& c, Element& self, Value) {
  if (&self.document() == &c.document()) c.client().setFocus(&self);
}
void HTMLOrSVGElement_blur(Context& c, Element& self) {
  if (c.client().focused() == &self) c.client().setFocus(nullptr);
}

namespace {

// Attributes that are "true" or "false" and otherwise come from the parent.
bool inherited(const Element& e, std::string_view name, std::string_view yes, std::string_view no, bool other) {
  for (const Element* p = &e; p; p = p->parentElement()) {
    const std::string* v = p->attribute(name);
    if (v && (v->empty() || equalsIgnoreAsciiCase(*v, yes))) return true;
    if (v && equalsIgnoreAsciiCase(*v, no)) return false;
  }
  return other;
}

}  // namespace

bool HTMLElement_translate(Context&, Element& self) { return inherited(self, "translate", "yes", "no", true); }
void HTMLElement_set_translate(Context&, Element& self, bool value) { self.setAttribute(Atom("translate"), value ? "yes" : "no"); }
void HTMLElement_click(Context& c, Element& self) {
  if (dom::isDisabled(self) && dom::isListed(self)) return;
  Event* e = c.event(Id::PointerEvent, "click", true, true);
  e->isTrusted = false;
  c.dispatch(*e, self);
}
bool HTMLElement_draggable(Context&, Element& self) {
  const std::string& v = self.attributeOrEmpty("draggable");
  if (equalsIgnoreAsciiCase(v, "true")) return true;
  return !equalsIgnoreAsciiCase(v, "false") && (self.isHtml("img") || (self.isHtml("a") && self.hasAttribute("href")));
}
void HTMLElement_set_draggable(Context&, Element& self, bool value) { self.setAttribute(Atom("draggable"), value ? "true" : "false"); }
bool HTMLElement_spellcheck(Context&, Element& self) { return inherited(self, "spellcheck", "true", "false", true); }
void HTMLElement_set_spellcheck(Context&, Element& self, bool value) { self.setAttribute(Atom("spellcheck"), value ? "true" : "false"); }
std::string HTMLElement_contentEditable(Context&, Element& self) {
  const std::string* v = self.attribute("contenteditable");
  if (!v) return "inherit";
  for (const char* known : {"false", "plaintext-only"}) {
    if (equalsIgnoreAsciiCase(*v, known)) return known;
  }
  return v->empty() || equalsIgnoreAsciiCase(*v, "true") ? "true" : "inherit";
}
void HTMLElement_set_contentEditable(Context& c, Element& self, const std::string& value) {
  if (equalsIgnoreAsciiCase(value, "inherit")) return self.removeAttribute("contenteditable");
  for (const char* known : {"true", "false", "plaintext-only"}) {
    if (equalsIgnoreAsciiCase(value, known)) return self.setAttribute(Atom("contenteditable"), known);
  }
  domError(c, "SyntaxError", "'" + value + "' is not allowed here");
}
// Nothing but form controls can be edited so far.
bool HTMLElement_isContentEditable(Context&, Element&) { return false; }

// ---- innerText ----

namespace {

// Text as it looks. Line breaks that are wanted before the next text are only
// counted, as neighbours share them.
class TextReader {
 public:
  explicit TextReader(Context& c) : c_(c) {}
  void read(const Node& parent, css::WhiteSpace space) {
    for (const Node* n = parent.firstChild(); n; n = n->nextSibling()) {
      if (const dom::Text* t = dom::asText(n)) {
        add(t->data, space);
        continue;
      }
      const Element* e = dom::asElement(n);
      if (!e) continue;
      if (e->isHtml("br")) {
        flush();
        out_ += '\n';
        isAtStart_ = true;
        continue;
      }
      const auto style = c_.client().style(*e, std::nullopt);
      if (!style || style->display == css::Display::None || dom::isTextControl(*e)) continue;
      const bool isBlock = style->display != css::Display::Inline && style->display != css::Display::InlineBlock &&
                           style->display != css::Display::Contents && style->display != css::Display::TableCell;
      const int lines = e->isHtml("p") ? 2 : isBlock ? 1 : 0;
      want(lines);
      if (style->visibility == css::Visibility::Visible || e->firstChild()) read(*e, style->whiteSpace);
      if (style->display == css::Display::TableCell && e->nextElement()) add("\t", css::WhiteSpace::Pre);
      want(lines);
    }
  }
  std::string finish() {
    while (out_.ends_with(' ') && !isPre_) out_.pop_back();
    return std::move(out_);
  }

 private:
  void want(int lines) {
    if (lines == 0) return;
    lines_ = std::max(lines_, lines);
    isAtStart_ = true;
    if (!isPre_) {
      while (out_.ends_with(' ')) out_.pop_back();
    }
  }
  void flush() {
    if (!out_.empty()) out_.append(static_cast<size_t>(lines_), '\n');
    lines_ = 0;
  }
  void add(std::string_view s, css::WhiteSpace space) {
    isPre_ = space == css::WhiteSpace::Pre || space == css::WhiteSpace::PreWrap || space == css::WhiteSpace::BreakSpaces;
    for (const char ch : s) {
      const bool isSpace = dom::isHtmlSpace(ch) && !isPre_ && !(ch == '\n' && space == css::WhiteSpace::PreLine);
      if (isSpace && (isAtStart_ || out_.ends_with(' '))) continue;
      flush();
      out_ += isSpace ? ' ' : ch;
      isAtStart_ = ch == '\n' && !isSpace;
    }
  }
  Context& c_;
  std::string out_;
  int lines_ = 0;
  bool isAtStart_ = true, isPre_ = false;
};

// Text with <br> for line breaks.
Node* fromText(dom::Document& d, const std::string& text) {
  dom::DocumentFragment& f = d.createFragment();
  for (size_t at = 0;;) {
    const size_t end = text.find_first_of("\r\n", at);
    if (end != at && at < text.size()) f.append(d.createText(text.substr(at, end == std::string::npos ? end : end - at)));
    if (end == std::string::npos) return &f;
    f.append(d.createElement("br"));
    at = end + (text[end] == '\r' && end + 1 < text.size() && text[end + 1] == '\n' ? 2 : 1);
  }
}

}  // namespace

std::string HTMLElement_innerText(Context& c, Element& self) {
  const auto style = self.isConnected() ? c.client().style(self, std::nullopt) : std::nullopt;
  if (!style || style->display == css::Display::None) return self.textContent();
  TextReader reader(c);
  reader.read(self, style->whiteSpace);
  return reader.finish();
}
void HTMLElement_set_innerText(Context&, Element& self, const std::string& value) { self.replaceChildren(fromText(self.document(), value)); }
std::string HTMLElement_outerText(Context& c, Element& self) { return HTMLElement_innerText(c, self); }
void HTMLElement_set_outerText(Context& c, Element& self, const std::string& value) {
  if (!self.parent()) return domError(c, "NoModificationAllowedError", "the element has no parent");
  self.parent()->replaceChild(*fromText(self.document(), value), self);
}

// ---- Where elements are ----

namespace {
// Whether an element with a fixed position is held by one of its ancestors instead of
// the window.
bool isFixedWithin(Context& c, const Element& e) {
  for (const Element* p = e.flatParent(); p; p = p->flatParent()) {
    if (c.client().metrics(*p).holdsFixed) return true;
  }
  return false;
}
}  // namespace
Element* HTMLElement_offsetParent(Context& c, Element& self) {
  const auto own = c.client().style(self, std::nullopt);
  if (!c.client().metrics(self).hasBox || !own || (own->position == css::Position::Fixed && !isFixedWithin(c, self)) || self.isHtml("body")) return nullptr;
  for (Element* p = self.flatParent(); p; p = p->flatParent()) {
    const auto style = c.client().style(*p, std::nullopt);
    // One in a shadow tree that `self` is not in is passed over.
    if (const dom::DocumentFragment* f = p->shadowTree(); f && !dom::containsWithShadows(*f, self)) {
      if (style && style->position == css::Position::Fixed && !isFixedWithin(c, *p)) return nullptr;
      continue;
    }
    if (p->isHtml("body") || (style && style->position != css::Position::Static)) return p;
    if (own->position == css::Position::Static && (p->isHtml("td") || p->isHtml("th") || p->isHtml("table"))) return p;
  }
  return nullptr;
}
namespace {
std::pair<float, float> offset(Context& c, Element& e) {
  const Metrics m = c.client().metrics(e);
  const Element* parent = HTMLElement_offsetParent(c, e);
  // How far things have been scrolled makes no difference.
  float scrolledX = 0, scrolledY = 0;
  const auto own = c.client().style(e, std::nullopt);
  const bool isInFlow = own && own->position != css::Position::Absolute;
  for (const Element* p = e.flatParent(); p && !p->isHtml("html"); p = p->flatParent()) {
    if (isInFlow || p == parent) {
      const auto [x, y] = c.client().scrollPosition(*p);
      scrolledX += x;
      scrolledY += y;
    }
    if (p == parent) break;
  }
  if (!parent || parent->isHtml("body")) {
    const auto [x, y] = c.client().scrollPosition();
    return {m.area.x + x + scrolledX, m.area.y + y + scrolledY};
  }
  const Metrics p = c.client().metrics(*parent);
  return {m.area.x - p.area.x - p.clientLeft + scrolledX, m.area.y - p.area.y - p.clientTop + scrolledY};
}
}  // namespace
int32_t HTMLElement_offsetTop(Context& c, Element& self) { return static_cast<int32_t>(std::lround(offset(c, self).second)); }
int32_t HTMLElement_offsetLeft(Context& c, Element& self) { return static_cast<int32_t>(std::lround(offset(c, self).first)); }
int32_t HTMLElement_offsetWidth(Context& c, Element& self) { return static_cast<int32_t>(std::lround(c.client().metrics(self).area.w)); }
int32_t HTMLElement_offsetHeight(Context& c, Element& self) { return static_cast<int32_t>(std::lround(c.client().metrics(self).area.h)); }

// ---- Particular elements ----

namespace {
std::string childText(const Element& e) {
  std::string out;
  for (const Node* n = e.firstChild(); n; n = n->nextSibling()) {
    if (const dom::Text* t = dom::asText(n)) out += t->data;
  }
  return out;
}
void setText(Element& e, const std::string& s) { e.replaceChildren(s.empty() ? nullptr : &e.document().createText(s)); }
}  // namespace

std::string HTMLTitleElement_text(Context&, Element& self) { return childText(self); }
void HTMLTitleElement_set_text(Context&, Element& self, const std::string& value) { setText(self, value); }
std::string HTMLBaseElement_href(Context& c, Element& self) {
  const std::string* v = self.attribute("href");
  const auto u = url::Url::parse(v ? *v : "", &c.url());
  return u ? u->href() : v ? *v : "";
}
void HTMLBaseElement_set_href(Context&, Element& self, const std::string& value) { self.setAttribute(Atom("href"), value); }
DOMTokenList* HTMLLinkElement_relList(Context& c, Element& self) { return tokenList(c, self, "rel"); }
DOMTokenList* HTMLAnchorElement_relList(Context& c, Element& self) { return tokenList(c, self, "rel"); }
std::string HTMLAnchorElement_text(Context&, Element& self) { return self.textContent(); }
void HTMLAnchorElement_set_text(Context&, Element& self, const std::string& value) { setText(self, value); }

namespace {
uint32_t imageSize(Context& c, Element& e, const char* name, bool isWidth) {
  const Metrics m = c.client().metrics(e);
  if (m.hasBox) return static_cast<uint32_t>(std::max(0L, std::lround(isWidth ? m.area.w : m.area.h)));
  const ImageState s = c.client().imageState(e);
  return static_cast<uint32_t>(reflectNumber(e, name, static_cast<int32_t>(isWidth ? s.width : s.height), false));
}
}  // namespace
uint32_t HTMLImageElement_width(Context& c, Element& self) { return imageSize(c, self, "width", true); }
void HTMLImageElement_set_width(Context&, Element& self, uint32_t value) { self.setAttribute(Atom("width"), std::to_string(value)); }
uint32_t HTMLImageElement_height(Context& c, Element& self) { return imageSize(c, self, "height", false); }
void HTMLImageElement_set_height(Context&, Element& self, uint32_t value) { self.setAttribute(Atom("height"), std::to_string(value)); }
int32_t HTMLImageElement_x(Context& c, Element& self) { return static_cast<int32_t>(std::lround(c.client().metrics(self).area.x + c.client().scrollPosition().first)); }
int32_t HTMLImageElement_y(Context& c, Element& self) { return static_cast<int32_t>(std::lround(c.client().metrics(self).area.y + c.client().scrollPosition().second)); }
uint32_t HTMLImageElement_naturalWidth(Context& c, Element& self) { return c.client().imageState(self).width; }
uint32_t HTMLImageElement_naturalHeight(Context& c, Element& self) { return c.client().imageState(self).height; }
bool HTMLImageElement_complete(Context& c, Element& self) { return c.client().imageState(self).isComplete; }
std::string HTMLImageElement_currentSrc(Context& c, Element& self) { return reflectUrl(c, self, "src"); }
Value HTMLImageElement_decode(Context& c, Element& self) {
  PromiseObject* p = newPromise(c.vm());
  const ImageState s = c.client().imageState(self);
  if (s.hasFailed) {
    rejectPromise(c.vm(), p, c.domException("EncodingError", "the image cannot be shown"));
  } else {
    resolvePromise(c.vm(), p, {});
  }
  return p;
}

Value HTMLIFrameElement_contentDocument(Context& c, Element& self) {
  Frame* const f = c.client().frameOf(self);
  Context* const inner = f ? f->context() : nullptr;
  return inner && c.isSameOrigin(*inner) ? toJs(*inner, &inner->document()) : Value::null();
}
Value HTMLIFrameElement_contentWindow(Context& c, Element& self) {
  Frame* const f = c.client().frameOf(self);
  return f ? c.windowOf(*f) : Value::null();
}
DOMTokenList* HTMLIFrameElement_sandbox(Context& c, Element& self) { return tokenList(c, self, "sandbox"); }
dom::DocumentFragment* HTMLTemplateElement_content(Context&, Element& self) {
  return self.templateContents() ? self.templateContents() : &self.document().createFragment();
}

std::string HTMLDialogElement_returnValue(Context&, Element& self) { return self.controlState() ? self.controlState()->value : ""; }
void HTMLDialogElement_set_returnValue(Context&, Element& self, const std::string& value) { self.control().value = value; }
void HTMLDialogElement_show(Context&, Element& self) { self.setAttribute(Atom("open"), ""); }
void HTMLDialogElement_showModal(Context& c, Element& self) {
  if (self.hasAttribute("open") || !self.isConnected()) return domError(c, "InvalidStateError", "the dialog cannot be opened");
  self.setAttribute(Atom("open"), "");
}
void HTMLDialogElement_close(Context& c, Element& self, const std::optional<std::string>& value) {
  if (!self.hasAttribute("open")) return;
  self.removeAttribute("open");
  if (value) self.control().value = *value;
  auto target = std::make_shared<Handle<NodeWrapper>>(c.vm(), c.wrap(self));
  c.post([&c, target] { c.fire(*target->get(), "close"); });
}

bool HTMLScriptElement_async(Context&, Element& self) { return self.isForceAsync || self.hasAttribute("async"); }
void HTMLScriptElement_set_async(Context&, Element& self, bool value) {
  self.isForceAsync = false;
  if (value) {
    self.setAttribute(Atom("async"), "");
  } else {
    self.removeAttribute("async");
  }
}
std::string HTMLScriptElement_text(Context&, Element& self) { return childText(self); }
// Before the text, as a script in the document runs after it.
void HTMLScriptElement_set_text(Context&, Element& self, const std::string& value) {
  self.setTrustedText(value);
  setText(self, value);
}
std::string HTMLScriptElement_innerText(Context& c, Element& self) { return HTMLElement_innerText(c, self); }
void HTMLScriptElement_set_innerText(Context& c, Element& self, const std::string& value) {
  self.setTrustedText(value);
  HTMLElement_set_innerText(c, self, value);
}
std::optional<std::string> HTMLScriptElement_textContent(Context&, Element& self) { return self.textContent(); }
void HTMLScriptElement_set_textContent(Context& c, Element& self, const std::string& value) { HTMLScriptElement_set_text(c, self, value); }
bool HTMLScriptElement_supports(Context&, const std::string& type) { return type == "classic" || type == "module" || type == "importmap"; }

namespace {
double numberAttribute(const Element& e, std::string_view name, double other) { return dom::parseNumber(e.attributeOrEmpty(name)).value_or(other); }
void setNumber(Context& c, Element& e, const char* name, double value) {
  e.setAttribute(Atom(name), js::toString(c.vm(), Value::number(value))->toUtf8());
}
}  // namespace
double HTMLProgressElement_max(Context&, Element& self) {
  const double max = numberAttribute(self, "max", 1);
  return max > 0 ? max : 1;
}
double HTMLProgressElement_value(Context& c, Element& self) { return std::clamp(numberAttribute(self, "value", 0), 0.0, HTMLProgressElement_max(c, self)); }
void HTMLProgressElement_set_value(Context& c, Element& self, double value) { setNumber(c, self, "value", value); }
void HTMLProgressElement_set_max(Context& c, Element& self, double value) { setNumber(c, self, "max", value); }
double HTMLProgressElement_position(Context& c, Element& self) {
  return self.hasAttribute("value") ? HTMLProgressElement_value(c, self) / HTMLProgressElement_max(c, self) : -1;
}
double HTMLMeterElement_min(Context&, Element& self) { return numberAttribute(self, "min", 0); }
double HTMLMeterElement_max(Context& c, Element& self) { return std::max(HTMLMeterElement_min(c, self), numberAttribute(self, "max", 1)); }
double HTMLMeterElement_value(Context& c, Element& self) {
  return std::clamp(numberAttribute(self, "value", 0), HTMLMeterElement_min(c, self), HTMLMeterElement_max(c, self));
}
double HTMLMeterElement_low(Context& c, Element& self) {
  const double min = HTMLMeterElement_min(c, self);
  return std::clamp(numberAttribute(self, "low", min), min, HTMLMeterElement_max(c, self));
}
double HTMLMeterElement_high(Context& c, Element& self) {
  const double max = HTMLMeterElement_max(c, self);
  return std::clamp(numberAttribute(self, "high", max), HTMLMeterElement_low(c, self), max);
}
double HTMLMeterElement_optimum(Context& c, Element& self) {
  const double min = HTMLMeterElement_min(c, self), max = HTMLMeterElement_max(c, self);
  return std::clamp(numberAttribute(self, "optimum", min + (max - min) / 2), min, max);
}
void HTMLMeterElement_set_low(Context& c, Element& self, double value) { setNumber(c, self, "low", value); }
void HTMLMeterElement_set_high(Context& c, Element& self, double value) { setNumber(c, self, "high", value); }
void HTMLMeterElement_set_optimum(Context& c, Element& self, double value) { setNumber(c, self, "optimum", value); }
void HTMLMeterElement_set_value(Context& c, Element& self, double value) { setNumber(c, self, "value", value); }
void HTMLMeterElement_set_min(Context& c, Element& self, double value) { setNumber(c, self, "min", value); }
void HTMLMeterElement_set_max(Context& c, Element& self, double value) { setNumber(c, self, "max", value); }

// ---- Links ----

namespace {
std::string linkPart(Context& c, const Element& e, UrlPart part) {
  const std::string* href = dom::linkAddress(e);
  const auto u = href ? c.resolve(*href) : std::nullopt;
  return u ? urlPart(*u, part) : part == UrlPart::Protocol ? ":" : "";
}
void setLinkPart(Context& c, Element& e, UrlPart part, const std::string& value) {
  const std::string* href = dom::linkAddress(e);
  auto u = href ? c.resolve(*href) : std::nullopt;
  if (!u) return;
  setUrlPart(*u, part, value);
  if (e.hasAttribute("href")) return e.setAttribute(Atom("href"), u->href());
  e.setAttribute(Atom("xlink:href"), u->href(), Atom("xlink"));
}
}  // namespace
std::string HTMLHyperlinkElementUtils_href(Context& c, Element& self) { return reflectUrl(c, self, "href"); }
void HTMLHyperlinkElementUtils_set_href(Context&, Element& self, const std::string& value) { self.setAttribute(Atom("href"), value); }
std::string LinkParts_origin(Context& c, Element& self) {
  const std::string* href = dom::linkAddress(self);
  const auto u = href ? c.resolve(*href) : std::nullopt;
  return u ? u->origin() : "";
}
#define TWB_LINK_PART(name, part)                                                                                              \
  std::string LinkParts_##name(Context& c, Element& self) { return linkPart(c, self, UrlPart::part); }         \
  void LinkParts_set_##name(Context& c, Element& self, const std::string& value) {                             \
    setLinkPart(c, self, UrlPart::part, value);                                                                                \
  }
TWB_LINK_PART(protocol, Protocol)
TWB_LINK_PART(username, Username)
TWB_LINK_PART(password, Password)
TWB_LINK_PART(host, Host)
TWB_LINK_PART(hostname, Hostname)
TWB_LINK_PART(port, Port)
TWB_LINK_PART(pathname, Pathname)
TWB_LINK_PART(search, Search)
TWB_LINK_PART(hash, Hash)
#undef TWB_LINK_PART

// ---- Tables ----

namespace {

Element* childNamed(const Element& e, std::string_view name) {
  for (Element* ch = e.firstElementChild(); ch; ch = ch->nextElement()) {
    if (ch->isHtml(name)) return ch;
  }
  return nullptr;
}
bool isSection(const Element& e) { return e.isHtml("thead") || e.isHtml("tbody") || e.isHtml("tfoot"); }
void addRows(const Element& e, std::vector<Node*>& out) {
  for (Element* ch = e.firstElementChild(); ch; ch = ch->nextElement()) {
    if (ch->isHtml("tr")) out.push_back(ch);
  }
}
// In the order in which they are shown.
void addAllRows(const Element& table, std::vector<Node*>& out) {
  for (const char* name : {"thead", "tbody", "tfoot"}) {
    for (Element* ch = table.firstElementChild(); ch; ch = ch->nextElement()) {
      if (ch->isHtml(name)) addRows(*ch, out);
      if (ch->isHtml("tr") && std::string_view(name) == "tbody") out.push_back(ch);
    }
  }
}
Element* insertAt(Context& c, Element& parent, const std::vector<Node*>& list, const char* name, int32_t index) {
  if (index < -1 || index > static_cast<int32_t>(list.size())) return c.throwDom("IndexSizeError", "there are fewer");
  Element& e = parent.document().createElement(name);
  Node* before = index < 0 || index == static_cast<int32_t>(list.size()) ? nullptr : list[static_cast<size_t>(index)];
  (before ? *before->parent() : parent).insertBefore(e, before);
  return &e;
}
void deleteAt(Context& c, const std::vector<Node*>& list, int32_t index) {
  if (index < -1 || index >= static_cast<int32_t>(list.size())) return domError(c, "IndexSizeError", "there are fewer");
  if (index == -1 && list.empty()) return;
  (index == -1 ? list.back() : list[static_cast<size_t>(index)])->remove();
}
int32_t positionIn(const std::vector<Node*>& list, const Node& n) {
  const auto it = std::find(list.begin(), list.end(), &n);
  return it == list.end() ? -1 : static_cast<int32_t>(it - list.begin());
}
void addCells(const Element& row, std::vector<Node*>& out) {
  for (Element* ch = row.firstElementChild(); ch; ch = ch->nextElement()) {
    if (ch->isHtml("td") || ch->isHtml("th")) out.push_back(ch);
  }
}

}  // namespace

Element* HTMLTableElement_caption(Context&, Element& self) { return childNamed(self, "caption"); }
Element* HTMLTableElement_tHead(Context&, Element& self) { return childNamed(self, "thead"); }
Element* HTMLTableElement_tFoot(Context&, Element& self) { return childNamed(self, "tfoot"); }
Collection* HTMLTableElement_tBodies(Context& c, Element& self) {
  return c.part(self, "tBodies", [&] {
    return elementsBelow(c, self, [&self](const Element& e) { return e.isHtml("tbody") && e.parent() == &self; });
  });
}
Collection* HTMLTableElement_rows(Context& c, Element& self) {
  return c.part(self, "rows", [&] {
    return makeCollection(c, Id::HTMLCollection, self, [&self](std::vector<Node*>& out) { addAllRows(self, out); });
  });
}
namespace {
Element* afterColumns(Element& table) {
  Element* before = table.firstElementChild();
  while (before && (before->isHtml("caption") || before->isHtml("colgroup"))) before = before->nextElement();
  return before;
}
void removeNamed(Element& table, const char* name) {
  if (Element* e = childNamed(table, name)) e->remove();
}
// Null only removes the old one.
void setSection(Context& c, Element& table, const char* name, Element* e) {
  if (e && !e->isHtml(name)) return domError(c, "HierarchyRequestError", std::string("this is no <") + name + ">");
  removeNamed(table, name);
  if (e) insert(c, table, *e, std::string_view(name) == "caption" ? table.firstChild() : std::string_view(name) == "thead" ? afterColumns(table) : nullptr);
}
}  // namespace
void HTMLTableElement_set_caption(Context& c, Element& self, Element* value) { setSection(c, self, "caption", value); }
void HTMLTableElement_set_tHead(Context& c, Element& self, Element* value) { setSection(c, self, "thead", value); }
void HTMLTableElement_set_tFoot(Context& c, Element& self, Element* value) { setSection(c, self, "tfoot", value); }
Element* HTMLTableElement_createCaption(Context&, Element& self) {
  if (Element* e = childNamed(self, "caption")) return e;
  Element& e = self.document().createElement("caption");
  self.insertBefore(e, self.firstChild());
  return &e;
}
Element* HTMLTableElement_createTHead(Context&, Element& self) {
  if (Element* e = childNamed(self, "thead")) return e;
  Element& e = self.document().createElement("thead");
  self.insertBefore(e, afterColumns(self));
  return &e;
}
Element* HTMLTableElement_createTFoot(Context&, Element& self) {
  if (Element* e = childNamed(self, "tfoot")) return e;
  Element& e = self.document().createElement("tfoot");
  self.append(e);
  return &e;
}
void HTMLTableElement_deleteCaption(Context&, Element& self) { removeNamed(self, "caption"); }
void HTMLTableElement_deleteTHead(Context&, Element& self) { removeNamed(self, "thead"); }
void HTMLTableElement_deleteTFoot(Context&, Element& self) { removeNamed(self, "tfoot"); }
Element* HTMLTableElement_createTBody(Context&, Element& self) {
  Element* last = nullptr;
  for (Element* ch = self.firstElementChild(); ch; ch = ch->nextElement()) last = ch->isHtml("tbody") ? ch : last;
  Element& e = self.document().createElement("tbody");
  self.insertBefore(e, last ? last->nextSibling() : nullptr);
  return &e;
}
Element* HTMLTableElement_insertRow(Context& c, Element& self, int32_t index) {
  std::vector<Node*> rows;
  addAllRows(self, rows);
  if (index >= -1 && index <= static_cast<int32_t>(rows.size()) && (rows.empty() || index == -1 || index == static_cast<int32_t>(rows.size()))) {
    Element* section = rows.empty() ? nullptr : rows.back()->parentElement();
    for (Element* ch = self.firstElementChild(); ch && !section; ch = ch->nextElement()) section = ch->isHtml("tbody") ? ch : nullptr;
    if (!section) section = HTMLTableElement_createTBody(c, self);
    return insertAt(c, *section, {}, "tr", -1);
  }
  return insertAt(c, self, rows, "tr", index);
}
void HTMLTableElement_deleteRow(Context& c, Element& self, int32_t index) {
  std::vector<Node*> rows;
  addAllRows(self, rows);
  deleteAt(c, rows, index);
}
Collection* HTMLTableSectionElement_rows(Context& c, Element& self) {
  return c.part(self, "rows", [&] {
    return makeCollection(c, Id::HTMLCollection, self, [&self](std::vector<Node*>& out) { addRows(self, out); });
  });
}
Element* HTMLTableSectionElement_insertRow(Context& c, Element& self, int32_t index) {
  std::vector<Node*> rows;
  addRows(self, rows);
  return insertAt(c, self, rows, "tr", index);
}
void HTMLTableSectionElement_deleteRow(Context& c, Element& self, int32_t index) {
  std::vector<Node*> rows;
  addRows(self, rows);
  deleteAt(c, rows, index);
}
int32_t HTMLTableRowElement_rowIndex(Context&, Element& self) {
  const Element* table = self.parentElement();
  if (table && isSection(*table)) table = table->parentElement();
  std::vector<Node*> rows;
  if (table && table->isHtml("table")) addAllRows(*table, rows);
  return positionIn(rows, self);
}
int32_t HTMLTableRowElement_sectionRowIndex(Context&, Element& self) {
  std::vector<Node*> rows;
  if (self.parentElement()) addRows(*self.parentElement(), rows);
  return positionIn(rows, self);
}
Collection* HTMLTableRowElement_cells(Context& c, Element& self) {
  return c.part(self, "cells", [&] {
    return makeCollection(c, Id::HTMLCollection, self, [&self](std::vector<Node*>& out) { addCells(self, out); });
  });
}
Element* HTMLTableRowElement_insertCell(Context& c, Element& self, int32_t index) {
  std::vector<Node*> cells;
  addCells(self, cells);
  return insertAt(c, self, cells, "td", index);
}
void HTMLTableRowElement_deleteCell(Context& c, Element& self, int32_t index) {
  std::vector<Node*> cells;
  addCells(self, cells);
  deleteAt(c, cells, index);
}
int32_t HTMLTableCellElement_cellIndex(Context&, Element& self) {
  std::vector<Node*> cells;
  if (self.parentElement() && self.parentElement()->isHtml("tr")) addCells(*self.parentElement(), cells);
  return positionIn(cells, self);
}

}  // namespace twb::bindings
