#include <algorithm>

#include "base/strings.h"
#include "bindings/glue.h"
#include "css/serialize.h"

namespace twb::bindings {

using namespace js;
using css::InlineStyle;
using css::Prop;

namespace {

InlineStyle inlineStyle(Context& c, const StyleDeclaration& s) {
  return InlineStyle::parse(c.client().allowsStyle(s.element()) ? s.element().attributeOrEmpty("style") : "");
}
void store(StyleDeclaration& s, const InlineStyle& style) {
  dom::Document& d = s.element().document();
  const bool before = std::exchange(d.isStyleFromScript, true);
  s.element().setAttribute(Atom("style"), style.text());
  d.isStyleFromScript = before;
}

// "backgroundColor" and "WebkitBoxSizing" as CSS writes them.
std::string dashed(const std::string& name) {
  if (name == "cssFloat") return "float";
  if (name.find('-') != std::string::npos) return name;
  std::string out = name.starts_with("webkit") || name.starts_with("moz") ? "-" : "";
  for (const char c : name) {
    if (c >= 'A' && c <= 'Z') out += '-';
    out += asciiLower(c);
  }
  return out;
}

bool usesBox(Prop p) {
  switch (p) {
    case Prop::Width:
    case Prop::Height:
    case Prop::GridTemplateRows:
    case Prop::GridTemplateColumns:
    case Prop::MarginTop:
    case Prop::MarginRight:
    case Prop::MarginBottom:
    case Prop::MarginLeft:
    case Prop::PaddingTop:
    case Prop::PaddingRight:
    case Prop::PaddingBottom:
    case Prop::PaddingLeft: return true;
    default: return false;
  }
}

// Values that depend on the layout are the ones in use, where they are known.
void useLayout(Context& c, const dom::Element& e, css::ComputedStyle& s) {
  if (s.display == css::Display::Inline || s.display == css::Display::None || s.display == css::Display::Contents) return;
  const Metrics m = c.client().metrics(e);
  if (!m.hasBox) return;
  if (m.grid) s.grid = m.grid;
  float container = 0;
  for (const dom::Element* p = e.parentElement(); p && container == 0; p = p->parentElement()) {
    const Metrics outer = c.client().metrics(*p);
    if (outer.hasBox) container = outer.clientWidth;
  }
  for (css::Length* l : {&s.padding.top, &s.padding.right, &s.padding.bottom, &s.padding.left, &s.margin.top, &s.margin.right,
                         &s.margin.bottom, &s.margin.left}) {
    if (!l->isAuto) *l = css::Length::pixels(l->resolve(container));
  }
  float width = m.border.w, height = m.border.h;
  if (s.boxSizing == css::BoxSizing::ContentBox) {
    width -= s.border.left.width + s.border.right.width + s.padding.left.px + s.padding.right.px;
    height -= s.border.top.width + s.border.bottom.width + s.padding.top.px + s.padding.bottom.px;
  }
  s.width = css::Length::pixels(std::max(0.0f, width));
  s.height = css::Length::pixels(std::max(0.0f, height));
}

std::string valueOf(Context& c, StyleDeclaration& s, const std::string& name) {
  if (!s.isComputed) return inlineStyle(c, s).get(name);
  const auto prop = css::propertyFromName(name);
  if (!prop || *prop == Prop::Custom) return "";
  auto style = c.client().style(s.element(), s.pseudo);
  if (!style) return "";
  const auto parts = css::longhandsOf(*prop);
  if (!s.pseudo && std::any_of(parts.begin(), parts.end(), [&](Prop p) { return usesBox(css::toPhysical(p, style->direction)); })) {
    useLayout(c, s.element(), *style);
  }
  return css::serialize(*prop, *style);
}

std::vector<std::string> namesOf(Context& c, const StyleDeclaration& s) {
  if (!s.isComputed) return inlineStyle(c, s).names();
  std::vector<std::string> out;
  if (!c.client().style(s.element(), s.pseudo)) return out;
  for (size_t i = 0; i < css::kPhysicalCount; ++i) out.emplace_back(css::nameOf(static_cast<Prop>(i)));
  return out;
}

bool isReadOnly(Context& c, const StyleDeclaration& s) {
  if (s.isComputed) domError(c, "NoModificationAllowedError", "computed styles cannot be changed");
  return s.isComputed;
}

}  // namespace

uint32_t StyleDeclaration::size(Context& c) { return static_cast<uint32_t>(namesOf(c, *this).size()); }
Value StyleDeclaration::at(Context& c, uint32_t i) { return c.vm().string(CSSStyleDeclaration_item(c, *this, i)); }
Value StyleDeclaration::named(Context& c, String* name) {
  const std::string property = dashed(name->toUtf8());
  const auto prop = css::propertyFromName(property);
  if (!prop || *prop == Prop::Custom) return Value::empty();
  return c.vm().string(valueOf(c, *this, property));
}
void StyleDeclaration::setNamed(Context& c, String* name, Value v) {
  const std::string property = dashed(name->toUtf8());
  const auto prop = css::propertyFromName(property);
  if (!prop || *prop == Prop::Custom) return;
  const std::string value = v.isNull() ? "" : toText(c.vm(), v);
  if (!c.vm().hasException()) CSSStyleDeclaration_setProperty(c, *this, property, value, "");
}

std::string CSSStyleDeclaration_cssText(Context& c, StyleDeclaration& self) { return self.isComputed ? "" : inlineStyle(c, self).text(); }
void CSSStyleDeclaration_set_cssText(Context& c, StyleDeclaration& self, const std::string& value) {
  if (!isReadOnly(c, self)) store(self, InlineStyle::parse(value));
}
uint32_t CSSStyleDeclaration_length(Context& c, StyleDeclaration& self) { return self.size(c); }
std::string CSSStyleDeclaration_item(Context& c, StyleDeclaration& self, uint32_t index) {
  const auto names = namesOf(c, self);
  return index < names.size() ? names[index] : "";
}
std::string CSSStyleDeclaration_getPropertyValue(Context& c, StyleDeclaration& self, const std::string& name) { return valueOf(c, self, name); }
std::string CSSStyleDeclaration_getPropertyPriority(Context& c, StyleDeclaration& self, const std::string& name) {
  return !self.isComputed && inlineStyle(c, self).isImportant(name) ? "important" : "";
}
void CSSStyleDeclaration_setProperty(Context& c, StyleDeclaration& self, const std::string& name, const std::string& value,
                                     const std::string& priority) {
  if (isReadOnly(c, self)) return;
  if (value.empty()) {
    CSSStyleDeclaration_removeProperty(c, self, name);
    return;
  }
  if (!priority.empty() && !equalsIgnoreAsciiCase(priority, "important")) return;
  InlineStyle style = inlineStyle(c, self);
  if (style.set(name, value, !priority.empty())) store(self, style);
}
std::string CSSStyleDeclaration_removeProperty(Context& c, StyleDeclaration& self, const std::string& name) {
  if (isReadOnly(c, self)) return "";
  InlineStyle style = inlineStyle(c, self);
  const std::string old = style.get(name);
  if (style.remove(name)) store(self, style);
  return old;
}

StyleDeclaration* ElementCSSInlineStyle_style(Context& c, dom::Element& self) {
  return c.part(self, "style", [&] { return c.make<StyleDeclaration>(Id::CSSStyleDeclaration, c.wrap(self), false, std::nullopt); });
}

StyleDeclaration* Window_getComputedStyle(Context& c, EventTarget&, dom::Element* element, const std::optional<std::string>& pseudo) {
  std::optional<css::PseudoElement> which;
  if (pseudo && pseudo->ends_with(":before")) which = css::PseudoElement::Before;
  if (pseudo && pseudo->ends_with(":after")) which = css::PseudoElement::After;
  return c.make<StyleDeclaration>(Id::CSSStyleDeclaration, c.wrap(*element), true, which);
}

// ---- Media queries ----

MediaQueryList* Window_matchMedia(Context& c, EventTarget&, const std::string& query) {
  auto* q = c.make<MediaQueryList>(Id::MediaQueryList, toAsciiLower(trimHttpSpace(query)), c.client().matchesMedia(query));
  // Those that someone listens to must stay; all do, up to a number.
  constexpr uint32_t kMax = 1000;
  Array* all = c.single("mediaQueries", [&] { return c.vm().array(); });
  if (all->length() < kMax) all->push(q);
  return q;
}
std::string MediaQueryList_media(Context&, MediaQueryList& self) { return self.query; }
bool MediaQueryList_matches(Context& c, MediaQueryList& self) { return c.client().matchesMedia(self.query); }
void MediaQueryList_addListener(Context& c, MediaQueryList& self, Value callback) {
  EventTarget_addEventListener(c, self, "change", callback, {});
}
void MediaQueryList_removeListener(Context& c, MediaQueryList& self, Value callback) {
  EventTarget_removeEventListener(c, self, "change", callback, {});
}

}  // namespace twb::bindings
