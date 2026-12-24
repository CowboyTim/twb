#pragma once

#include <initializer_list>
#include <string>

#include "js/vm.h"

// The abstract operations of the specification. Those that take a VM may throw,
// which has to be looked at after each call; see TRY.
namespace twb::js {

// ---- Conversions ----

enum class Hint : uint8_t { Default, Number, String };

Value toPrimitive(VM& vm, Value v, Hint hint = Hint::Default);
bool toBoolean(Value v);
double toNumber(VM& vm, Value v);
Value toNumeric(VM& vm, Value v);  // a number or a BigInt
double toIntegerOrInfinity(VM& vm, Value v);
int32_t toInt32(double d);
inline uint32_t toUint32(double d) { return static_cast<uint32_t>(toInt32(d)); }
int32_t toInt32(VM& vm, Value v);
inline uint32_t toUint32(VM& vm, Value v) { return static_cast<uint32_t>(toInt32(vm, v)); }
double toLength(VM& vm, Value v);
double toIndex(VM& vm, Value v);
String* toString(VM& vm, Value v);
PropertyKey toPropertyKey(VM& vm, Value v);
PropertyKey keyFromNumber(VM& vm, double index);
Object* toObject(VM& vm, Value v);
String* typeOf(VM& vm, Value v);
// For error messages; never throws or runs code.
std::string describe(Value v);

// Relative positions, as in slice(): from the end if negative.
double toRelativeIndex(VM& vm, Value v, double length, double ifUndefined);

// ---- Comparisons and operators ----

bool sameValue(Value a, Value b);
bool sameValueZero(Value a, Value b);
bool strictEquals(Value a, Value b);
bool looseEquals(VM& vm, Value a, Value b);
enum class Order : uint8_t { Less, Equal, Greater, Undefined };
// Of primitives that are the same or numbers; converts otherwise. `leftFirst` is
// the order in which conversions happen.
Order compare(VM& vm, Value a, Value b, bool leftFirst = true);

enum class BinaryOp : uint8_t { Add, Sub, Mul, Div, Mod, Exp, BitAnd, BitOr, BitXor, Shl, Shr, UShr };
Value add(VM& vm, Value a, Value b);
Value binary(VM& vm, BinaryOp op, Value a, Value b);
double power(double base, double exponent);
double modulo(double a, double b);

// ---- Objects ----

bool isCallable(Value v);
bool isConstructor(Value v);
bool isArray(VM& vm, Value v);
bool isRegExp(VM& vm, Value v);
Value getValue(VM& vm, Value base, PropertyKey key);  // also of primitives
// Undefined if there is none; throws if it cannot be called.
Value getMethod(VM& vm, Value base, PropertyKey key);
double lengthOf(VM& vm, Object* o);
Value call(VM& vm, Value f, Value thisValue, std::initializer_list<Value> args);
Value call(VM& vm, Value f, Value thisValue, const Value* args, size_t count);
Value construct(VM& vm, Value f, const Value* args, size_t count, Value newTarget = {});
Value construct(VM& vm, Value f, std::initializer_list<Value> args);
Value callMethod(VM& vm, Value base, PropertyKey key, std::initializer_list<Value> args);
bool instanceOf(VM& vm, Value v, Value target);
bool ordinaryHasInstance(VM& vm, Value c, Value o);
Value speciesConstructor(VM& vm, Object* o, Value defaultConstructor);
Realm* functionRealm(VM& vm, Object* f);
Object* prototypeFromConstructor(VM& vm, Value newTarget, Intrinsic fallback);
// Reads array-likes, as for Function.prototype.apply().
bool listFromArrayLike(VM& vm, Value v, ValueList& out);
bool copyDataProperties(VM& vm, Object* target, Value source, const ValueList& excluded);
bool setIntegrity(VM& vm, Object* o, bool freeze);
bool testIntegrity(VM& vm, Object* o, bool frozen);
Object* fromDescriptor(VM& vm, const PropertyDescriptor& d);
bool toDescriptor(VM& vm, Value v, PropertyDescriptor& out);

// ---- Iterators ----

struct Iterator {
  Value object, next;
  bool isDone = false;
};
enum class IteratorKind : uint8_t { Sync, Async };

Iterator getIterator(VM& vm, Value iterable, IteratorKind kind = IteratorKind::Sync);
Iterator getIteratorFrom(VM& vm, Value iterable, Value method);
Iterator getIteratorDirect(VM& vm, Value object);
// Returns false at the end, and after an exception. Then `isDone` is set.
bool iteratorStep(VM& vm, Iterator& it, Value& out);
Value iteratorNext(VM& vm, Iterator& it);  // the result object
// Calls return(). An exception that is pending wins over one from there.
void iteratorClose(VM& vm, const Iterator& it);
Object* asyncFromSyncIterator(VM& vm, const Iterator& sync);

// Calls `f(value)` for each; it returns false after it has thrown, which closes
// the iterator. Returns false if there was an exception.
template <typename F>
bool iterate(VM& vm, Value iterable, F f) {
  Iterator it = getIterator(vm, iterable);
  if (vm.hasException()) return false;
  Value v;
  while (iteratorStep(vm, it, v)) {
    if (!f(v)) {
      iteratorClose(vm, it);
      return false;
    }
  }
  return !vm.hasException();
}

}  // namespace twb::js
