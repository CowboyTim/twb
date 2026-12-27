#include <algorithm>

#include "base/strings.h"
#include "bindings/glue.h"
#include "css/matrix.h"
#include "css/terms.h"
#include "css/media.h"
#include "css/registry.h"
#include "css/serialize.h"

namespace twb::bindings {

using namespace js;
using css::InlineStyle;
using css::Prop;

namespace {

bool isFontFace(const StyleDeclaration& s) { return s.rule && s.rule->node->kind == css::RuleNode::Kind::FontFace; }

InlineStyle inlineStyle(Context& c, const StyleDeclaration& s) {
  if (s.rule) return s.rule->node->style();
  return InlineStyle::parse(c.client().allowsStyle(s.element()) ? s.element().attributeOrEmpty("style") : "");
}
void store(Context& c, StyleDeclaration& s, InlineStyle style) {
  if (s.rule) {
    s.rule->node->setStyle(std::move(style));
    c.client().sheetChanged();
    return;
  }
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
    case Prop::Top:
    case Prop::Right:
    case Prop::Bottom:
    case Prop::Left:
    case Prop::GridTemplateRows:
    case Prop::GridTemplateColumns:
    case Prop::MarginTop:
    case Prop::MarginRight:
    case Prop::MarginBottom:
    case Prop::MarginLeft:
    case Prop::PaddingTop:
    case Prop::PaddingRight:
    case Prop::PaddingBottom:
    case Prop::PaddingLeft:
    case Prop::Transform:
    case Prop::TransformOrigin:
    case Prop::PerspectiveOrigin: return true;
    default: return false;
  }
}

// Values that depend on the layout are the ones in use, where they are known.
void useSize(css::ComputedStyle& s, float width, float height) {
  using css::Term;
  if (!css::isInitial(s, Prop::Transform)) {
    const css::Matrix m = css::matrixOf(css::termsOf(s, Prop::Transform), width, height);
    const bool isFlat = m.isFlat();
    Term f = Term::numeric(Term::Kind::Function, 0);
    f.text = isFlat ? "matrix" : "matrix3d";
    for (size_t i = 0; i < 16; ++i) {
      if (isFlat && (i % 4 > 1 || i / 4 == 2)) continue;
      if (!f.parts.empty()) f.parts.push_back(Term::comma());
      f.parts.push_back(Term::numeric(Term::Kind::Number, m.m[i]));
    }
    css::setTerms(s, Prop::Transform, {f});
  }
  for (const Prop p : {Prop::TransformOrigin, Prop::PerspectiveOrigin}) {
    css::Terms t = css::termsOf(s, p);
    if (t[0].parts.size() != 2) continue;
    t[0].parts[0] = Term::length(static_cast<double>(t[0].parts[0].toLength().resolve(width)));
    t[0].parts[1] = Term::length(static_cast<double>(t[0].parts[1].toLength().resolve(height)));
    css::setTerms(s, p, std::move(t));
  }
}

void useLayout(Context& c, const dom::Element& e, css::ComputedStyle& s) {
  if (s.display == css::Display::Inline || s.display == css::Display::None || s.display == css::Display::Contents) return useSize(s, 0, 0);
  const Metrics m = c.client().metrics(e);
  if (!m.hasBox) return useSize(s, 0, 0);
  useSize(s, m.area.w, m.area.h);
  if (m.grid) s.grid = m.grid;
  if (s.position != css::Position::Static) {
    // Offsets that are given, and what they come to where they are not.
    const bool isRelative = s.position == css::Position::Relative, isSticky = s.position == css::Position::Sticky;
    const auto pair = [&](css::Length& start, css::Length& end, float room, float usedStart, float usedEnd) {
      const css::Length a = start, b = end;
      const auto one = [&](const css::Length& own, const css::Length& other, float used) {
        if (!own.isAuto) return css::Length::pixels(own.resolve(room));
        if (isSticky) return own;
        return css::Length::pixels(!isRelative ? used : other.isAuto ? 0 : -other.resolve(room));
      };
      start = one(a, b, usedStart);
      end = one(b, a, usedEnd);
    };
    const gfx::Rect& i = m.inset;
    pair(s.inset.left, s.inset.right, i.w, i.x, i.w - i.x - m.area.w - m.margin.left - m.margin.right);
    pair(s.inset.top, s.inset.bottom, i.h, i.y, i.h - i.y - m.area.h - m.margin.top - m.margin.bottom);
  }
  const auto use = [](css::Length& l, float px) {
    if (!l.isAuto || px != 0) l = css::Length::pixels(px);
  };
  use(s.padding.top, m.padding.top);
  use(s.padding.right, m.padding.right);
  use(s.padding.bottom, m.padding.bottom);
  use(s.padding.left, m.padding.left);
  use(s.margin.top, m.margin.top);
  use(s.margin.right, m.margin.right);
  use(s.margin.bottom, m.margin.bottom);
  use(s.margin.left, m.margin.left);
  float width = m.area.w, height = m.area.h;
  if (s.boxSizing == css::BoxSizing::ContentBox) {
    width -= s.border.left.width + s.border.right.width + s.padding.left.px + s.padding.right.px;
    height -= s.border.top.width + s.border.bottom.width + s.padding.top.px + s.padding.bottom.px;
  }
  s.width = css::Length::pixels(std::max(0.0f, width));
  s.height = css::Length::pixels(std::max(0.0f, height));
}

std::string valueOf(Context& c, StyleDeclaration& s, const std::string& name) {
  if (isFontFace(s)) {
    const auto& texts = s.rule->node->fontFace().texts;
    const auto it = std::find_if(texts.begin(), texts.end(), [&](const auto& t) { return equalsIgnoreAsciiCase(name, t.first); });
    return it == texts.end() ? "" : it->second;
  }
  if (!s.isComputed) return inlineStyle(c, s).get(name);
  const auto prop = css::propertyFromName(name);
  if (!prop || s.isEmpty) return "";
  // The element may be in the document of a frame.
  Context& own = Context::of(s.element());
  auto style = own.client().style(s.element(), s.pseudo);
  if (!style) return "";
  if (*prop == Prop::Custom) return css::customProperty(*style, name);
  const auto parts = css::longhandsOf(*prop);
  if (!s.pseudo && std::any_of(parts.begin(), parts.end(), [&](Prop p) { return usesBox(css::toPhysical(p, style->direction)); })) {
    useLayout(own, s.element(), *style);
  }
  return css::serialize(*prop, *style);
}

std::vector<std::string> namesOf(Context& c, const StyleDeclaration& s) {
  std::vector<std::string> out;
  if (isFontFace(s)) {
    for (const auto& [name, value] : s.rule->node->fontFace().texts) out.push_back(name);
    return out;
  }
  if (!s.isComputed) return inlineStyle(c, s).names();
  if (s.isEmpty || !Context::of(s.element()).client().style(s.element(), s.pseudo)) return out;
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
  if (!isFontFace(*this) && (!prop || *prop == Prop::Custom)) return Value::empty();
  if (isFontFace(*this) && css::FontFaceRule().text(property).empty() && property != "src" && property != "font-family") return Value::empty();
  return c.vm().string(valueOf(c, *this, property));
}
void StyleDeclaration::setNamed(Context& c, String* name, Value v) {
  const std::string property = dashed(name->toUtf8());
  const auto prop = css::propertyFromName(property);
  if (!isFontFace(*this) && (!prop || *prop == Prop::Custom)) return;
  const std::string value = v.isNull() ? "" : toText(c.vm(), v);
  if (!c.vm().hasException()) CSSStyleDeclaration_setProperty(c, *this, property, value, "");
}

std::string CSSStyleDeclaration_cssText(Context& c, StyleDeclaration& self) {
  if (!isFontFace(self)) return self.isComputed ? "" : inlineStyle(c, self).text();
  std::string out;
  for (const auto& [name, value] : self.rule->node->fontFace().texts) out += (out.empty() ? "" : " ") + name + ": " + value + ";";
  return out;
}
void CSSStyleDeclaration_set_cssText(Context& c, StyleDeclaration& self, const std::string& value) {
  if (isReadOnly(c, self)) return;
  if (!isFontFace(self)) return store(c, self, InlineStyle::parse(value));
  const auto rule = css::RuleNode::parseSheet("@font-face{" + value + "}");
  self.rule->node->clearDescriptors();
  if (rule->rules().size() == 1) {
    for (const auto& [name, text] : rule->rules()[0]->fontFace().texts) self.rule->node->setDescriptor(name, text);
  }
  c.client().sheetChanged();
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
  if (isFontFace(self)) {
    if (priority.empty() && self.rule->node->setDescriptor(name, value)) c.client().sheetChanged();
    return;
  }
  InlineStyle style = inlineStyle(c, self);
  if (style.set(name, value, !priority.empty())) store(c, self, std::move(style));
}
std::string CSSStyleDeclaration_removeProperty(Context& c, StyleDeclaration& self, const std::string& name) {
  if (isReadOnly(c, self)) return "";
  if (isFontFace(self)) {
    const std::string old = valueOf(c, self, name);
    if (self.rule->node->setDescriptor(name, "")) c.client().sheetChanged();
    return old;
  }
  InlineStyle style = inlineStyle(c, self);
  const std::string old = style.get(name);
  if (style.remove(name)) store(c, self, std::move(style));
  return old;
}

RuleObject* CSSStyleDeclaration_parentRule(Context&, StyleDeclaration& self) { return self.rule; }

StyleDeclaration* ElementCSSInlineStyle_style(Context& c, dom::Element& self) {
  return c.part(self, "style", [&] { return c.make<StyleDeclaration>(Id::CSSStyleDeclaration, c.wrap(self), false, std::nullopt); });
}

StyleDeclaration* Window_getComputedStyle(Context& c, EventTarget&, dom::Element* element, const std::optional<std::string>& pseudo) {
  std::optional<css::PseudoElement> which;
  const std::string name = pseudo ? toAsciiLower(*pseudo) : "";
  if (name == ":before" || name == "::before") which = css::PseudoElement::Before;
  if (name == ":after" || name == "::after") which = css::PseudoElement::After;
  if (name == "::file-selector-button") which = css::PseudoElement::FileButton;
  auto* s = c.make<StyleDeclaration>(Id::CSSStyleDeclaration, c.wrap(*element), true, which);
  s->isEmpty = name.starts_with(':') && !which;
  return s;
}

// ---- CSS ----

bool CSS_supports(Context&, const std::string& property, const std::optional<std::string>& value) {
  return value ? css::supports(property, *value) : css::supports(property);
}
void CSS_registerProperty(Context& c, Value definition) {
  VM& vm = c.vm();
  if (!definition.isObject()) return typeError(c, "the argument is no object");
  // In the order of the alphabet, as for all dictionaries.
  const Value inherits = member(vm, definition, "inherits");
  if (vm.hasException()) return;
  if (inherits.isUndefined()) return typeError(c, "'inherits' is missing");
  std::optional<std::string> initial;
  std::string name, syntax = "*";
  const Value value = member(vm, definition, "initialValue");
  if (vm.hasException()) return;
  if (!value.isUndefined()) initial = toText(vm, value);
  if (vm.hasException()) return;
  const Value nameValue = member(vm, definition, "name");
  if (vm.hasException()) return;
  if (nameValue.isUndefined()) return typeError(c, "'name' is missing");
  name = toText(vm, nameValue);
  if (vm.hasException()) return;
  const Value syntaxValue = member(vm, definition, "syntax");
  if (vm.hasException()) return;
  if (!syntaxValue.isUndefined()) syntax = toText(vm, syntaxValue);
  if (vm.hasException()) return;

  if (!name.starts_with("--") || name.size() == 2) return domError(c, "SyntaxError", "'" + name + "' is no name of a custom property");
  const css::TokenList list = css::tokenize(initial.value_or(""));
  const css::Tokens tokens = list.tokens;
  const css::UrlResolver resolve = [&](std::string_view u) { const url::Url base = c.baseUrl();
    const auto url = url::Url::parse(u, &base);
    return url ? url->href() : std::string(); };
  css::ParseContext context;
  context.text = list.texts[0];
  context.resolve = &resolve;
  auto rule = css::makePropertyRule(name, syntax, toBoolean(inherits), initial ? &tokens : nullptr, context);
  if (!rule) return domError(c, "SyntaxError", "the syntax or the initial value is not valid");
  if (!c.client().registerProperty(std::move(rule))) domError(c, "InvalidModificationError", "'" + name + "' is registered already");
}
std::string CSS_escape(Context&, const std::string& text) { return css::escapeIdentifier(text); }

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
