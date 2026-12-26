#include <cmath>
#include <limits>

#include "js/bigint.h"
#include "js/builtins/builtins.h"
#include "js/builtins/intl.h"
#include "js/numbers.h"

// Number, Boolean and BigInt.
namespace twb::js {
namespace {

// The value behind `this`, which may be an object for it.
Value primitive(VM& vm, const Args& args, ObjectClass c, const char* what) {
  const Value v = args.thisValue;
  if (c == ObjectClass::Number ? v.isNumber() : c == ObjectClass::Boolean ? v.isBool() : v.isBigInt()) return v;
  if (v.isObject() && v.asObject()->objectClass() == c) return static_cast<PrimitiveObject*>(v.asObject())->value;
  return vm.throwTypeError(std::string("'this' is not ") + what);
}

double thisNumber(VM& vm, const Args& args) {
  TRY(const Value v, primitive(vm, args, ObjectClass::Number, "a number"));
  return v.asNumber();
}

bool isWhole(Value v) { return v.isNumber() && std::isfinite(v.asNumber()) && std::trunc(v.asNumber()) == v.asNumber(); }

Value numberFormat(VM& vm, Args& args, double from, double to, std::string (*format)(double, int), bool isOptional) {
  TRY(const double d, thisNumber(vm, args));
  TRY(const double n, toIntegerOrInfinity(vm, args[0]));
  if (!std::isfinite(d) && isOptional) return vm.string(numberToString(d));
  if (n < from || n > to) return vm.throwRangeError("the number of digits is out of range");
  if (!std::isfinite(d)) return vm.string(numberToString(d));
  return vm.string(format(d, isOptional && args[0].isUndefined() ? -1 : static_cast<int>(n)));
}

bool radixFrom(VM& vm, Value v, int& out) {
  out = 10;
  if (v.isUndefined()) return true;
  TRY(const double n, toIntegerOrInfinity(vm, v));
  if (n < 2 || n > 36) return vm.throwRangeError("the radix has to be between 2 and 36");
  out = static_cast<int>(n);
  return true;
}

void setupBoolean(VM& v) {
  Object* p = v.heap().make<PrimitiveObject>(v.realm()->objectShape, ObjectClass::Boolean, false);
  v.realm()->set(Intrinsic::BooleanPrototype, p);
  defineConstructor(v, "Boolean", [](VM& vm, Args& args) -> Value {
    const bool b = toBoolean(args[0]);
    if (!args.isConstruct()) return b;
    TRY(Shape* shape, shapeForNew(vm, args, Intrinsic::BooleanPrototype));
    return vm.heap().make<PrimitiveObject>(shape, ObjectClass::Boolean, b);
  }, 1, Intrinsic::BooleanPrototype);
  defineFunctions(v, p, {
      {"toString", [](VM& vm, Args& args) -> Value {
         TRY(const Value b, primitive(vm, args, ObjectClass::Boolean, "a boolean"));
         return (b.asBool() ? vm.names.true_ : vm.names.false_).string();
       }, 0},
      {"valueOf", [](VM& vm, Args& args) -> Value { return primitive(vm, args, ObjectClass::Boolean, "a boolean"); }, 0},
  });
}

template <bool IsSigned>
Value asN(VM& vm, Args& args) {
  TRY(const double bits, toIndex(vm, args[0]));
  TRY(const BigInt* b, toBigInt(vm, args[1]));
  TRY(const BigInt* result, BigInt::asN(vm, bits, b, IsSigned));
  return result;
}

void setupBigInt(VM& v) {
  Object* p = makeIntrinsic(v, Intrinsic::BigIntPrototype);
  NativeFunction* c = defineConstructor(v, "BigInt", [](VM& vm, Args& args) -> Value {
    if (args.isConstruct()) return vm.throwTypeError("BigInt is not a constructor");
    TRY(const Value x, toPrimitive(vm, args[0], Hint::Number));
    if (x.isNumber()) {
      if (!isWhole(x)) return vm.throwRangeError("only whole numbers can become a BigInt");
      return BigInt::fromDouble(vm, x.asNumber());
    }
    TRY(const BigInt* b, toBigInt(vm, x));
    return b;
  }, 1, Intrinsic::BigIntPrototype);
  defineFunctions(v, c, {{"asIntN", asN<true>, 2}, {"asUintN", asN<false>, 2}});
  defineFunctions(v, p, {
      {"toLocaleString", [](VM& vm, Args& args) -> Value {
         TRY(const Value b, primitive(vm, args, ObjectClass::BigInt, "a BigInt"));
         return intl::formatNumber(vm, b, args[0], args[1]);
       }, 0},
      {"toString", [](VM& vm, Args& args) -> Value {
         TRY(const Value b, primitive(vm, args, ObjectClass::BigInt, "a BigInt"));
         int radix = 10;
         TRY_VOID(radixFrom(vm, args[0], radix));
         return vm.string(b.asBigInt()->toString(radix));
       }, 0},
      {"valueOf", [](VM& vm, Args& args) -> Value { return primitive(vm, args, ObjectClass::BigInt, "a BigInt"); }, 0},
  });
  defineTag(v, p, "BigInt");
}

}  // namespace

void setupNumber(VM& v) {
  Object* p = v.heap().make<PrimitiveObject>(v.realm()->objectShape, ObjectClass::Number, 0);
  v.realm()->set(Intrinsic::NumberPrototype, p);
  NativeFunction* c = defineConstructor(v, "Number", [](VM& vm, Args& args) -> Value {
    Value n = 0;
    if (args.count > 0) {
      TRY(n, toNumeric(vm, args[0]));
      if (n.isBigInt()) n = Value::number(n.asBigInt()->toDouble());
    }
    if (!args.isConstruct()) return n;
    TRY(Shape* shape, shapeForNew(vm, args, Intrinsic::NumberPrototype));
    return vm.heap().make<PrimitiveObject>(shape, ObjectClass::Number, n);
  }, 1, Intrinsic::NumberPrototype);
  constexpr double kMaxSafe = 9007199254740991.0;
  using Limits = std::numeric_limits<double>;
  for (const auto& [name, value] : std::initializer_list<std::pair<const char*, double>>{
           {"EPSILON", Limits::epsilon()}, {"MAX_SAFE_INTEGER", kMaxSafe}, {"MAX_VALUE", Limits::max()},
           {"MIN_SAFE_INTEGER", -kMaxSafe}, {"MIN_VALUE", Limits::denorm_min()}, {"NaN", Limits::quiet_NaN()},
           {"NEGATIVE_INFINITY", -Limits::infinity()}, {"POSITIVE_INFINITY", Limits::infinity()}}) {
    c->setDirect(v, v.key(name), Value::number(value), kNone);
  }
  defineFunctions(v, c, {
      {"isFinite", [](VM&, Args& args) -> Value { return args[0].isNumber() && std::isfinite(args[0].asNumber()); }, 1},
      {"isInteger", [](VM&, Args& args) -> Value { return isWhole(args[0]); }, 1},
      {"isNaN", [](VM&, Args& args) -> Value { return args[0].isNumber() && std::isnan(args[0].asNumber()); }, 1},
      {"isSafeInteger", [](VM&, Args& args) -> Value { return isWhole(args[0]) && std::abs(args[0].asNumber()) <= 9007199254740991.0; }, 1},
      {"parseFloat", [](VM& vm, Args& args) -> Value {
         TRY(const String* s, toString(vm, args[0]));
         return Value::number(parseFloatPrefix(s->chars()));
       }, 1},
      {"parseInt", [](VM& vm, Args& args) -> Value {
         TRY(const String* s, toString(vm, args[0]));
         TRY(int32_t radix, toInt32(vm, args[1]));
         Chars text = trim(s->chars(), true, false);
         bool negative = false;
         if (text.size > 0 && (text[0] == '-' || text[0] == '+')) {
           negative = text[0] == '-';
           text = text.sub(1);
         }
         if (radix != 0 && (radix < 2 || radix > 36)) return Value::nan();
         if ((radix == 0 || radix == 16) && text.size > 1 && text[0] == '0' && (text[1] | 32) == 'x') {
           text = text.sub(2);
           radix = 16;
         }
         if (radix == 0) radix = 10;
         uint32_t n = 0;
         while (n < text.size && digitValue(text[n]) < radix) ++n;
         if (n == 0) return Value::nan();
         const double d = digitsToNumber(text.sub(0, n), radix);
         return Value::number(negative ? -d : d);
       }, 2},
  });
  // The same functions are global.
  for (const char* name : {"parseFloat", "parseInt"}) {
    v.realm()->global->setDirect(v, v.key(name), c->get(v, v.key(name)), kHidden);
  }
  defineFunctions(v, p, {
      {"toExponential", [](VM& vm, Args& args) -> Value { return numberFormat(vm, args, 0, 100, toExponential, true); }, 1},
      {"toFixed", [](VM& vm, Args& args) -> Value { return numberFormat(vm, args, 0, 100, toFixed, false); }, 1},
      {"toLocaleString", [](VM& vm, Args& args) -> Value {
         TRY(const double d, thisNumber(vm, args));
         return intl::formatNumber(vm, Value::number(d), args[0], args[1]);
       }, 0},
      {"toPrecision", [](VM& vm, Args& args) -> Value {
         TRY(const double d, thisNumber(vm, args));
         if (args[0].isUndefined()) return vm.string(numberToString(d));
         TRY(const double n, toIntegerOrInfinity(vm, args[0]));
         if (!std::isfinite(d)) return vm.string(numberToString(d));
         if (n < 1 || n > 100) return vm.throwRangeError("the precision has to be between 1 and 100");
         return vm.string(toPrecision(d, static_cast<int>(n)));
       }, 1},
      {"toString", [](VM& vm, Args& args) -> Value {
         TRY(const double d, thisNumber(vm, args));
         int radix = 10;
         TRY_VOID(radixFrom(vm, args[0], radix));
         return vm.string(radix == 10 ? numberToString(d) : numberToRadixString(d, radix));
       }, 1},
      {"valueOf", [](VM& vm, Args& args) -> Value { return primitive(vm, args, ObjectClass::Number, "a number"); }, 0},
  });
  setupBoolean(v);
  setupBigInt(v);
}

}  // namespace twb::js
