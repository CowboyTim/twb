#include "bindings/custom_elements.h"

#include <algorithm>

#include "bindings/glue.h"
#include "bindings/node_util.h"
#include "dom/forms.h"

namespace twb::bindings {

using namespace js;
using dom::CustomState;
using dom::Element;
using dom::Node;

namespace {
constexpr const char* kDefinition = "definition";

// For an element with this name, that is to extend it as `is` unless that is empty.
CustomDefinition* find(const CustomRegistry& r, const Atom& name, const std::string& is) {
  for (const std::string& n : {name.str(), is}) {
    const auto it = r.byName.find(n);
    if (it != r.byName.end() && it->second->localName == name.str()) return it->second;
  }
  return nullptr;
}

// Reports an exception to the window that the function is of.
void report(Context& c, Value function) {
  VM& vm = c.vm();
  if (!vm.hasException()) return;
  if (vm.isTerminating() || !function.isObject()) return c.reportException();
  const Value error = vm.takeException();
  const Realm* const realm = functionRealm(vm, function.asObject());
  if (vm.hasException()) vm.takeException();
  Context& to = realm && realm->host ? *static_cast<Context*>(realm->host) : c;
  const Context::Entry entry(to);
  to.report(error);
}
}  // namespace

void CustomDefinition::trace(Tracer& t) {
  Wrapper::trace(t);
  t.visit(context.realm());  // which keeps the context
  for (const Value v : {constructor, connected, disconnected, adopted, attributeChanged, formAssociated, formReset, formDisabled}) t.visit(v);
  for (const NodeWrapper* w : constructing) t.visit(w);
}
void CustomRegistry::trace(Tracer& t) {
  Wrapper::trace(t);
  for (const auto& [name, d] : byName) t.visit(d);
  for (const auto& [name, p] : waiting) t.visit(p);
}

CustomDefinition* definitionOf(const Element& e) {
  const auto* const w = static_cast<const NodeWrapper*>(e.wrapper);
  if (!w || e.customState != CustomState::Custom) return nullptr;
  for (const auto& [name, o] : w->parts) {
    if (name == std::string_view(kDefinition)) return static_cast<CustomDefinition*>(o);
  }
  return nullptr;
}

// ---- Reactions ----

CustomDefinition* CustomReactions::definitionFor(const Element& e) const {
  const CustomRegistry* const r = c_.customElements();
  if (!r || r->byName.empty() || e.ns() != dom::Namespace::Html || &e.document() != &c_.document()) return nullptr;
  return find(*r, e.name(), e.isValue().str());
}
CustomDefinition* CustomReactions::definitionFor(const Atom& name) const {
  const CustomRegistry* const r = c_.customElements();
  return r ? find(*r, name, "") : nullptr;
}

void CustomReactions::add(Element& e, Reaction r) {
  reactions_[&e].push_back(std::move(r));
  if (std::find(pending_.begin(), pending_.end(), &e) == pending_.end()) pending_.push_back(&e);
  c_.wantWork();
}

void CustomReactions::run() {
  // What a callback leads to is told before its function returns, so it has a list of
  // its own.
  while (!pending_.empty()) {
    const std::vector<Element*> list = std::exchange(pending_, {});
    for (Element* e : list) runFor(*e);
  }
}

void CustomReactions::runFor(Element& e) {
  VM& vm = c_.vm();
  for (;;) {
    const auto it = reactions_.find(&e);
    if (it == reactions_.end()) return;
    if (it->second.empty()) return static_cast<void>(reactions_.erase(it));
    const Reaction r = std::move(it->second.front());
    it->second.pop_front();
    const CustomDefinition& d = *r.definition;
    if (r.kind == Reaction::Upgrade) {
      if (e.customState == CustomState::Undefined) upgrade(e, *r.definition);
      continue;
    }
    ValueList args(vm);
    Value function;
    const auto text = [&](const std::optional<std::string>& s) { return s ? Value(vm.string(*s)) : Value::null(); };
    switch (r.kind) {
      case Reaction::Upgrade: break;
      case Reaction::Connected: function = d.connected; break;
      case Reaction::Disconnected: function = d.disconnected; break;
      case Reaction::Adopted:
        function = d.adopted;
        args.push(toJs(c_, r.from));
        args.push(toJs(c_, r.to));
        break;
      case Reaction::Attribute:
        function = d.attributeChanged;
        args.push(vm.string(r.name));
        args.push(text(r.before));
        args.push(text(r.after));
        args.push(r.ns.empty() ? Value::null() : Value(vm.string(r.ns)));
        break;
      case Reaction::FormAssociated:
        function = d.formAssociated;
        args.push(toJs(c_, r.to));
        break;
      case Reaction::FormReset: function = d.formReset; break;
      case Reaction::FormDisabled:
        function = d.formDisabled;
        args.push(r.isDisabled);
        break;
    }
    if (!isCallable(function)) continue;
    const Context::Entry entry(d.context);
    js::call(vm, function, toJs(c_, &e), args.data(), args.size());
    report(d.context, function);
  }
}

void CustomReactions::upgrade(Element& e, CustomDefinition& d) {
  if (e.customState != CustomState::Undefined) return;
  VM& vm = c_.vm();
  NodeWrapper* const w = c_.wrap(e);
  const Handle<NodeWrapper> kept(vm, w);
  e.customState = CustomState::Failed;
  auto& own = reactions_[&e];
  for (const dom::Attribute& a : e.attributes()) {
    const std::string name = a.localName().str();
    if (d.observed.contains(name)) {
      own.push_back({.kind = Reaction::Attribute, .definition = &d, .name = name, .ns = std::string(a.ns()), .after = a.value});
    }
  }
  if (e.isConnected() && isCallable(d.connected)) own.push_back({.kind = Reaction::Connected, .definition = &d});
  {
    const Context::Entry entry(c_, Context::Entry::Then::Nothing);
    d.constructing.push_back(w);
    if (d.disablesShadow && e.shadowRoot()) {
      c_.throwDom("NotSupportedError", "this element must not have a shadow root");
    } else {
      const Value made = construct(vm, d.constructor, nullptr, 0);
      if (!vm.hasException() && made != Value(w)) vm.throwTypeError("the constructor of a custom element has returned something else");
    }
    d.constructing.pop_back();
    if (vm.hasException()) {
      reactions_.erase(&e);
      return report(d.context, d.constructor);
    }
  }
  e.customState = CustomState::Custom;
  w->parts.emplace_back(kDefinition, &d);
  c_.world().hasCustomElements = true;
  if (d.isFormAssociated) {
    if (!e.customControl()) madeControl(e);
    checkControls();
  }
  e.document().touch();
  if (&e.document() == &c_.document()) c_.domChanged();
}
void CustomReactions::upgradeNow(Element& e, CustomDefinition& d) {
  upgrade(e, d);
  if (reactions_.contains(&e) && std::find(pending_.begin(), pending_.end(), &e) == pending_.end()) {
    pending_.push_back(&e);
    c_.wantWork();
  }
}

void CustomReactions::upgradeSoon(Element& e) {
  if (e.customState != CustomState::Undefined) return;
  if (CustomDefinition* d = definitionFor(e)) add(e, {.kind = Reaction::Upgrade, .definition = d});
}
void CustomReactions::upgradeWithin(Node& root) {
  const CustomRegistry* const r = c_.customElements();
  if (!r || r->byName.empty()) return;
  for (Node* n = &root; n; n = n->nextWithShadows(&root)) {
    if (Element* e = dom::asElement(n)) upgradeSoon(*e);
  }
}

void CustomReactions::childrenChanged(const dom::Observer::Children& change) {
  const CustomRegistry* const r = c_.customElements();
  if (!c_.world().hasCustomElements && (!r || r->byName.empty())) return;
  if (change.parent.isConnected()) {
    for (const bool isAdded : {false, true}) {
      for (Node* top : isAdded ? change.added : change.removed) {
        for (Node* n = top; n; n = n->nextWithShadows(top)) {
          Element* const e = dom::asElement(n);
          if (!e || e->customState == CustomState::None) continue;
          if (CustomDefinition* d = definitionOf(*e)) {
            if (isCallable(isAdded ? d->connected : d->disconnected)) add(*e, {.kind = isAdded ? Reaction::Connected : Reaction::Disconnected, .definition = d});
          } else if (isAdded) {
            upgradeSoon(*e);
          }
        }
      }
    }
  }
  checkControls();
}

void CustomReactions::attributeChanged(Element& e, const dom::Attribute& a, const std::string* oldValue) {
  if (e.customState == CustomState::Custom) {
    CustomDefinition* const d = definitionOf(e);
    const std::string name = a.localName().str();
    if (d && isCallable(d->attributeChanged) && d->observed.contains(name)) {
      Reaction r{.kind = Reaction::Attribute, .definition = d, .name = name, .ns = std::string(a.ns())};
      if (oldValue) r.before = *oldValue;
      if (const std::string* now = e.attribute(a.name.str())) r.after = *now;
      add(e, std::move(r));
    }
  }
  if (a.name == "disabled" || a.name == "form" || a.name == "id") checkControls();
}

void CustomReactions::adopted(Element& e, dom::Document& from) {
  CustomDefinition* const d = definitionOf(e);
  // What it hasn't been told yet comes first.
  if (from.observer && &Context::of(from) != &c_) {
    CustomReactions& before = Context::of(from).customReactions();
    if (const auto it = before.reactions_.find(&e); it != before.reactions_.end()) {
      std::deque<Reaction> list = std::move(it->second);
      before.reactions_.erase(it);
      for (Reaction& r : list) add(e, std::move(r));
    }
  }
  if (d && isCallable(d->adopted)) add(e, {.kind = Reaction::Adopted, .definition = d, .from = &from, .to = &e.document()});
}

void CustomReactions::formReset(Element& e) {
  if (CustomDefinition* d = definitionOf(e)) add(e, {.kind = Reaction::FormReset, .definition = d});
}

void CustomReactions::madeControl(Element& e) {
  e.makeCustomControl();
  controls_.push_back(&e);
}
void CustomReactions::checkControls() {
  for (Element* e : controls_) {
    CustomDefinition* const d = definitionOf(*e);
    if (!d) continue;
    dom::CustomControl& state = *e->customControl();
    if (Element* form = dom::formOwner(*e); form != state.form) {
      state.form = form;
      add(*e, {.kind = Reaction::FormAssociated, .definition = d, .to = form});
    }
    if (const bool isDisabled = dom::isDisabled(*e); isDisabled != state.isDisabled) {
      state.isDisabled = isDisabled;
      add(*e, {.kind = Reaction::FormDisabled, .definition = d, .isDisabled = isDisabled});
    }
  }
}

void CustomReactions::trace(Tracer& t) {
  for (const auto& [e, list] : reactions_) {
    t.visit(static_cast<const NodeWrapper*>(e->wrapper));
    for (const Reaction& r : list) t.visit(r.definition);
  }
}
void CustomReactions::forgetAll(const dom::Document& d) {
  const auto isThere = [&](const Element* e) { return &e->document() == &d; };
  std::erase_if(reactions_, [&](const auto& r) { return isThere(r.first); });
  std::erase_if(pending_, isThere);
  std::erase_if(controls_, isThere);
}
void CustomReactions::forget(const Node& n) {
  const Element* const e = dom::asElement(&n);
  if (!e || e->customState == CustomState::None) return;
  reactions_.erase(e);
  std::erase(pending_, e);
  std::erase(controls_, e);
}

// ---- Making elements ----

Element* createElement(Context& c, dom::Document& d, std::string_view uri, const Atom& prefix, const Atom& name, const std::optional<std::string>& is) {
  VM& vm = c.vm();
  const CustomRegistry* const r = &d == &c.document() && uri == dom::kHtmlUri ? c.customElements() : nullptr;
  CustomDefinition* const definition = r ? find(*r, name, is.value_or("")) : nullptr;
  if (definition && definition->name == definition->localName) {
    Value made;
    {
      const Context::Entry entry(definition->context);
      made = construct(vm, definition->constructor, nullptr, 0);
      if (vm.hasException()) {
        report(definition->context, definition->constructor);
        made = Value::empty();
      }
    }
    if (!made.isEmpty()) {
      Element* const e = objectOf<Element>(c, made, Id::HTMLElement);
      const char* const wrong = !e                              ? nullptr
                                : !e->attributes().empty()      ? "it has attributes already"
                                : e->firstChild()               ? "it has children already"
                                : e->parent()                   ? "it is in a tree already"
                                : &e->document() != &d          ? "it is of another document"
                                : e->name() != name             ? "it has another name"
                                                                : nullptr;
      if (e && !wrong) {
        e->setPrefix(prefix);
        return e;
      }
      if (e) {
        c.throwDom("NotSupportedError", std::string("the constructor of a custom element cannot be used for this: ") + wrong);
      } else {
        vm.throwTypeError("the constructor of a custom element has not returned one");
      }
      report(definition->context, definition->constructor);
    }
    Element& e = d.createElement(uri, prefix, name);
    e.customState = CustomState::Failed;  // which makes it an HTMLUnknownElement
    return &e;
  }
  Element& e = d.createElement(uri, prefix, name);
  if (is && e.ns() == dom::Namespace::Html) {
    e.setIsValue(Atom(*is));
    e.customState = CustomState::Undefined;
    if (definition) c.customReactions().upgradeNow(e, *definition);
  }
  return &e;
}

Value constructElement(VM& vm, Args& args, Id id) {
  Context& c = Context::of(vm);
  const std::string name = info(id).name;
  if (!args.isConstruct()) return needsNew(vm, name.c_str());
  const auto fail = [&] { return vm.throwTypeError("'" + name + "' cannot be constructed like this"); };
  const CustomRegistry* const r = c.customElements();
  if (!r || !args.newTarget.isObject() || args.newTarget == Value(args.callee)) return fail();
  const auto it = r->byConstructor.find(args.newTarget.asObject());
  if (it == r->byConstructor.end()) return fail();
  CustomDefinition& d = *it->second;
  if (d.name == d.localName ? id != Id::HTMLElement : interfaceOfHtml(d.localName) != id) return fail();
  TRY(const Value own, args.newTarget.asObject()->get(vm, vm.names.prototype));
  Object* prototype = own.isObject() ? own.asObject() : nullptr;
  if (!prototype) {
    TRY(const Realm* const realm, functionRealm(vm, args.newTarget.asObject()));
    prototype = (realm && realm->host ? *static_cast<Context*>(realm->host) : c).prototype(id);
  }
  if (d.constructing.empty()) {
    Element& e = c.document().createElement(d.localName);
    if (d.name != d.localName) e.setIsValue(Atom(d.name));
    e.customState = CustomState::Custom;
    NodeWrapper* const w = c.wrap(e);
    w->setPrototype(vm, prototype);
    w->parts.emplace_back(kDefinition, &d);
    c.world().hasCustomElements = true;
    if (d.isFormAssociated) c.customReactions().madeControl(e);
    return w;
  }
  NodeWrapper*& last = d.constructing.back();
  if (!last) return vm.throwTypeError("the element is being constructed already");
  NodeWrapper* const w = std::exchange(last, nullptr);
  w->setPrototype(vm, prototype);
  return w;
}

// ---- customElements ----

CustomRegistry* Context::customElements() const { return static_cast<CustomRegistry*>(findSingle("customElements")); }
CustomRegistry* Window_customElements(Context& c, EventTarget&) {
  return c.single("customElements", [&] { return c.make<CustomRegistry>(Id::CustomElementRegistry); });
}

void CustomElementRegistry_define(Context& c, CustomRegistry& self, const std::string& name, Value constructor, Value options) {
  VM& vm = c.vm();
  if (!isConstructor(constructor)) return typeError(c, "this is no constructor");
  if (!dom::isCustomName(name)) return domError(c, "SyntaxError", "'" + name + "' is no valid name for a custom element");
  if (self.byName.contains(name)) return domError(c, "NotSupportedError", "'" + name + "' is defined already");
  if (self.byConstructor.contains(constructor.asObject())) return domError(c, "NotSupportedError", "this constructor is used already");
  std::string localName = name;
  const Value extends = member(vm, options, "extends");
  if (vm.hasException()) return;
  if (!extends.isUndefined()) {
    localName = toText(vm, extends);
    if (vm.hasException()) return;
    if (dom::isCustomName(localName)) return domError(c, "NotSupportedError", "a custom element cannot be extended");
    if (interfaceOfHtml(localName) == Id::HTMLUnknownElement) return domError(c, "NotSupportedError", "there is no element '" + localName + "'");
  }
  if (self.isDefining) return domError(c, "NotSupportedError", "another element is being defined");
  auto* const d = c.make<CustomDefinition>(Id::CustomElementRegistry, c);
  const Handle<CustomDefinition> kept(vm, d);
  d->name = name;
  d->localName = localName;
  d->constructor = constructor;
  self.isDefining = true;
  const auto read = [&] {
    Object* const o = constructor.asObject();
    const Value p = o->get(vm, vm.names.prototype);
    if (vm.hasException()) return;
    if (!p.isObject()) return typeError(c, "the prototype is no object");
    const auto callback = [&](const char* key) -> Value {
      const Value f = p.asObject()->get(vm, vm.key(key));
      if (vm.hasException() || f.isUndefined()) return {};
      if (!isCallable(f)) return typeError(c, std::string("'") + key + "' is not a function"), Value();
      return f;
    };
    const auto texts = [&](const char* key, const auto& f) {
      const Value list = o->get(vm, vm.key(key));
      if (vm.hasException() || list.isUndefined()) return;
      if (!list.isObject()) return typeError(c, std::string("'") + key + "' is no list");
      iterate(vm, list, [&](Value v) {
        const std::string s = toText(vm, v);
        if (!vm.hasException()) f(s);
        return !vm.hasException();
      });
    };
    for (const auto& [key, to] : {std::pair("connectedCallback", &d->connected), std::pair("disconnectedCallback", &d->disconnected),
                                  std::pair("adoptedCallback", &d->adopted), std::pair("attributeChangedCallback", &d->attributeChanged)}) {
      *to = callback(key);
      if (vm.hasException()) return;
    }
    if (!d->attributeChanged.isUndefined()) texts("observedAttributes", [&](const std::string& s) { d->observed.insert(s); });
    if (vm.hasException()) return;
    texts("disabledFeatures", [&](const std::string& s) {
      d->disablesInternals |= s == "internals";
      d->disablesShadow |= s == "shadow";
    });
    if (vm.hasException()) return;
    d->isFormAssociated = toBoolean(o->get(vm, vm.key("formAssociated")));
    if (vm.hasException() || !d->isFormAssociated) return;
    for (const auto& [key, to] : {std::pair("formAssociatedCallback", &d->formAssociated), std::pair("formResetCallback", &d->formReset),
                                  std::pair("formDisabledCallback", &d->formDisabled)}) {
      *to = callback(key);
      if (vm.hasException()) return;
    }
    callback("formStateRestoreCallback");
  };
  read();
  self.isDefining = false;
  if (vm.hasException()) return;
  self.byName[name] = d;
  self.byConstructor[constructor.asObject()] = d;
  for (Node* n = &c.document(); n; n = n->nextWithShadows(&c.document())) {
    Element* const e = dom::asElement(n);
    if (e && e->customState == CustomState::Undefined && e->name() == localName && (name == localName || e->isValue() == name)) c.customReactions().upgradeSoon(*e);
  }
  if (const auto it = self.waiting.find(name); it != self.waiting.end()) {
    PromiseObject* const p = it->second;
    self.waiting.erase(it);
    resolvePromise(vm, p, constructor);
  }
}

Value CustomElementRegistry_get(Context&, CustomRegistry& self, const std::string& name) {
  const auto it = self.byName.find(name);
  return it == self.byName.end() ? Value() : it->second->constructor;
}
std::optional<std::string> CustomElementRegistry_getName(Context& c, CustomRegistry& self, Value constructor) {
  if (!isConstructor(constructor)) return typeError(c, "this is no constructor"), std::nullopt;
  const auto it = self.byConstructor.find(constructor.asObject());
  return it == self.byConstructor.end() ? std::nullopt : std::optional(it->second->name);
}
Value CustomElementRegistry_whenDefined(Context& c, CustomRegistry& self, const std::string& name) {
  VM& vm = c.vm();
  if (!dom::isCustomName(name)) return c.throwDom("SyntaxError", "'" + name + "' is no valid name for a custom element");
  if (const auto it = self.byName.find(name); it != self.byName.end()) {
    PromiseObject* const p = newPromise(vm);
    resolvePromise(vm, p, it->second->constructor);
    return p;
  }
  PromiseObject*& p = self.waiting[name];
  if (!p) p = newPromise(vm);
  return p;
}
void CustomElementRegistry_upgrade(Context& c, CustomRegistry&, Node* root) { c.customReactions().upgradeWithin(*root); }

// ---- ElementInternals ----

ElementInternals* HTMLElement_attachInternals(Context& c, Element& self) {
  const auto fail = [&](const char* why) { return c.throwDom("NotSupportedError", why); };
  if (!self.isValue().empty()) return fail("this element is not a custom one of its own");
  const CustomDefinition* d = definitionOf(self);
  if (!d) {
    // While its constructor runs it is not custom yet.
    const CustomRegistry* const r = c.customElements();
    const auto it = r ? r->byName.find(self.name().str()) : decltype(r->byName.end()){};
    if (r && it != r->byName.end()) d = it->second;
  }
  if (!d) return fail("this element is not defined");
  if (d->disablesInternals) return fail("the definition of the element does not allow this");
  if (self.customState != CustomState::Custom && self.customState != CustomState::Failed) return fail("the element is not custom yet");
  NodeWrapper* const w = c.wrap(self);
  for (const auto& [name, o] : w->parts) {
    if (name == std::string_view("internals")) return fail("there are internals already");
  }
  // For what its constructor does with them.
  if (d->isFormAssociated && !self.customControl()) c.customReactions().madeControl(self);
  auto* const made = c.part(self, "internals", [&] { return c.make<ElementInternals>(Id::ElementInternals, w); });
  return made;
}

dom::DocumentFragment* ElementInternals_shadowRoot(Context&, ElementInternals& self) {
  dom::DocumentFragment* const f = self.element().shadowRoot();
  return f && f->isAvailableToInternals ? f : nullptr;
}

namespace {
dom::CustomControl* controlOf(Context& c, ElementInternals& self) {
  dom::CustomControl* const control = self.element().customControl();
  if (!control) return c.throwDom("NotSupportedError", "the element is no control of a form");
  return control;
}
}  // namespace

void ElementInternals_setFormValue(Context& c, ElementInternals& self, Value value, Value) {
  VM& vm = c.vm();
  dom::CustomControl* const control = controlOf(c, self);
  if (!control) return;
  std::optional<std::string> own;
  std::vector<dom::FormEntry> entries;
  const auto fileEntry = [](const std::string& name, const Blob& b) {
    return dom::FormEntry{name, "", true, b.name.empty() ? "blob" : b.name, b.type.empty() ? "application/octet-stream" : b.type, b.content};
  };
  if (const auto* data = objectOf<FormData>(c, value, Id::FormData)) {
    for (const auto& [name, v] : data->entries) {
      const auto* const file = objectOf<Blob>(c, v, Id::Blob);
      entries.push_back(file ? fileEntry(name, *file) : dom::FormEntry{name, toText(vm, v), false, {}, {}});
    }
  } else if (const auto* file = objectOf<Blob>(c, value, Id::Blob)) {
    const std::string& name = self.element().attributeOrEmpty("name");
    if (!name.empty()) entries.push_back(fileEntry(name, *file));
  } else if (!value.isNullish()) {
    own = toText(vm, value);
    if (vm.hasException()) return;
  }
  control->value = std::move(own);
  control->entries = std::move(entries);
}
Element* ElementInternals_form(Context& c, ElementInternals& self) { return controlOf(c, self) ? dom::formOwner(self.element()) : nullptr; }

void ElementInternals_setValidity(Context& c, ElementInternals& self, Value flags, const std::optional<std::string>& message, Value anchor) {
  VM& vm = c.vm();
  dom::CustomControl* const control = controlOf(c, self);
  if (!control) return;
  dom::Validity v;
  for (const auto& [name, to] : {std::pair("badInput", &v.badInput), std::pair("customError", &v.customError), std::pair("patternMismatch", &v.patternMismatch),
                                 std::pair("rangeOverflow", &v.rangeOverflow), std::pair("rangeUnderflow", &v.rangeUnderflow), std::pair("stepMismatch", &v.stepMismatch),
                                 std::pair("tooLong", &v.tooLong), std::pair("tooShort", &v.tooShort), std::pair("typeMismatch", &v.typeMismatch),
                                 std::pair("valueMissing", &v.valueMissing)}) {
    *to = toBoolean(member(vm, flags, name));
    if (vm.hasException()) return;
  }
  if (!v.isValid() && message.value_or("").empty()) return typeError(c, "a message is needed");
  if (!anchor.isUndefined()) {
    const Element* const e = objectOf<Element>(c, anchor, Id::HTMLElement);
    if (!e) return typeError(c, "the anchor is no element");
    if (!dom::containsWithShadows(self.element(), *e)) return domError(c, "NotFoundError", "the anchor is not in the element");
  }
  if (!v.isValid()) {
    for (size_t i = 0; i < message->size(); ++i) {
      if ((*message)[i] != '\r') {
        v.message += (*message)[i];
      } else if (i + 1 == message->size() || (*message)[i + 1] != '\n') {
        v.message += '\n';
      }
    }
  }
  control->validity = std::move(v);
  c.domChanged();
}
bool ElementInternals_willValidate(Context& c, ElementInternals& self) { return controlOf(c, self) && dom::willValidate(self.element()); }
ValidityState* ElementInternals_validity(Context& c, ElementInternals& self) { return controlOf(c, self) ? FormControl_validity(c, self.element()) : nullptr; }
std::string ElementInternals_validationMessage(Context& c, ElementInternals& self) {
  const dom::CustomControl* const control = controlOf(c, self);
  return control ? control->validity.message : "";
}
bool ElementInternals_checkValidity(Context& c, ElementInternals& self) { return controlOf(c, self) && FormControl_checkValidity(c, self.element()); }
bool ElementInternals_reportValidity(Context& c, ElementInternals& self) { return controlOf(c, self) && FormControl_reportValidity(c, self.element()); }
Collection* ElementInternals_labels(Context& c, ElementInternals& self) { return controlOf(c, self) ? FormControl_labels(c, self.element()) : nullptr; }

ElementInternals* ElementInternals_states(Context& c, ElementInternals& self) {
  if (!self.states) self.states = c.make<ElementInternals>(Id::CustomStateSet, self.owner);
  return self.states;
}
uint32_t CustomStateSet_size(Context&, ElementInternals& self) { return static_cast<uint32_t>(self.element().states().size()); }
bool CustomStateSet_has(Context&, ElementInternals& self, const std::string& value) {
  const auto all = self.element().states();
  return std::any_of(all.begin(), all.end(), [&](const Atom& a) { return a == value; });
}
namespace {
void setStates(Context& c, Element& e, std::vector<Atom> states) {
  e.setStates(std::move(states));
  if (&e.document() == &c.document()) c.domChanged();
}
}  // namespace
ElementInternals* CustomStateSet_add(Context& c, ElementInternals& self, const std::string& value) {
  if (CustomStateSet_has(c, self, value)) return &self;
  const auto all = self.element().states();
  std::vector<Atom> states(all.begin(), all.end());
  states.emplace_back(value);
  setStates(c, self.element(), std::move(states));
  return &self;
}
bool CustomStateSet_delete(Context& c, ElementInternals& self, const std::string& value) {
  const auto all = self.element().states();
  std::vector<Atom> states(all.begin(), all.end());
  if (std::erase_if(states, [&](const Atom& a) { return a == value; }) == 0) return false;
  setStates(c, self.element(), std::move(states));
  return true;
}
void CustomStateSet_clear(Context& c, ElementInternals& self) { setStates(c, self.element(), {}); }
void CustomStateSet_pairs(Context& c, ElementInternals& self, ValueList& keys, ValueList& values) {
  for (const Atom& a : self.element().states()) {
    const Value v = toJs(c, a.str());
    keys.push(v);
    values.push(v);
  }
}

}  // namespace twb::bindings
