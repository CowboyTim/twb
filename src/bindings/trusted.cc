#include "bindings/trusted.h"

#include <algorithm>

#include "base/strings.h"
#include "bindings/glue.h"

namespace twb::bindings {

using namespace js;

namespace {

Id idOf(TrustedKind kind) {
  return kind == TrustedKind::Html ? Id::TrustedHTML : kind == TrustedKind::Script ? Id::TrustedScript : Id::TrustedScriptURL;
}

TrustedTypePolicyFactory* factory(Context& c) {
  return c.single("trustedTypes", [&] { return c.make<TrustedTypePolicyFactory>(Id::TrustedTypePolicyFactory); });
}

// What the function of the policy makes of it; nothing if that is null.
std::optional<std::string> valueFrom(Context& c, const TrustedTypePolicy& p, TrustedKind kind, std::span<const Value> args) {
  VM& vm = c.vm();
  TRY(const Value v, js::call(vm, p.functions[static_cast<size_t>(kind)], Value(), args.data(), args.size()));
  if (v.isNullish()) return std::nullopt;
  TRY(std::string text, toText(vm, v));
  return text;
}

TrustedText* create(Context& c, const TrustedTypePolicy& p, TrustedKind kind, const std::string& input, std::span<const Value> more) {
  VM& vm = c.vm();
  if (p.functions[static_cast<size_t>(kind)].isUndefined()) {
    return vm.throwTypeError("the policy '" + p.name + "' cannot make a " + info(idOf(kind)).name);
  }
  ValueList args(vm);
  args.push(vm.string(input));
  for (const Value v : more) args.push(v);
  TRY(const auto text, valueFrom(c, p, kind, std::span<const Value>(args.data(), args.size())));
  return c.make<TrustedText>(idOf(kind), text.value_or(""));
}

}  // namespace

// ---- Sinks ----

std::string checkUntrusted(Context& c, const std::string& text, TrustedKind kind, const std::string& sink) {
  if (!c.client().requiresTrustedTypes()) return text;
  VM& vm = c.vm();
  const auto* f = static_cast<TrustedTypePolicyFactory*>(c.findSingle("trustedTypes"));
  const char* const type = info(idOf(kind)).name;
  if (f && f->defaultPolicy && !f->defaultPolicy->functions[static_cast<size_t>(kind)].isUndefined()) {
    const Value args[] = {vm.string(text), vm.string(std::string(type)), vm.string(sink)};
    TRY(const auto checked, valueFrom(c, *f->defaultPolicy, kind, args));
    if (checked) return *checked;
  }
  if (c.client().allowsUntrusted(sink, text)) return text;
  return vm.throwTypeError("the policy of the page demands a " + std::string(type) + " for '" + sink + "'");
}

std::string trusted(Context& c, Value v, TrustedKind kind, const char* sink) {
  VM& vm = c.vm();
  if (const auto* t = objectOf<TrustedText>(c, v, idOf(kind))) return t->text;
  TRY(const std::string text, toText(vm, v));
  return checkUntrusted(c, text, kind, sink);
}

std::optional<AttributeSink> attributeSink(const Context& c, std::string_view elementUri, std::string_view element,
                                           std::string_view attributeUri, const std::string& attribute) {
  const bool isHtml = elementUri == dom::kHtmlUri, isSvg = elementUri == dom::kSvgUri;
  if (attributeUri.empty() && (isHtml || isSvg || elementUri == dom::kMathMlUri) && c.isHandlerName(attribute)) {
    return AttributeSink{TrustedKind::Script, "Element " + attribute};
  }
  if (isHtml && attributeUri.empty() && element == "iframe" && attribute == "srcdoc") return AttributeSink{TrustedKind::Html, "HTMLIFrameElement srcdoc"};
  if (isHtml && attributeUri.empty() && element == "script" && attribute == "src") return AttributeSink{TrustedKind::ScriptUrl, "HTMLScriptElement src"};
  if (isSvg && (attributeUri.empty() || attributeUri == dom::kXlinkUri) && element == "script" && attribute == "href") {
    return AttributeSink{TrustedKind::ScriptUrl, "SVGScriptElement href"};
  }
  return std::nullopt;
}

std::string trustedAttribute(Context& c, const dom::Element& e, std::string_view uri, const std::string& name, const std::string& value) {
  const auto sink = c.client().requiresTrustedTypes() ? attributeSink(c, e.nsUri(), e.name().str(), uri, name) : std::nullopt;
  return sink ? checkUntrusted(c, value, sink->kind, sink->name) : value;
}

std::string trustedAttribute(Context& c, const dom::Element& e, std::string_view uri, const std::string& name, Value v) {
  VM& vm = c.vm();
  for (const TrustedKind kind : {TrustedKind::Html, TrustedKind::Script, TrustedKind::ScriptUrl}) {
    const auto* t = objectOf<TrustedText>(c, v, idOf(kind));
    if (!t) continue;
    const auto sink = attributeSink(c, e.nsUri(), e.name().str(), uri, name);
    return sink && sink->kind != kind ? checkUntrusted(c, t->text, sink->kind, sink->name) : t->text;
  }
  TRY(const std::string text, toText(vm, v));
  return trustedAttribute(c, e, uri, name, text);
}

// ---- What scripts see ----

TrustedTypePolicyFactory* WindowOrWorker_trustedTypes(Context& c, EventTarget&) { return factory(c); }

std::string TrustedHTML_toString(Context&, TrustedText& self) { return self.text; }
std::string TrustedHTML_toJSON(Context&, TrustedText& self) { return self.text; }
std::string TrustedScript_toString(Context&, TrustedText& self) { return self.text; }
std::string TrustedScript_toJSON(Context&, TrustedText& self) { return self.text; }
std::string TrustedScriptURL_toString(Context&, TrustedText& self) { return self.text; }
std::string TrustedScriptURL_toJSON(Context&, TrustedText& self) { return self.text; }

std::string TrustedTypePolicy_name(Context&, TrustedTypePolicy& self) { return self.name; }
TrustedText* TrustedTypePolicy_createHTML(Context& c, TrustedTypePolicy& self, const std::string& input, std::span<const Value> more) {
  return create(c, self, TrustedKind::Html, input, more);
}
TrustedText* TrustedTypePolicy_createScript(Context& c, TrustedTypePolicy& self, const std::string& input, std::span<const Value> more) {
  return create(c, self, TrustedKind::Script, input, more);
}
TrustedText* TrustedTypePolicy_createScriptURL(Context& c, TrustedTypePolicy& self, const std::string& input, std::span<const Value> more) {
  return create(c, self, TrustedKind::ScriptUrl, input, more);
}

TrustedTypePolicy* TrustedTypePolicyFactory_createPolicy(Context& c, TrustedTypePolicyFactory& self, const std::string& name, Value options) {
  VM& vm = c.vm();
  if (!options.isNullish() && !options.isObject()) return vm.throwTypeError("the options are no object");
  auto* p = c.make<TrustedTypePolicy>(Id::TrustedTypePolicy, name);
  constexpr const char* kNames[] = {"createHTML", "createScript", "createScriptURL"};
  for (size_t i = 0; i < p->functions.size(); ++i) {
    TRY(const Value f, member(vm, options, kNames[i]));
    if (!f.isNullish() && !isCallable(f)) return vm.throwTypeError(std::string("'") + kNames[i] + "' is no function");
    if (!f.isNullish()) p->functions[i] = f;
  }
  const bool isKnown = std::find(self.names.begin(), self.names.end(), name) != self.names.end();
  if (!c.client().allowsTrustedTypePolicy(name, isKnown)) return vm.throwTypeError("the policy of the page forbids to make the policy '" + name + "'");
  if (name == "default") {
    if (self.defaultPolicy) return vm.throwTypeError("there is a default policy already");
    self.defaultPolicy = p;
  }
  if (!isKnown) self.names.push_back(name);
  return p;
}

bool TrustedTypePolicyFactory_isHTML(Context& c, TrustedTypePolicyFactory&, Value v) { return native(c, v, Id::TrustedHTML) != nullptr; }
bool TrustedTypePolicyFactory_isScript(Context& c, TrustedTypePolicyFactory&, Value v) { return native(c, v, Id::TrustedScript) != nullptr; }
bool TrustedTypePolicyFactory_isScriptURL(Context& c, TrustedTypePolicyFactory&, Value v) { return native(c, v, Id::TrustedScriptURL) != nullptr; }
TrustedText* TrustedTypePolicyFactory_emptyHTML(Context& c, TrustedTypePolicyFactory& self) {
  if (!self.empty[0]) self.empty[0] = c.make<TrustedText>(Id::TrustedHTML, "");
  return self.empty[0];
}
TrustedText* TrustedTypePolicyFactory_emptyScript(Context& c, TrustedTypePolicyFactory& self) {
  if (!self.empty[1]) self.empty[1] = c.make<TrustedText>(Id::TrustedScript, "");
  return self.empty[1];
}
TrustedTypePolicy* TrustedTypePolicyFactory_defaultPolicy(Context&, TrustedTypePolicyFactory& self) { return self.defaultPolicy; }

std::optional<std::string> TrustedTypePolicyFactory_getAttributeType(Context& c, TrustedTypePolicyFactory&, const std::string& tag, const std::string& attribute,
                                                                     const std::optional<std::string>& uri, const std::optional<std::string>& attributeUri) {
  const std::string_view of = uri && !uri->empty() ? std::string_view(*uri) : dom::kHtmlUri;
  const auto sink = attributeSink(c, of, toAsciiLower(tag), attributeUri.value_or(""), toAsciiLower(attribute));
  return sink ? std::optional<std::string>(info(idOf(sink->kind)).name) : std::nullopt;
}
std::optional<std::string> TrustedTypePolicyFactory_getPropertyType(Context&, TrustedTypePolicyFactory&, const std::string& tag, const std::string& property,
                                                                    const std::optional<std::string>& uri) {
  if (property == "innerHTML" || property == "outerHTML") return "TrustedHTML";
  if (uri && !uri->empty() && *uri != dom::kHtmlUri) return std::nullopt;
  if (equalsIgnoreAsciiCase(tag, "iframe") && property == "srcdoc") return "TrustedHTML";
  if (!equalsIgnoreAsciiCase(tag, "script")) return std::nullopt;
  if (property == "src") return "TrustedScriptURL";
  return property == "text" || property == "innerText" || property == "textContent" ? std::optional<std::string>("TrustedScript") : std::nullopt;
}

}  // namespace twb::bindings
