#include "bindings/wrapper.h"

#include <algorithm>

#include "bindings/context.h"

namespace twb::bindings {

using namespace js;

// ---- Objects with properties of their own kind ----

// What a name or index stands for, or Value::empty().
Value Exotic::lookUp(Context& c, PropertyKey key, bool& isIndex) {
  isIndex = false;
  if (key.isIndex() && hasIndices()) {
    isIndex = true;
    return key.index() < size(c) ? at(c, key.index()) : Value::empty();
  }
  if (key.isSymbol()) return Value::empty();
  if (!overridesBuiltIns()) {
    Value v;
    uint8_t attributes = 0;
    if (getDirect(key, v, attributes)) return Value::empty();
    for (Object* p = prototype(); p; p = p->prototype()) {
      if (p->getDirect(key, v, attributes)) return Value::empty();
    }
  }
  return named(c, js::toString(c.vm(), key.toValue(c.vm())));
}

bool Exotic::getOwnProperty(VM& vm, PropertyKey key, PropertyDescriptor& out) {
  Context& c = Context::of(vm);
  bool isIndex = false;
  TRY(const Value v, lookUp(c, key, isIndex));
  if (v.isEmpty()) return !isIndex && Object::getOwnProperty(vm, key, out);
  const bool isEnumerable = isIndex || areNamesEnumerable();
  const bool isWritable = !isIndex && (canSetNames() || canHideNames());
  out = PropertyDescriptor::data(v, static_cast<uint8_t>(kConfigurable | (isEnumerable ? kEnumerable : 0) | (isWritable ? kWritable : 0)));
  return true;
}

bool Exotic::defineOwnProperty(VM& vm, PropertyKey key, const PropertyDescriptor& d) {
  Context& c = Context::of(vm);
  if (key.isIndex() && hasIndices()) {
    const bool isSet = !d.isAccessor() && setAt(c, key.index(), d.value);
    c.world().afterOperation();
    return isSet;
  }
  if (!key.isSymbol()) {
    if (canSetNames()) {
      if (d.isAccessor()) return false;
      setNamed(c, js::toString(vm, key.toValue(vm)), d.value);
      c.world().afterOperation();
      return !vm.hasException();
    }
    bool isIndex = false;
    TRY(const Value v, lookUp(c, key, isIndex));
    if (!v.isEmpty()) return false;
  }
  return Object::defineOwnProperty(vm, key, d);
}

bool Exotic::set(VM& vm, PropertyKey key, Value value, Value receiver) {
  Context& c = Context::of(vm);
  if (receiver == Value(this) && !key.isSymbol()) {
    if (key.isIndex() && hasIndices()) {
      const bool isSet = setAt(c, key.index(), value);
      c.world().afterOperation();
      return isSet;
    }
    if (canSetNames()) {
      if (!overridesBuiltIns()) {
        // Attributes such as `cssText` come first.
        Value stored;
        uint8_t attributes = 0;
        for (Object* p = prototype(); p; p = p->prototype()) {
          if (p->getDirect(key, stored, attributes) && attributes & kAccessor) return Object::set(vm, key, value, receiver);
        }
      }
      setNamed(c, js::toString(vm, key.toValue(vm)), value);
      c.world().afterOperation();
      return !vm.hasException();
    }
  }
  return Object::set(vm, key, value, receiver);
}

Value Exotic::get(VM& vm, PropertyKey key, Value receiver) {
  bool isIndex = false;
  TRY(const Value v, lookUp(Context::of(vm), key, isIndex));
  return v.isEmpty() ? Object::get(vm, key, receiver) : v;
}

bool Exotic::deleteProperty(VM& vm, PropertyKey key) {
  Context& c = Context::of(vm);
  bool isIndex = false;
  TRY(const Value v, lookUp(c, key, isIndex));
  if (v.isEmpty()) return isIndex || Object::deleteProperty(vm, key);
  if (isIndex || !canRemoveNames()) return false;
  removeNamed(c, js::toString(vm, key.toValue(vm)));
  c.world().afterOperation();
  return !vm.hasException();
}

void Exotic::ownKeys(VM& vm, ValueList& out) {
  Context& c = Context::of(vm);
  if (hasIndices()) {
    for (uint32_t i = 0; i < size(c); ++i) out.push(PropertyKey(i).toValue(vm));
  }
  ValueList list(vm);
  names(c, list);
  for (const Value name : list) {
    const Value v = vm.intern(name.asString());
    if (std::find(out.begin(), out.end(), v) == out.end()) out.push(v);
  }
  Object::ownKeys(vm, out);
}

// ---- Listeners ----

void EventTarget::trace(Tracer& t) {
  Wrapper::trace(t);
  for (const Listener& l : listeners) t.visit(l.callback);
}

bool EventTarget::hasListeners(const Atom& type) const {
  return std::any_of(listeners.begin(), listeners.end(), [&](const Listener& l) { return !l.isRemoved && l.type == type; });
}

Listener* EventTarget::handler(const Atom& type) {
  for (Listener& l : listeners) {
    if (l.isHandler && !l.isRemoved && l.type == type) return &l;
  }
  return nullptr;
}

void EventTarget::addListener(Listener l) {
  for (const Listener& o : listeners) {
    if (!o.isRemoved && !o.isHandler && o.type == l.type && o.callback == l.callback && o.isCapture == l.isCapture) return;
  }
  listeners.push_back(std::move(l));
}

void EventTarget::removeListener(const Atom& type, Value callback, bool isCapture) {
  for (Listener& l : listeners) {
    if (!l.isHandler && l.type == type && l.callback == callback && l.isCapture == isCapture) l.isRemoved = true;
  }
  if (!dispatching) std::erase_if(listeners, [](const Listener& l) { return l.isRemoved; });
}

void EventTarget::removeAllListeners() {
  for (Listener& l : listeners) l.isRemoved = true;
  if (!dispatching) listeners.clear();
}

void EventTarget::setHandler(const Atom& type, Value callback, std::string source) {
  Listener* l = handler(type);
  if (callback.isNull()) {
    if (l) l->isRemoved = true;
    if (!dispatching) std::erase_if(listeners, [](const Listener& o) { return o.isRemoved; });
    return;
  }
  if (!l) {
    listeners.push_back({.type = type, .callback = {}, .isHandler = true});
    l = &listeners.back();
  }
  l->callback = callback;
  l->source = std::move(source);
}

// ---- Nodes ----

void WindowTarget::trace(Tracer& t) {
  EventTarget::trace(t);
  t.visit(context.realm());
}

NodeWrapper::NodeWrapper(Shape* shape, Id i, dom::Node& n) : EventTarget(shape, i), node(&n) {
  n.wrapper = this;
}

NodeWrapper::~NodeWrapper() { node->wrapper = nullptr; }

void NodeWrapper::trace(Tracer& t) {
  EventTarget::trace(t);
  for (const auto& [name, o] : parts) t.visit(o);
  traceFrom(t, *node);
}

void NodeWrapper::traceFrom(Tracer& t, dom::Node& node) {
  // One can get from this node to all others in its tree, and the document.
  Context& context = Context::of(node);
  context.world().traceTree(t, node.root());
  t.visit(context.realm());
  t.visit(static_cast<NodeWrapper*>(node.document().wrapper));
}

}  // namespace twb::bindings
