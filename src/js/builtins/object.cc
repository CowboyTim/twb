#include "js/builtins/builtins.h"

namespace twb::js {

bool groupBy(VM& vm, Value items, Value callback, bool byProperty, Groups& out) {
  if (items.isNullish()) return vm.throwTypeError("there is nothing to group");
  if (!isCallable(callback)) return vm.throwTypeError(describe(callback) + " is not a function");
  HashTable positions;
  double k = 0;
  return iterate(vm, items, [&](Value v) -> bool {
    TRY(Value key, call(vm, callback, Value(), {v, Value::number(k++)}));
    if (byProperty) {
      TRY(const PropertyKey p, toPropertyKey(vm, key));
      key = p.toValue(vm);
    } else if (key.isDouble() && key.asDouble() == 0) {
      key = 0;
    }
    uint32_t at = positions.find(key);
    if (at == HashTable::kNotFound) {
      positions.set(key, Value());
      at = static_cast<uint32_t>(out.keys.size());
      out.keys.push(key);
      out.arrays.push(vm.array());
    }
    static_cast<Array*>(out.arrays[at].asObject())->push(v);
    return true;
  });
}

namespace {

enum class Listing : uint8_t { Keys, Values, Entries };

Value list(VM& vm, Value v, Listing kind) {
  TRY(Object* o, toObject(vm, v));
  ValueList keys(vm);
  TRY_VOID((o->ownKeys(vm, keys), 0));
  Array* out = vm.array();
  for (const Value k : keys) {
    if (!k.isString()) continue;
    const PropertyKey key = vm.key(k.asString());
    PropertyDescriptor d;
    TRY(const bool found, o->getOwnProperty(vm, key, d));
    if (!found || !d.enumerable) continue;
    if (kind == Listing::Keys) {
      out->push(k);
      continue;
    }
    TRY(const Value value, o->get(vm, key));
    out->push(kind == Listing::Values ? value : Value(vm.arrayFrom({k, value})));
  }
  return out;
}

Value ownNames(VM& vm, Value v, bool symbols) {
  TRY(Object* o, toObject(vm, v));
  ValueList keys(vm);
  TRY_VOID((o->ownKeys(vm, keys), 0));
  Array* out = vm.array();
  for (const Value k : keys) {
    if (k.isSymbol() == symbols) out->push(k);
  }
  return out;
}

Value defineAll(VM& vm, Object* o, Value properties) {
  TRY(Object* from, toObject(vm, properties));
  ValueList keys(vm);
  TRY_VOID((from->ownKeys(vm, keys), 0));
  // All are read before the first is defined. The values stay alive here.
  std::vector<std::pair<PropertyKey, PropertyDescriptor>> all;
  ValueList alive(vm);
  for (const Value k : keys) {
    const PropertyKey key = toPropertyKey(vm, k);
    PropertyDescriptor d;
    TRY(const bool found, from->getOwnProperty(vm, key, d));
    if (!found || !d.enumerable) continue;
    TRY(const Value v, from->get(vm, key));
    PropertyDescriptor change;
    TRY_VOID(toDescriptor(vm, v, change));
    for (const Value part : {change.value, change.getter, change.setter}) alive.push(part);
    all.emplace_back(key, change);
  }
  for (const auto& [key, d] : all) {
    TRY_VOID(o->defineOrThrow(vm, key, d));
  }
  return o;
}

Value defineAccessor(VM& vm, Args& args, bool isGetter) {
  TRY(Object* o, toObject(vm, args.thisValue));
  if (!isCallable(args[1])) return vm.throwTypeError(describe(args[1]) + " is not a function");
  PropertyDescriptor d;
  (isGetter ? d.getter : d.setter) = args[1];
  (isGetter ? d.hasGet : d.hasSet) = true;
  d.hasEnumerable = d.hasConfigurable = d.enumerable = d.configurable = true;
  TRY(const PropertyKey key, toPropertyKey(vm, args[0]));
  TRY_VOID(o->defineOrThrow(vm, key, d));
  return {};
}

Value lookupAccessor(VM& vm, Args& args, bool isGetter) {
  TRY(Object* o, toObject(vm, args.thisValue));
  TRY(const PropertyKey key, toPropertyKey(vm, args[0]));
  while (o) {
    PropertyDescriptor d;
    TRY(const bool found, o->getOwnProperty(vm, key, d));
    if (found) return isGetter ? d.getter : d.setter;
    TRY(o, o->getPrototype(vm));
  }
  return {};
}

Value objectToString(VM& vm, Args& args) {
  if (args.thisValue.isUndefined()) return vm.key("[object Undefined]").string();
  if (args.thisValue.isNull()) return vm.key("[object Null]").string();
  Object* o = toObject(vm, args.thisValue);
  TRY(const bool array, isArray(vm, o));
  const char* name = "Object";
  if (array) {
    name = "Array";
  } else if (o->isCallable()) {
    name = "Function";
  } else {
    switch (o->objectClass()) {
      case ObjectClass::Arguments: name = "Arguments"; break;
      case ObjectClass::Error: name = "Error"; break;
      case ObjectClass::Boolean: name = "Boolean"; break;
      case ObjectClass::Number: name = "Number"; break;
      case ObjectClass::String: name = "String"; break;
      case ObjectClass::Date: name = "Date"; break;
      case ObjectClass::RegExp: name = "RegExp"; break;
      default: break;
    }
  }
  TRY(const Value tag, o->get(vm, vm.symbols.toStringTag));
  StringBuilder b;
  b.add(Chars("[object "));
  if (tag.isString()) {
    b.add(tag.asString());
  } else {
    b.add(Chars(name));
  }
  b.add(u']');
  return b.finish(vm);
}

}  // namespace

void setupObject(VM& v) {
  Object* p = v.intrinsic(Intrinsic::ObjectPrototype);
  NativeFunction* c = defineConstructor(
      v, "Object",
      [](VM& vm, Args& args) -> Value {
        if (args.isConstruct() && args.newTarget != Value(args.callee)) {
          TRY(Shape* shape, shapeForNew(vm, args, Intrinsic::ObjectPrototype));
          return vm.heap().make<Object>(shape);
        }
        if (args[0].isNullish()) return vm.object();
        return toObject(vm, args[0]);
      },
      1, Intrinsic::ObjectPrototype);
  v.realm()->set(Intrinsic::Object, c);
  defineFunctions(v, c, {
      {"assign", [](VM& vm, Args& args) -> Value {
         TRY(Object* to, toObject(vm, args[0]));
         for (uint32_t i = 1; i < args.count; ++i) {
           if (args[i].isNullish()) continue;
           Object* from = toObject(vm, args[i]);
           ValueList keys(vm);
           TRY_VOID((from->ownKeys(vm, keys), 0));
           for (const Value k : keys) {
             const PropertyKey key = toPropertyKey(vm, k);
             PropertyDescriptor d;
             TRY(const bool found, from->getOwnProperty(vm, key, d));
             if (!found || !d.enumerable) continue;
             TRY(const Value value, from->get(vm, key));
             TRY_VOID(to->put(vm, key, value));
           }
         }
         return to;
       }, 2},
      {"create", [](VM& vm, Args& args) -> Value {
         if (!args[0].isObject() && !args[0].isNull()) return vm.throwTypeError("a prototype has to be an object or null");
         Object* o = vm.objectWith(args[0].isNull() ? nullptr : args[0].asObject());
         return args[1].isUndefined() ? Value(o) : defineAll(vm, o, args[1]);
       }, 2},
      {"defineProperties", [](VM& vm, Args& args) -> Value {
         if (!args[0].isObject()) return vm.throwTypeError(describe(args[0]) + " is not an object");
         return defineAll(vm, args[0].asObject(), args[1]);
       }, 2},
      {"defineProperty", [](VM& vm, Args& args) -> Value {
         if (!args[0].isObject()) return vm.throwTypeError(describe(args[0]) + " is not an object");
         TRY(const PropertyKey key, toPropertyKey(vm, args[1]));
         PropertyDescriptor d;
         TRY_VOID(toDescriptor(vm, args[2], d));
         TRY_VOID(args[0].asObject()->defineOrThrow(vm, key, d));
         return args[0];
       }, 3},
      {"entries", [](VM& vm, Args& args) -> Value { return list(vm, args[0], Listing::Entries); }, 1},
      {"freeze", [](VM& vm, Args& args) -> Value {
         if (!args[0].isObject()) return args[0];
         TRY(const bool ok, setIntegrity(vm, args[0].asObject(), true));
         return ok ? args[0] : vm.throwTypeError("the object cannot be frozen");
       }, 1},
      {"fromEntries", [](VM& vm, Args& args) -> Value {
         if (args[0].isNullish()) return vm.throwTypeError(describe(args[0]) + " is not iterable");
         Object* o = vm.object();
         iterate(vm, args[0], [&](Value entry) -> bool {
           if (!entry.isObject()) return vm.throwTypeError("an entry is not an object");
           TRY(const Value k, entry.asObject()->get(vm, PropertyKey(0u)));
           TRY(const Value value, entry.asObject()->get(vm, PropertyKey(1)));
           TRY(const PropertyKey key, toPropertyKey(vm, k));
           return o->createDataOrThrow(vm, key, value);
         });
         return o;
       }, 1},
      {"getOwnPropertyDescriptor", [](VM& vm, Args& args) -> Value {
         TRY(Object* o, toObject(vm, args[0]));
         TRY(const PropertyKey key, toPropertyKey(vm, args[1]));
         PropertyDescriptor d;
         TRY(const bool found, o->getOwnProperty(vm, key, d));
         return found ? Value(fromDescriptor(vm, d)) : Value();
       }, 2},
      {"getOwnPropertyDescriptors", [](VM& vm, Args& args) -> Value {
         TRY(Object* o, toObject(vm, args[0]));
         ValueList keys(vm);
         TRY_VOID((o->ownKeys(vm, keys), 0));
         Object* out = vm.object();
         for (const Value k : keys) {
           const PropertyKey key = toPropertyKey(vm, k);
           PropertyDescriptor d;
           TRY(const bool found, o->getOwnProperty(vm, key, d));
           if (found) out->createData(vm, key, fromDescriptor(vm, d));
         }
         return out;
       }, 1},
      {"getOwnPropertyNames", [](VM& vm, Args& args) -> Value { return ownNames(vm, args[0], false); }, 1},
      {"getOwnPropertySymbols", [](VM& vm, Args& args) -> Value { return ownNames(vm, args[0], true); }, 1},
      {"getPrototypeOf", [](VM& vm, Args& args) -> Value {
         TRY(Object* o, toObject(vm, args[0]));
         TRY(Object* prototype, o->getPrototype(vm));
         return prototype ? Value(prototype) : Value::null();
       }, 1},
      {"groupBy", [](VM& vm, Args& args) -> Value {
         Groups groups(vm);
         TRY_VOID(groupBy(vm, args[0], args[1], true, groups));
         Object* out = vm.objectWith(nullptr);
         for (size_t i = 0; i < groups.keys.size(); ++i) out->createData(vm, toPropertyKey(vm, groups.keys[i]), groups.arrays[i]);
         return out;
       }, 2},
      {"hasOwn", [](VM& vm, Args& args) -> Value {
         TRY(Object* o, toObject(vm, args[0]));
         TRY(const PropertyKey key, toPropertyKey(vm, args[1]));
         return o->hasOwn(vm, key);
       }, 2},
      {"is", [](VM&, Args& args) -> Value { return sameValue(args[0], args[1]); }, 2},
      {"isExtensible", [](VM& vm, Args& args) -> Value { return args[0].isObject() && args[0].asObject()->isExtensible(vm); }, 1},
      {"isFrozen", [](VM& vm, Args& args) -> Value { return !args[0].isObject() || testIntegrity(vm, args[0].asObject(), true); }, 1},
      {"isSealed", [](VM& vm, Args& args) -> Value { return !args[0].isObject() || testIntegrity(vm, args[0].asObject(), false); }, 1},
      {"keys", [](VM& vm, Args& args) -> Value { return list(vm, args[0], Listing::Keys); }, 1},
      {"preventExtensions", [](VM& vm, Args& args) -> Value {
         if (!args[0].isObject()) return args[0];
         TRY(const bool ok, args[0].asObject()->preventExtensions(vm));
         return ok ? args[0] : vm.throwTypeError("the object has to stay extensible");
       }, 1},
      {"seal", [](VM& vm, Args& args) -> Value {
         if (!args[0].isObject()) return args[0];
         TRY(const bool ok, setIntegrity(vm, args[0].asObject(), false));
         return ok ? args[0] : vm.throwTypeError("the object cannot be sealed");
       }, 1},
      {"setPrototypeOf", [](VM& vm, Args& args) -> Value {
         if (args[0].isNullish()) return vm.throwTypeError(describe(args[0]) + " has no prototype");
         if (!args[1].isObject() && !args[1].isNull()) return vm.throwTypeError("a prototype has to be an object or null");
         if (!args[0].isObject()) return args[0];
         TRY(const bool ok, args[0].asObject()->setPrototype(vm, args[1].isNull() ? nullptr : args[1].asObject()));
         return ok ? args[0] : vm.throwTypeError("the prototype cannot be changed");
       }, 2},
      {"values", [](VM& vm, Args& args) -> Value { return list(vm, args[0], Listing::Values); }, 1},
  });

  defineFunctions(v, p, {
      {"__defineGetter__", [](VM& vm, Args& args) -> Value { return defineAccessor(vm, args, true); }, 2},
      {"__defineSetter__", [](VM& vm, Args& args) -> Value { return defineAccessor(vm, args, false); }, 2},
      {"hasOwnProperty", [](VM& vm, Args& args) -> Value {
         TRY(const PropertyKey key, toPropertyKey(vm, args[0]));
         TRY(Object* o, toObject(vm, args.thisValue));
         return o->hasOwn(vm, key);
       }, 1},
      {"__lookupGetter__", [](VM& vm, Args& args) -> Value { return lookupAccessor(vm, args, true); }, 1},
      {"__lookupSetter__", [](VM& vm, Args& args) -> Value { return lookupAccessor(vm, args, false); }, 1},
      {"isPrototypeOf", [](VM& vm, Args& args) -> Value {
         if (!args[0].isObject()) return false;
         TRY(const Object* o, toObject(vm, args.thisValue));
         for (Object* at = args[0].asObject();;) {
           TRY(at, at->getPrototype(vm));
           if (!at) return false;
           if (at == o) return true;
         }
       }, 1},
      {"propertyIsEnumerable", [](VM& vm, Args& args) -> Value {
         TRY(const PropertyKey key, toPropertyKey(vm, args[0]));
         TRY(Object* o, toObject(vm, args.thisValue));
         PropertyDescriptor d;
         TRY(const bool found, o->getOwnProperty(vm, key, d));
         return found && d.enumerable;
       }, 1},
      {"toLocaleString", [](VM& vm, Args& args) -> Value { return callMethod(vm, args.thisValue, vm.names.toString, {}); }, 0},
      {"toString", objectToString, 0},
      {"valueOf", [](VM& vm, Args& args) -> Value { return toObject(vm, args.thisValue); }, 0},
  });
  v.realm()->set(Intrinsic::ObjectToString, p->get(v, v.names.toString).asObject());
  Object* getter = makeNative(v, [](VM& vm, Args& args) -> Value {
    TRY(Object* o, toObject(vm, args.thisValue));
    TRY(Object* prototype, o->getPrototype(vm));
    return prototype ? Value(prototype) : Value::null();
  }, v.names.__proto__, 0, false, nullptr, "get");
  Object* setter = makeNative(v, [](VM& vm, Args& args) -> Value {
    if (args.thisValue.isNullish()) return vm.throwTypeError(describe(args.thisValue) + " has no prototype");
    if ((!args[0].isObject() && !args[0].isNull()) || !args.thisValue.isObject()) return {};
    TRY(const bool ok, args.thisValue.asObject()->setPrototype(vm, args[0].isNull() ? nullptr : args[0].asObject()));
    return ok ? Value() : vm.throwTypeError("the prototype cannot be changed");
  }, v.names.__proto__, 1, false, nullptr, "set");
  p->setDirect(v, v.names.__proto__, Value::cell(v.heap().make<Accessor>(getter, setter)), kConfigurable | kAccessor);
}

}  // namespace twb::js
