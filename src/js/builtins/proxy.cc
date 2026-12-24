#include "js/builtins/builtins.h"

// Proxy and Reflect.
namespace twb::js {

Value Proxy::trap(VM& vm, PropertyKey name) {
  if (!vm.checkStack()) return {};
  if (!handler) return vm.throwTypeError("the proxy has been revoked");
  return getMethod(vm, handler, name);
}

namespace {

std::string quoted(PropertyKey key) { return "'" + key.toUtf8() + "'"; }

Value orNull(const Object* o) { return o ? Value(o) : Value::null(); }

}  // namespace

bool Proxy::getOwnProperty(VM& vm, PropertyKey key, PropertyDescriptor& out) {
  if (key.isPrivate()) return Object::getOwnProperty(vm, key, out);
  TRY(const Value f, trap(vm, vm.names.getOwnPropertyDescriptor));
  Object* const t = target;
  if (f.isUndefined()) return t->getOwnProperty(vm, key, out);
  TRY(const Value result, call(vm, f, handler, {t, key.toValue(vm)}));
  if (!result.isObject() && !result.isUndefined()) return vm.throwTypeError("a property descriptor has to be an object");
  PropertyDescriptor own;
  TRY(const bool found, t->getOwnProperty(vm, key, own));
  if (result.isUndefined()) {
    if (!found) return false;
    if (!own.configurable) return vm.throwTypeError(quoted(key) + " of the target has to be there");
    TRY(const bool extensible, t->isExtensible(vm));
    if (!extensible) return vm.throwTypeError(quoted(key) + " of the target has to be there");
    return false;
  }
  TRY(const bool extensible, t->isExtensible(vm));
  PropertyDescriptor d;
  TRY_VOID(toDescriptor(vm, result, d));
  // Completes it.
  if (d.isAccessor()) {
    d.hasGet = d.hasSet = true;
  } else {
    d.hasValue = d.hasWritable = true;
  }
  d.hasEnumerable = d.hasConfigurable = true;
  if (!isCompatibleChange(extensible, d, found ? &own : nullptr)) return vm.throwTypeError(quoted(key) + " does not fit to that of the target");
  if (!d.configurable) {
    if (!found || own.configurable) return vm.throwTypeError(quoted(key) + " can be configured in the target");
    if (d.hasWritable && !d.writable && own.writable) return vm.throwTypeError(quoted(key) + " can be written in the target");
  }
  out = d;
  return true;
}

bool Proxy::defineOwnProperty(VM& vm, PropertyKey key, const PropertyDescriptor& d) {
  if (key.isPrivate()) return Object::defineOwnProperty(vm, key, d);
  TRY(const Value f, trap(vm, vm.names.defineProperty));
  Object* const t = target;
  if (f.isUndefined()) return t->defineOwnProperty(vm, key, d);
  TRY(const Value result, call(vm, f, handler, {t, key.toValue(vm), fromDescriptor(vm, d)}));
  if (!toBoolean(result)) return false;
  PropertyDescriptor own;
  TRY(const bool found, t->getOwnProperty(vm, key, own));
  TRY(const bool extensible, t->isExtensible(vm));
  const bool isFixed = d.hasConfigurable && !d.configurable;
  if (!found) {
    if (!extensible || isFixed) return vm.throwTypeError(quoted(key) + " is not in the target");
    return true;
  }
  if (!isCompatibleChange(extensible, d, &own)) return vm.throwTypeError(quoted(key) + " does not fit to that of the target");
  if (isFixed && own.configurable) return vm.throwTypeError(quoted(key) + " can be configured in the target");
  if (own.isData() && !own.configurable && own.writable && d.hasWritable && !d.writable) return vm.throwTypeError(quoted(key) + " can be written in the target");
  return true;
}

bool Proxy::hasProperty(VM& vm, PropertyKey key) {
  TRY(const Value f, trap(vm, vm.names.has));
  Object* const t = target;
  if (f.isUndefined()) return t->hasProperty(vm, key);
  TRY(const Value result, call(vm, f, handler, {t, key.toValue(vm)}));
  if (toBoolean(result)) return true;
  PropertyDescriptor own;
  TRY(const bool found, t->getOwnProperty(vm, key, own));
  if (found) {
    if (!own.configurable) return vm.throwTypeError(quoted(key) + " of the target has to be there");
    TRY(const bool extensible, t->isExtensible(vm));
    if (!extensible) return vm.throwTypeError(quoted(key) + " of the target has to be there");
  }
  return false;
}

Value Proxy::get(VM& vm, PropertyKey key, Value receiver) {
  if (key.isPrivate()) return Object::get(vm, key, receiver);
  TRY(const Value f, trap(vm, vm.names.get));
  Object* const t = target;
  if (f.isUndefined()) return t->get(vm, key, receiver);
  TRY(const Value v, call(vm, f, handler, {t, key.toValue(vm), receiver}));
  PropertyDescriptor own;
  TRY(const bool found, t->getOwnProperty(vm, key, own));
  if (found && !own.configurable) {
    if (own.isData() && !own.writable && !sameValue(v, own.value)) return vm.throwTypeError(quoted(key) + " has another value in the target");
    if (own.isAccessor() && own.getter.isUndefined() && !v.isUndefined()) return vm.throwTypeError(quoted(key) + " has no value in the target");
  }
  return v;
}

bool Proxy::set(VM& vm, PropertyKey key, Value value, Value receiver) {
  if (key.isPrivate()) return Object::set(vm, key, value, receiver);
  TRY(const Value f, trap(vm, vm.names.set));
  Object* const t = target;
  if (f.isUndefined()) return t->set(vm, key, value, receiver);
  TRY(const Value result, call(vm, f, handler, {t, key.toValue(vm), value, receiver}));
  if (!toBoolean(result)) return false;
  PropertyDescriptor own;
  TRY(const bool found, t->getOwnProperty(vm, key, own));
  if (found && !own.configurable) {
    if (own.isData() && !own.writable && !sameValue(value, own.value)) return vm.throwTypeError(quoted(key) + " has another value in the target");
    if (own.isAccessor() && own.setter.isUndefined()) return vm.throwTypeError(quoted(key) + " cannot be set in the target");
  }
  return true;
}

bool Proxy::deleteProperty(VM& vm, PropertyKey key) {
  TRY(const Value f, trap(vm, vm.names.deleteProperty));
  Object* const t = target;
  if (f.isUndefined()) return t->deleteProperty(vm, key);
  TRY(const Value result, call(vm, f, handler, {t, key.toValue(vm)}));
  if (!toBoolean(result)) return false;
  PropertyDescriptor own;
  TRY(const bool found, t->getOwnProperty(vm, key, own));
  if (!found) return true;
  if (!own.configurable) return vm.throwTypeError(quoted(key) + " cannot be deleted from the target");
  TRY(const bool extensible, t->isExtensible(vm));
  return extensible || vm.throwTypeError(quoted(key) + " is still in the target");
}

void Proxy::ownKeys(VM& vm, ValueList& out) {
  const auto run = [&]() -> bool {
    TRY(const Value f, trap(vm, vm.names.ownKeys));
    Object* const t = target;
    if (f.isUndefined()) {
      t->ownKeys(vm, out);
      return true;
    }
    TRY(const Value result, call(vm, f, handler, {t}));
    if (!result.isObject()) return vm.throwTypeError("the list of keys is not an object");
    const size_t start = out.size();
    std::unordered_set<uint64_t> names;
    TRY(const double n, lengthOf(vm, result.asObject()));
    for (double i = 0; i < n; ++i) {
      TRY(const Value k, result.asObject()->get(vm, keyFromNumber(vm, i)));
      if (!k.isString() && !k.isSymbol()) return vm.throwTypeError(describe(k) + " is not a key");
      const PropertyKey key = toPropertyKey(vm, k);
      if (!names.insert(key.bits()).second) return vm.throwTypeError(quoted(key) + " is there twice");
      // As the string that is alive for as long as the set is needed.
      out.push(key.isIndex() ? k : key.toValue(vm));
    }
    TRY(const bool extensible, t->isExtensible(vm));
    ValueList own(vm);
    TRY_VOID((t->ownKeys(vm, own), 0));
    size_t seen = 0;
    for (const Value k : own) {
      const PropertyKey key = toPropertyKey(vm, k);
      if (names.contains(key.bits())) {
        ++seen;
        continue;
      }
      PropertyDescriptor d;
      TRY(const bool found, t->getOwnProperty(vm, key, d));
      if (!extensible || (found && !d.configurable)) return vm.throwTypeError(quoted(key) + " is missing");
    }
    if (!extensible && seen != out.size() - start) return vm.throwTypeError("there are keys that the target does not have");
    return true;
  };
  run();
}

Object* Proxy::getPrototype(VM& vm) {
  TRY(const Value f, trap(vm, vm.names.getPrototypeOf));
  Object* const t = target;
  if (f.isUndefined()) return t->getPrototype(vm);
  TRY(const Value result, call(vm, f, handler, {t}));
  if (!result.isObject() && !result.isNull()) return vm.throwTypeError("a prototype has to be an object or null");
  Object* p = result.isNull() ? nullptr : result.asObject();
  TRY(const bool extensible, t->isExtensible(vm));
  if (extensible) return p;
  TRY(const Object* own, t->getPrototype(vm));
  return own == p ? p : vm.throwTypeError("the target has another prototype");
}

bool Proxy::setPrototype(VM& vm, Object* p) {
  TRY(const Value f, trap(vm, vm.names.setPrototypeOf));
  Object* const t = target;
  if (f.isUndefined()) return t->setPrototype(vm, p);
  TRY(const Value result, call(vm, f, handler, {t, orNull(p)}));
  if (!toBoolean(result)) return false;
  TRY(const bool extensible, t->isExtensible(vm));
  if (extensible) return true;
  TRY(const Object* own, t->getPrototype(vm));
  return own == p || vm.throwTypeError("the target has another prototype");
}

bool Proxy::isExtensible(VM& vm) {
  TRY(const Value f, trap(vm, vm.names.isExtensible));
  Object* const t = target;
  if (f.isUndefined()) return t->isExtensible(vm);
  TRY(const Value result, call(vm, f, handler, {t}));
  TRY(const bool own, t->isExtensible(vm));
  return toBoolean(result) == own ? own : vm.throwTypeError("the target does not agree on being extensible");
}

bool Proxy::preventExtensions(VM& vm) {
  TRY(const Value f, trap(vm, vm.names.preventExtensions));
  Object* const t = target;
  if (f.isUndefined()) return t->preventExtensions(vm);
  TRY(const Value result, call(vm, f, handler, {t}));
  if (!toBoolean(result)) return false;
  TRY(const bool own, t->isExtensible(vm));
  return !own || vm.throwTypeError("the target is still extensible");
}

Value Proxy::invoke(VM& vm, Args& args) {
  const bool isConstruct = args.isConstruct();
  TRY(const Value f, trap(vm, isConstruct ? vm.names.construct : vm.names.apply));
  Object* const t = target;
  if (f.isUndefined()) {
    args.callee = t;
    return t->invoke(vm, args);
  }
  Array* list = vm.arrayFrom(args.values, args.count);
  if (!isConstruct) return call(vm, f, handler, {t, args.thisValue, list});
  TRY(const Value result, call(vm, f, handler, {t, list, args.newTarget}));
  return result.isObject() ? result : vm.throwTypeError("what was constructed is not an object");
}

namespace {

Proxy* makeProxy(VM& vm, Args& args) {
  if (!args[0].isObject() || !args[1].isObject()) return vm.throwTypeError("a proxy needs two objects");
  return vm.heap().make<Proxy>(vm.rootShape(nullptr), args[0].asObject(), args[1].asObject());
}

Object* reflected(VM& vm, const Args& args) {
  if (!args[0].isObject()) return vm.throwTypeError(describe(args[0]) + " is not an object");
  return args[0].asObject();
}

}  // namespace

void setupProxy(VM& v) {
  NativeFunction* c = makeNative(v, [](VM& vm, Args& args) -> Value {
    if (!args.isConstruct()) return vm.throwTypeError("Proxy needs 'new'");
    TRY(Proxy* p, makeProxy(vm, args));
    return p;
  }, v.key("Proxy"), 2, true);
  v.realm()->global->setDirect(v, v.key("Proxy"), c, kHidden);
  defineFunctions(v, c, {{"revocable", [](VM& vm, Args& args) -> Value {
    TRY(Proxy* p, makeProxy(vm, args));
    Object* o = vm.object();
    o->setDirect(vm, vm.names.proxy, p);
    o->setDirect(vm, vm.names.revoke, makeClosure(vm, [](VM&, Args& inner) -> Value {
      auto* f = static_cast<NativeFunction*>(inner.callee);
      if (!f->data[0].isObject()) return {};
      auto* revoked = static_cast<Proxy*>(f->data[0].asObject());
      revoked->target = revoked->handler = nullptr;
      f->data[0] = Value();
      return {};
    }, 0, {p}));
    return o;
  }, 2}});

  Object* r = v.object();
  v.realm()->global->setDirect(v, v.key("Reflect"), r, kHidden);
  defineTag(v, r, "Reflect");
  defineFunctions(v, r, {
      {"apply", [](VM& vm, Args& args) -> Value {
         if (!isCallable(args[0])) return vm.throwTypeError(describe(args[0]) + " is not a function");
         ValueList list(vm);
         TRY_VOID(listFromArrayLike(vm, args[2], list));
         return call(vm, args[0], args[1], list.data(), list.size());
       }, 3},
      {"construct", [](VM& vm, Args& args) -> Value {
         if (!isConstructor(args[0])) return vm.throwTypeError(describe(args[0]) + " is not a constructor");
         const Value newTarget = args.count > 2 ? args[2] : args[0];
         if (!isConstructor(newTarget)) return vm.throwTypeError(describe(newTarget) + " is not a constructor");
         ValueList list(vm);
         TRY_VOID(listFromArrayLike(vm, args[1], list));
         return construct(vm, args[0], list.data(), list.size(), newTarget);
       }, 2},
      {"defineProperty", [](VM& vm, Args& args) -> Value {
         TRY(Object* o, reflected(vm, args));
         TRY(const PropertyKey key, toPropertyKey(vm, args[1]));
         PropertyDescriptor d;
         TRY_VOID(toDescriptor(vm, args[2], d));
         return o->defineOwnProperty(vm, key, d);
       }, 3},
      {"deleteProperty", [](VM& vm, Args& args) -> Value {
         TRY(Object* o, reflected(vm, args));
         TRY(const PropertyKey key, toPropertyKey(vm, args[1]));
         return o->deleteProperty(vm, key);
       }, 2},
      {"get", [](VM& vm, Args& args) -> Value {
         TRY(Object* o, reflected(vm, args));
         TRY(const PropertyKey key, toPropertyKey(vm, args[1]));
         return o->get(vm, key, args.count > 2 ? args[2] : args[0]);
       }, 2},
      {"getOwnPropertyDescriptor", [](VM& vm, Args& args) -> Value {
         TRY(Object* o, reflected(vm, args));
         TRY(const PropertyKey key, toPropertyKey(vm, args[1]));
         PropertyDescriptor d;
         TRY(const bool found, o->getOwnProperty(vm, key, d));
         return found ? Value(fromDescriptor(vm, d)) : Value();
       }, 2},
      {"getPrototypeOf", [](VM& vm, Args& args) -> Value {
         TRY(Object* o, reflected(vm, args));
         TRY(const Object* p, o->getPrototype(vm));
         return orNull(p);
       }, 1},
      {"has", [](VM& vm, Args& args) -> Value {
         TRY(Object* o, reflected(vm, args));
         TRY(const PropertyKey key, toPropertyKey(vm, args[1]));
         return o->hasProperty(vm, key);
       }, 2},
      {"isExtensible", [](VM& vm, Args& args) -> Value {
         TRY(Object* o, reflected(vm, args));
         return o->isExtensible(vm);
       }, 1},
      {"ownKeys", [](VM& vm, Args& args) -> Value {
         TRY(Object* o, reflected(vm, args));
         ValueList keys(vm);
         TRY_VOID((o->ownKeys(vm, keys), 0));
         return vm.arrayFrom(keys);
       }, 1},
      {"preventExtensions", [](VM& vm, Args& args) -> Value {
         TRY(Object* o, reflected(vm, args));
         return o->preventExtensions(vm);
       }, 1},
      {"set", [](VM& vm, Args& args) -> Value {
         TRY(Object* o, reflected(vm, args));
         TRY(const PropertyKey key, toPropertyKey(vm, args[1]));
         return o->set(vm, key, args[2], args.count > 3 ? args[3] : args[0]);
       }, 3},
      {"setPrototypeOf", [](VM& vm, Args& args) -> Value {
         TRY(Object* o, reflected(vm, args));
         if (!args[1].isObject() && !args[1].isNull()) return vm.throwTypeError("a prototype has to be an object or null");
         return o->setPrototype(vm, args[1].isNull() ? nullptr : args[1].asObject());
       }, 2},
  });
}

}  // namespace twb::js
