#include "js/operations.h"

#include <algorithm>
#include <cmath>

#include "js/bigint.h"
#include "js/builtins/builtins.h"
#include "js/function.h"
#include "js/numbers.h"

namespace twb::js {

// ---- Conversions ----

Value toPrimitive(VM& vm, Value v, Hint hint) {
  if (!v.isObject()) return v;
  Object* o = v.asObject();
  TRY(const Value exotic, getMethod(vm, v, vm.symbols.toPrimitive));
  if (!exotic.isUndefined()) {
    String* name = (hint == Hint::Default ? vm.key("default") : hint == Hint::Number ? vm.key("number") : vm.key("string")).string();
    TRY(const Value result, call(vm, exotic, v, {name}));
    if (result.isObject()) return vm.throwTypeError("cannot convert object to a primitive value");
    return result;
  }
  for (int i = 0; i < 2; ++i) {
    TRY(const Value f, o->get(vm, (hint == Hint::String) == (i == 0) ? vm.names.toString : vm.names.valueOf));
    if (!isCallable(f)) continue;
    TRY(const Value result, call(vm, f, v, {}));
    if (!result.isObject()) return result;
  }
  return vm.throwTypeError("cannot convert object to a primitive value");
}

bool toBoolean(Value v) {
  if (v.isBool()) return v.asBool();
  if (v.isInt()) return v.asInt() != 0;
  if (v.isNumber()) return v.asDouble() == v.asDouble() && v.asDouble() != 0;
  if (v.isString()) return !v.asString()->empty();
  if (v.isBigInt()) return !v.asBigInt()->isZero();
  if (v.isObject()) return !v.asObject()->isHtmlDda();
  return v.isSymbol();
}

double toNumber(VM& vm, Value v) {
  for (;;) {
    if (v.isInt()) return v.asInt();
    if (v.isNumber()) return v.asDouble();
    if (v.isUndefined() || v.isEmpty()) return std::numeric_limits<double>::quiet_NaN();
    if (v.isNull()) return 0;
    if (v.isBool()) return v.asBool() ? 1 : 0;
    if (v.isString()) return stringToNumber(v.asString()->chars());
    if (v.isSymbol()) return vm.throwTypeError("cannot convert a Symbol value to a number");
    if (v.isBigInt()) return vm.throwTypeError("cannot convert a BigInt value to a number");
    TRY(v, toPrimitive(vm, v, Hint::Number));
  }
}

Value toNumeric(VM& vm, Value v) {
  if (v.isNumber()) return v;
  TRY(v, toPrimitive(vm, v, Hint::Number));
  if (v.isBigInt()) return v;
  return Value::number(toNumber(vm, v));
}

double toIntegerOrInfinity(VM& vm, Value v) {
  if (v.isInt()) return v.asInt();
  TRY(const double d, toNumber(vm, v));
  return d != d ? 0 : std::trunc(d) + 0.0;
}

int32_t toInt32(double d) {
  if (d >= -2147483648.0 && d <= 2147483647.0) return static_cast<int32_t>(d);
  const uint64_t bits = std::bit_cast<uint64_t>(d);
  const int exponent = static_cast<int>(bits >> 52 & 0x7FF) - 1075;
  if (exponent >= 32 || exponent == 0x7FF - 1075 || exponent <= -53) return 0;
  const uint64_t m = (bits & 0xFFFFFFFFFFFFFull) | 0x10000000000000ull;
  const auto u = static_cast<uint32_t>(exponent >= 0 ? m << exponent : m >> -exponent);
  return static_cast<int32_t>(d < 0 ? 0 - u : u);
}

int32_t toInt32(VM& vm, Value v) {
  if (v.isInt()) return v.asInt();
  return toInt32(toNumber(vm, v));
}

double toLength(VM& vm, Value v) {
  TRY(const double d, toIntegerOrInfinity(vm, v));
  return std::clamp(d, 0.0, 9007199254740991.0);
}

double toIndex(VM& vm, Value v) {
  TRY(const double d, toIntegerOrInfinity(vm, v));
  if (d < 0 || d > 9007199254740991.0) return vm.throwRangeError("invalid index");
  return d;
}

String* toString(VM& vm, Value v) {
  if (v.isString()) return v.asString();
  if (v.isInt()) {
    if (v.asInt() >= 0 && v.asInt() < 10) return vm.character(static_cast<char16_t>('0' + v.asInt()));
    return vm.string(std::to_string(v.asInt()));
  }
  if (v.isNumber()) return vm.string(numberToString(v.asDouble()));
  if (v.isUndefined() || v.isEmpty()) return vm.names.undefined.string();
  if (v.isNull()) return vm.names.null_.string();
  if (v.isBool()) return (v.asBool() ? vm.names.true_ : vm.names.false_).string();
  if (v.isBigInt()) return vm.string(v.asBigInt()->toString());
  if (v.isSymbol()) return vm.throwTypeError("cannot convert a Symbol value to a string");
  TRY(v, toPrimitive(vm, v, Hint::String));
  return toString(vm, v);
}

PropertyKey keyFromNumber(VM& vm, double index) {
  if (index >= 0 && index <= PropertyKey::kMaxIndex && index == std::floor(index)) {
    return PropertyKey(static_cast<uint32_t>(index));
  }
  return vm.key(vm.string(numberToString(index)));
}

PropertyKey toPropertyKey(VM& vm, Value v) {
  if (v.isInt() && v.asInt() >= 0) return PropertyKey(static_cast<uint32_t>(v.asInt()));
  if (v.isString()) return vm.key(v.asString());
  if (v.isSymbol()) return v.asSymbol();
  if (v.isNumber()) return keyFromNumber(vm, v.asNumber());
  TRY(v, toPrimitive(vm, v, Hint::String));
  if (v.isSymbol()) return v.asSymbol();
  return vm.key(toString(vm, v));
}

Object* toObject(VM& vm, Value v) {
  if (v.isObject()) return v.asObject();
  const auto wrap = [&](Intrinsic prototype, ObjectClass c) -> Object* {
    return vm.heap().make<PrimitiveObject>(vm.rootShape(vm.intrinsic(prototype)), c, v);
  };
  if (v.isString()) return wrap(Intrinsic::StringPrototype, ObjectClass::String);
  if (v.isNumber()) return wrap(Intrinsic::NumberPrototype, ObjectClass::Number);
  if (v.isBool()) return wrap(Intrinsic::BooleanPrototype, ObjectClass::Boolean);
  if (v.isSymbol()) return wrap(Intrinsic::SymbolPrototype, ObjectClass::Symbol);
  if (v.isBigInt()) return wrap(Intrinsic::BigIntPrototype, ObjectClass::BigInt);
  return vm.throwTypeError("cannot convert " + describe(v) + " to an object");
}

String* typeOf(VM& vm, Value v) {
  const char* name = "object";
  if (v.isNumber()) name = "number";
  if (v.isString()) name = "string";
  if (v.isUndefined()) name = "undefined";
  if (v.isBool()) name = "boolean";
  if (v.isSymbol()) name = "symbol";
  if (v.isBigInt()) name = "bigint";
  if (v.isObject() && v.asObject()->isCallable()) name = "function";
  if (v.isObject() && v.asObject()->isHtmlDda()) name = "undefined";
  return vm.key(name).string();
}

std::string describe(Value v) {
  if (v.isUndefined()) return "undefined";
  if (v.isNull()) return "null";
  if (v.isBool()) return v.asBool() ? "true" : "false";
  if (v.isNumber()) return numberToString(v.asNumber());
  if (v.isBigInt()) return "a BigInt";
  if (v.isSymbol()) return PropertyKey(v.asSymbol()).toUtf8();
  if (v.isString()) {
    const Chars c = v.asString()->chars();
    return "\"" + c.sub(0, 40).toUtf8() + (c.size > 40 ? "...\"" : "\"");
  }
  if (v.isObject()) return v.asObject()->isCallable() ? "a function" : "an object";
  return "an unknown value";
}

double toRelativeIndex(VM& vm, Value v, double length, double ifUndefined) {
  if (v.isUndefined()) return ifUndefined;
  TRY(const double d, toIntegerOrInfinity(vm, v));
  return d < 0 ? std::max(length + d, 0.0) : std::min(d, length);
}

// ---- Comparisons ----

bool strictEquals(Value a, Value b) {
  if (a.isNumber() && b.isNumber()) return a.asNumber() == b.asNumber();
  if (a == b) return true;
  if (a.isObject() && b.isObject()) {
    const Object *o = a.asObject(), *p = b.asObject();
    return o->isWindow() && p->isWindow() && o->identity() == p->identity();
  }
  if (a.isString() && b.isString()) {
    const String *s = a.asString(), *t = b.asString();
    if (s->length() != t->length() || (s->isInterned() && t->isInterned())) return false;
    return s->chars() == t->chars();
  }
  return a.isBigInt() && b.isBigInt() && BigInt::equals(a.asBigInt(), b.asBigInt());
}

bool sameValueZero(Value a, Value b) {
  if (a.isNumber() && b.isNumber()) {
    const double x = a.asNumber(), y = b.asNumber();
    return x == y || (x != x && y != y);
  }
  return strictEquals(a, b);
}

bool sameValue(Value a, Value b) {
  if (!sameValueZero(a, b)) return false;
  return !a.isNumber() || std::signbit(a.asNumber()) == std::signbit(b.asNumber()) || a.asNumber() != a.asNumber();
}

bool looseEquals(VM& vm, Value a, Value b) {
  for (;;) {
    if (a.isNumber() && b.isNumber()) return a.asNumber() == b.asNumber();
    const bool emptyA = a.isNullish() || (a.isObject() && a.asObject()->isHtmlDda());
    const bool emptyB = b.isNullish() || (b.isObject() && b.asObject()->isHtmlDda());
    if (emptyA || emptyB) return emptyA && emptyB;
    if ((a.isObject() && b.isObject()) || (a.isString() && b.isString()) || (a.isBigInt() && b.isBigInt()) ||
        (a.isSymbol() && b.isSymbol()) || (a.isBool() && b.isBool())) {
      return strictEquals(a, b);
    }
    if (a.isBool()) {
      a = Value(int32_t{a.asBool()});
    } else if (b.isBool()) {
      b = Value(int32_t{b.asBool()});
    } else if (a.isObject()) {
      TRY(a, toPrimitive(vm, a));
    } else if (b.isObject()) {
      TRY(b, toPrimitive(vm, b));
    } else if (a.isSymbol() || b.isSymbol()) {
      return false;
    } else if (a.isBigInt() || b.isBigInt()) {
      if (b.isBigInt()) std::swap(a, b);
      if (b.isNumber()) return BigInt::compare(a.asBigInt(), b.asNumber()) == Order::Equal;
      const BigInt* other = BigInt::fromString(vm, b.asString()->chars());
      return other && BigInt::equals(a.asBigInt(), other);
    } else {
      return toNumber(vm, a) == toNumber(vm, b);
    }
  }
}

Order compare(VM& vm, Value a, Value b, bool leftFirst) {
  const auto ofInt = [](int c) { return c < 0 ? Order::Less : c > 0 ? Order::Greater : Order::Equal; };
  if (!a.isNumber() || !b.isNumber()) {
    if (leftFirst) {
      TRY(a, toPrimitive(vm, a, Hint::Number));
      TRY(b, toPrimitive(vm, b, Hint::Number));
    } else {
      TRY(b, toPrimitive(vm, b, Hint::Number));
      TRY(a, toPrimitive(vm, a, Hint::Number));
    }
    if (a.isString() && b.isString()) return ofInt(a.asString()->chars().compare(b.asString()->chars()));
    if ((a.isBigInt() && b.isString()) || (a.isString() && b.isBigInt())) {
      const Value text = a.isString() ? a : b;
      const BigInt* n = BigInt::fromString(vm, text.asString()->chars());
      if (!n) return Order::Undefined;
      return ofInt(a.isString() ? BigInt::compare(n, b.asBigInt()) : BigInt::compare(a.asBigInt(), n));
    }
    TRY(a, toNumeric(vm, a));
    TRY(b, toNumeric(vm, b));
    if (a.isBigInt() && b.isBigInt()) return ofInt(BigInt::compare(a.asBigInt(), b.asBigInt()));
    if (a.isBigInt()) return BigInt::compare(a.asBigInt(), b.asNumber());
    if (b.isBigInt()) {
      const Order o = BigInt::compare(b.asBigInt(), a.asNumber());
      return o == Order::Less ? Order::Greater : o == Order::Greater ? Order::Less : o;
    }
  }
  const double x = a.asNumber(), y = b.asNumber();
  return x < y ? Order::Less : x > y ? Order::Greater : x == y ? Order::Equal : Order::Undefined;
}

// ---- Operators ----

double power(double base, double exponent) {
  if (exponent != exponent) return exponent;
  if (std::isinf(exponent) && std::fabs(base) == 1) return std::numeric_limits<double>::quiet_NaN();
  return std::pow(base, exponent);
}

double modulo(double a, double b) { return std::fmod(a, b); }

Value add(VM& vm, Value a, Value b) {
  if (a.isNumber() && b.isNumber()) return Value::number(a.asNumber() + b.asNumber());
  TRY(a, toPrimitive(vm, a));
  TRY(b, toPrimitive(vm, b));
  if (a.isString() || b.isString()) {
    TRY(String* x, toString(vm, a));
    TRY(String* y, toString(vm, b));
    return vm.concat(x, y);
  }
  return binary(vm, BinaryOp::Add, a, b);
}

Value binary(VM& vm, BinaryOp op, Value a, Value b) {
  TRY(a, toNumeric(vm, a));
  TRY(b, toNumeric(vm, b));
  if (a.isBigInt() || b.isBigInt()) {
    if (!a.isBigInt() || !b.isBigInt()) return vm.throwTypeError("cannot mix BigInt and other types");
    const BigInt* result = BigInt::binary(vm, op, a.asBigInt(), b.asBigInt());
    return result ? Value(result) : Value();
  }
  const double x = a.asNumber(), y = b.asNumber();
  switch (op) {
    case BinaryOp::Add: return Value::number(x + y);
    case BinaryOp::Sub: return Value::number(x - y);
    case BinaryOp::Mul: return Value::number(x * y);
    case BinaryOp::Div: return Value::number(x / y);
    case BinaryOp::Mod: return Value::number(modulo(x, y));
    case BinaryOp::Exp: return Value::number(power(x, y));
    case BinaryOp::BitAnd: return toInt32(x) & toInt32(y);
    case BinaryOp::BitOr: return toInt32(x) | toInt32(y);
    case BinaryOp::BitXor: return toInt32(x) ^ toInt32(y);
    case BinaryOp::Shl: return static_cast<int32_t>(toUint32(x) << (toUint32(y) & 31));
    case BinaryOp::Shr: return toInt32(x) >> (toUint32(y) & 31);
    case BinaryOp::UShr: return Value::number(toUint32(x) >> (toUint32(y) & 31));
  }
  return {};
}

// ---- Objects ----

bool isCallable(Value v) { return v.isObject() && v.asObject()->isCallable(); }
bool isConstructor(Value v) { return v.isObject() && v.asObject()->isConstructor(); }

bool isArray(VM& vm, Value v) {
  while (v.isObject()) {
    if (v.asObject()->objectClass() == ObjectClass::Array) return true;
    if (v.asObject()->objectClass() != ObjectClass::Proxy) return false;
    auto* proxy = static_cast<Proxy*>(v.asObject());
    if (!proxy->handler) return vm.throwTypeError("the proxy has been revoked");
    v = proxy->target;
  }
  return false;
}

bool isRegExp(VM& vm, Value v) {
  if (!v.isObject()) return false;
  TRY(const Value match, v.asObject()->get(vm, vm.symbols.match));
  if (!match.isUndefined()) return toBoolean(match);
  return v.asObject()->objectClass() == ObjectClass::RegExp;
}

Value getValue(VM& vm, Value base, PropertyKey key) {
  if (base.isObject()) return base.asObject()->get(vm, key, base);
  Intrinsic prototype;
  if (base.isString()) {
    String* s = base.asString();
    if (key == vm.names.length) return Value::number(s->length());
    if (key.isIndex() && key.index() < s->length()) return vm.character((*s)[key.index()]);
    prototype = Intrinsic::StringPrototype;
  } else if (base.isNumber()) {
    prototype = Intrinsic::NumberPrototype;
  } else if (base.isBool()) {
    prototype = Intrinsic::BooleanPrototype;
  } else if (base.isSymbol()) {
    prototype = Intrinsic::SymbolPrototype;
  } else if (base.isBigInt()) {
    prototype = Intrinsic::BigIntPrototype;
  } else {
    return vm.throwTypeError("cannot read property '" + key.toUtf8() + "' of " + describe(base));
  }
  return vm.intrinsic(prototype)->get(vm, key, base);
}

Value getMethod(VM& vm, Value base, PropertyKey key) {
  TRY(const Value f, getValue(vm, base, key));
  if (f.isNullish()) return {};
  if (!isCallable(f)) return vm.throwTypeError("'" + key.toUtf8() + "' is not a function");
  return f;
}

double lengthOf(VM& vm, Object* o) {
  if (const auto* a = as<Array>(o)) return a->length();
  TRY(const Value v, o->get(vm, vm.names.length));
  return toLength(vm, v);
}

Value call(VM& vm, Value f, Value thisValue, const Value* values, size_t count) {
  if (!isCallable(f)) return vm.throwTypeError(describe(f) + " is not a function");
  if (!vm.checkStack()) return {};
  Args args{thisValue, const_cast<Value*>(values), static_cast<uint32_t>(count), Value(), f.asObject()};
  return f.asObject()->invoke(vm, args);
}

Value call(VM& vm, Value f, Value thisValue, std::initializer_list<Value> args) {
  return call(vm, f, thisValue, args.begin(), args.size());
}

Value construct(VM& vm, Value f, const Value* values, size_t count, Value newTarget) {
  if (!isConstructor(f)) return vm.throwTypeError(describe(f) + " is not a constructor");
  if (!vm.checkStack()) return {};
  Args args{Value(), const_cast<Value*>(values), static_cast<uint32_t>(count), newTarget.isUndefined() ? f : newTarget,
            f.asObject()};
  return f.asObject()->invoke(vm, args);
}

Value construct(VM& vm, Value f, std::initializer_list<Value> args) {
  return construct(vm, f, args.begin(), args.size());
}

Value callMethod(VM& vm, Value base, PropertyKey key, std::initializer_list<Value> args) {
  TRY(const Value f, getValue(vm, base, key));
  if (!isCallable(f)) return vm.throwTypeError("'" + key.toUtf8() + "' is not a function");
  return call(vm, f, base, args);
}

bool ordinaryHasInstance(VM& vm, Value c, Value v) {
  if (!isCallable(c)) return false;
  if (const auto* bound = as<BoundFunction>(c)) return instanceOf(vm, v, bound->target);
  if (!v.isObject()) return false;
  TRY(const Value prototype, c.asObject()->get(vm, vm.names.prototype));
  if (!prototype.isObject()) return vm.throwTypeError("the prototype of the constructor is not an object");
  for (Object* o = v.asObject();;) {
    TRY(o, o->getPrototype(vm));
    if (!o) return false;
    if (o == prototype.asObject()) return true;
    if (o->objectClass() == ObjectClass::Proxy && !vm.checkLimits()) return false;
  }
}

bool instanceOf(VM& vm, Value v, Value target) {
  if (!target.isObject()) return vm.throwTypeError("the right side of 'instanceof' is not an object");
  TRY(const Value method, getMethod(vm, target, vm.symbols.hasInstance));
  if (!method.isUndefined()) return toBoolean(call(vm, method, target, {v}));
  if (!isCallable(target)) return vm.throwTypeError("the right side of 'instanceof' is not callable");
  return ordinaryHasInstance(vm, target, v);
}

Value speciesConstructor(VM& vm, Object* o, Value defaultConstructor) {
  TRY(const Value c, o->get(vm, vm.names.constructor));
  if (c.isUndefined()) return defaultConstructor;
  if (!c.isObject()) return vm.throwTypeError("the constructor is not an object");
  TRY(const Value species, c.asObject()->get(vm, vm.symbols.species));
  if (species.isNullish()) return defaultConstructor;
  if (!isConstructor(species)) return vm.throwTypeError("the species is not a constructor");
  return species;
}

Realm* functionRealm(VM& vm, Object* f) {
  for (;;) {
    if (const auto* s = as<ScriptFunction>(f)) return s->realm;
    if (const auto* n = as<NativeFunction>(f)) return n->realm;
    if (const auto* b = as<BoundFunction>(f)) {
      f = b->target;
    } else if (const auto* p = as<Proxy>(f)) {
      if (!p->handler) return vm.throwTypeError("the proxy has been revoked");
      f = p->target;
    } else {
      return vm.realm();
    }
  }
}

Object* prototypeFromConstructor(VM& vm, Value newTarget, Intrinsic fallback) {
  if (!newTarget.isObject()) return vm.intrinsic(fallback);
  TRY(const Value p, newTarget.asObject()->get(vm, vm.names.prototype));
  if (p.isObject()) return p.asObject();
  TRY(const Realm* realm, functionRealm(vm, newTarget.asObject()));
  return realm->get(fallback);
}

bool listFromArrayLike(VM& vm, Value v, ValueList& out) {
  if (!v.isObject()) return vm.throwTypeError(describe(v) + " is not an array-like object");
  Object* o = v.asObject();
  if (const auto* a = as<Array>(o); a && a->isDense()) {
    bool hasHoles = false;
    for (const Value e : a->elements()) hasHoles |= e.isEmpty();
    if (!hasHoles) {
      out.vector().insert(out.end(), a->elements().begin(), a->elements().end());
      return true;
    }
  }
  TRY(const double n, lengthOf(vm, o));
  if (n > 1 << 24) return vm.throwRangeError("too many elements");
  for (uint32_t i = 0; i < n; ++i) {
    TRY(const Value e, o->get(vm, PropertyKey(i)));
    out.push(e);
  }
  return true;
}

bool copyDataProperties(VM& vm, Object* target, Value source, const ValueList& excluded) {
  if (source.isNullish()) return true;
  TRY(Object* from, toObject(vm, source));
  ValueList keys(vm);
  TRY_VOID((from->ownKeys(vm, keys), 0));
  for (const Value k : keys) {
    const PropertyKey key = toPropertyKey(vm, k);
    if (std::any_of(excluded.begin(), excluded.end(), [&](Value e) { return toPropertyKey(vm, e) == key; })) continue;
    PropertyDescriptor d;
    TRY(const bool found, from->getOwnProperty(vm, key, d));
    if (!found || !d.enumerable) continue;
    TRY(const Value v, from->get(vm, key));
    target->createData(vm, key, v);
  }
  return true;
}

bool setIntegrity(VM& vm, Object* o, bool freeze) {
  TRY(const bool ok, o->preventExtensions(vm));
  if (!ok) return false;
  ValueList keys(vm);
  TRY_VOID((o->ownKeys(vm, keys), 0));
  for (const Value k : keys) {
    const PropertyKey key = toPropertyKey(vm, k);
    PropertyDescriptor change;
    change.hasConfigurable = true;
    if (freeze) {
      PropertyDescriptor current;
      TRY(const bool found, o->getOwnProperty(vm, key, current));
      if (!found) continue;
      change.hasWritable = !current.isAccessor();
    }
    TRY_VOID(o->defineOrThrow(vm, key, change));
  }
  return true;
}

bool testIntegrity(VM& vm, Object* o, bool frozen) {
  TRY(const bool extensible, o->isExtensible(vm));
  if (extensible) return false;
  ValueList keys(vm);
  TRY_VOID((o->ownKeys(vm, keys), 0));
  for (const Value k : keys) {
    PropertyDescriptor d;
    TRY(const bool found, o->getOwnProperty(vm, toPropertyKey(vm, k), d));
    if (found && (d.configurable || (frozen && d.isData() && d.writable))) return false;
  }
  return true;
}

Object* fromDescriptor(VM& vm, const PropertyDescriptor& d) {
  Object* o = vm.object();
  if (d.hasValue) o->setDirect(vm, vm.names.value, d.value);
  if (d.hasWritable) o->setDirect(vm, vm.names.writable, d.writable);
  if (d.hasGet) o->setDirect(vm, vm.names.get, d.getter);
  if (d.hasSet) o->setDirect(vm, vm.names.set, d.setter);
  if (d.hasEnumerable) o->setDirect(vm, vm.names.enumerable, d.enumerable);
  if (d.hasConfigurable) o->setDirect(vm, vm.names.configurable, d.configurable);
  return o;
}

bool toDescriptor(VM& vm, Value v, PropertyDescriptor& out) {
  if (!v.isObject()) return vm.throwTypeError("a property descriptor has to be an object");
  Object* o = v.asObject();
  const auto field = [&](PropertyKey name, bool& has, Value& value) -> bool {
    TRY(has, o->hasProperty(vm, name));
    if (has) {
      TRY(value, o->get(vm, name));
    }
    return true;
  };
  Value b;
  out = {};
  if (!field(vm.names.enumerable, out.hasEnumerable, b)) return false;
  if (out.hasEnumerable) out.enumerable = toBoolean(b);
  if (!field(vm.names.configurable, out.hasConfigurable, b)) return false;
  if (out.hasConfigurable) out.configurable = toBoolean(b);
  if (!field(vm.names.value, out.hasValue, out.value)) return false;
  if (!field(vm.names.writable, out.hasWritable, b)) return false;
  if (out.hasWritable) out.writable = toBoolean(b);
  if (!field(vm.names.get, out.hasGet, out.getter)) return false;
  if (!out.getter.isUndefined() && !isCallable(out.getter)) return vm.throwTypeError("the getter is not a function");
  if (!field(vm.names.set, out.hasSet, out.setter)) return false;
  if (!out.setter.isUndefined() && !isCallable(out.setter)) return vm.throwTypeError("the setter is not a function");
  if (out.isAccessor() && out.isData()) {
    return vm.throwTypeError("a property has either a value or a getter and setter");
  }
  return true;
}

// ---- Iterators ----

Iterator getIteratorDirect(VM& vm, Value object) {
  TRY(const Value next, getValue(vm, object, vm.names.next));
  return {object, next};
}

Iterator getIteratorFrom(VM& vm, Value iterable, Value method) {
  TRY(const Value object, call(vm, method, iterable, {}));
  if (!object.isObject()) return vm.throwTypeError("the iterator is not an object");
  return getIteratorDirect(vm, object);
}

Iterator getIterator(VM& vm, Value iterable, IteratorKind kind) {
  if (kind == IteratorKind::Async) {
    TRY(const Value method, getMethod(vm, iterable, vm.symbols.asyncIterator));
    if (!method.isUndefined()) return getIteratorFrom(vm, iterable, method);
    TRY(const Iterator sync, getIterator(vm, iterable));
    TRY(const Value wrapped, Value(asyncFromSyncIterator(vm, sync)));
    return getIteratorDirect(vm, wrapped);
  }
  TRY(const Value method, getMethod(vm, iterable, vm.symbols.iterator));
  if (method.isUndefined()) return vm.throwTypeError(describe(iterable) + " is not iterable");
  return getIteratorFrom(vm, iterable, method);
}

Value iteratorNext(VM& vm, Iterator& it) {
  const Value result = call(vm, it.next, it.object, {});
  if (vm.hasException()) {
    it.isDone = true;
    return {};
  }
  if (!result.isObject()) {
    it.isDone = true;
    return vm.throwTypeError("the result of an iterator is not an object");
  }
  return result;
}

bool iteratorStep(VM& vm, Iterator& it, Value& out) {
  if (it.next == Value(vm.intrinsic(Intrinsic::ArrayIteratorNext))) {
    if (auto* array = as<ArrayIterator>(it.object)) {
      const bool found = array->step(vm, out);
      it.isDone = !found;
      return found;
    }
  }
  TRY(const Value result, iteratorNext(vm, it));
  it.isDone = true;
  TRY(const Value done, result.asObject()->get(vm, vm.names.done));
  if (toBoolean(done)) return false;
  TRY(out, result.asObject()->get(vm, vm.names.value));
  it.isDone = false;
  return true;
}

void iteratorClose(VM& vm, const Iterator& it) {
  const bool hadException = vm.hasException();
  if (hadException && vm.isTerminating()) return;
  const Value before = hadException ? vm.takeException() : Value();
  const Value method = getMethod(vm, it.object, vm.names.return_);
  Value result;
  if (!vm.hasException() && !method.isUndefined()) {
    result = call(vm, method, it.object, {});
    if (!vm.hasException() && !hadException && !result.isObject()) {
      vm.throwTypeError("the result of an iterator is not an object");
    }
  }
  if (!hadException || vm.isTerminating()) return;
  if (vm.hasException()) vm.takeException();
  vm.throwValue(before);
}

}  // namespace twb::js
