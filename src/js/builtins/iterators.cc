#include <cmath>

#include "js/builtins/builtins.h"

namespace twb::js {
namespace {

// What Iterator.prototype.map() and the like return.
constexpr double kMaxSafe = 9007199254740991;

class IteratorHelper final : public Object {
 public:
  static constexpr ObjectClass kClass = ObjectClass::IteratorHelper;
  enum Kind : uint8_t { Map, Filter, Take, Drop, FlatMap, Concat, Zip, Chunks, Windows };
  enum Mode : uint8_t { Shortest, Longest, Strict };
  IteratorHelper(Shape* shape, Kind k) : Object(shape, kClass), kind(k) {}
  void trace(Tracer& t) override {
    Object::trace(t);
    for (const Value v : {from.object, from.next, inner.object, inner.next, function}) t.visit(v);
    t.visitAll(items);
    t.visitAll(padding);
    t.visitAll(keys);
  }

  // Returns false at the end, and after an exception.
  bool step(VM& vm, Value& out);
  // Ends early.
  bool close(VM& vm);

  const Kind kind;
  Mode mode = Shortest;
  bool isStarted = false, isRunning = false, isDone = false, hasInner = false;
  Iterator from, inner;
  Value function;
  double count = 0, remaining = 0;
  // For Concat: iterables with their methods. For Zip: iterators with their
  // next methods, both undefined once they are at the end. For Chunks and
  // Windows: the values of the last one.
  ValueArray items, padding;
  ValueArray keys;  // for zipKeyed()
  bool isKeyed = false;
  bool allowsPartial = false, isAtEnd = false;

 private:
  bool stepZip(VM& vm, Value& out);
  bool stepGroup(VM& vm, Value& out);
  bool closeAll(VM& vm);
};

// Closes with the exception that is pending.
bool closeWith(VM& vm, const Iterator& it) {
  iteratorClose(vm, it);
  return false;
}

Iterator flattenable(VM& vm, Value v, bool allowStrings) {
  if (!v.isObject() && !(allowStrings && v.isString())) return vm.throwTypeError(describe(v) + " is not an object");
  TRY(const Value method, getMethod(vm, v, vm.symbols.iterator));
  Value object = v;
  if (!method.isUndefined()) {
    TRY(object, call(vm, method, v, {}));
  }
  if (!object.isObject()) return vm.throwTypeError("the iterator is not an object");
  return getIteratorDirect(vm, object);
}

bool IteratorHelper::step(VM& vm, Value& out) {
  switch (kind) {
    case Map: {
      if (!iteratorStep(vm, from, out)) return false;
      out = call(vm, function, Value(), {out, Value::number(count++)});
      return !vm.hasException() || closeWith(vm, from);
    }
    case Filter:
      while (iteratorStep(vm, from, out)) {
        const Value keep = call(vm, function, Value(), {out, Value::number(count++)});
        if (vm.hasException()) return closeWith(vm, from);
        if (toBoolean(keep)) return true;
      }
      return false;
    case Take:
      if (remaining == 0) {
        iteratorClose(vm, from);
        return false;
      }
      --remaining;
      return iteratorStep(vm, from, out);
    case Drop:
      while (remaining > 0) {
        --remaining;
        if (!vm.checkLimits()) return false;
        // Nobody looks at the values.
        TRY(const Value result, iteratorNext(vm, from));
        TRY(const Value done, result.asObject()->get(vm, vm.names.done));
        if (toBoolean(done)) return false;
      }
      return iteratorStep(vm, from, out);
    case FlatMap:
      for (;;) {
        if (!hasInner) {
          if (!iteratorStep(vm, from, out)) return false;
          const Value mapped = call(vm, function, Value(), {out, Value::number(count++)});
          if (!vm.hasException()) inner = flattenable(vm, mapped, false);
          if (vm.hasException()) return closeWith(vm, from);
          hasInner = true;
        }
        if (iteratorStep(vm, inner, out)) return true;
        if (vm.hasException()) return closeWith(vm, from);
        hasInner = false;
      }
    case Concat:
      for (;;) {
        if (!hasInner) {
          const auto i = static_cast<uint32_t>(count);
          if (i >= items.size()) return false;
          count += 2;
          TRY(inner, getIteratorFrom(vm, items[i], items[i + 1]));
          hasInner = true;
        }
        if (iteratorStep(vm, inner, out)) return true;
        if (vm.hasException()) return false;
        hasInner = false;
      }
    case Zip: return stepZip(vm, out);
    case Chunks:
    case Windows: return stepGroup(vm, out);
  }
  return false;
}

// Closes all that are open, the last one first.
bool IteratorHelper::closeAll(VM& vm) {
  for (uint32_t i = items.size(); i >= 2; i -= 2) {
    const Iterator it{items[i - 2], items[i - 1]};
    if (it.object.isUndefined()) continue;
    items[i - 2] = Value();
    iteratorClose(vm, it);
    if (vm.isTerminating()) break;
  }
  return false;
}

// Each result is an array with the next values, or with one more and without the first.
bool IteratorHelper::stepGroup(VM& vm, Value& out) {
  if (isAtEnd) return false;
  const auto size = static_cast<uint32_t>(remaining);
  if (kind == Chunks) items.clear();
  const bool isFull = items.size() == size;
  if (isFull) items.erase(0, 1);
  while (items.size() < size) {
    Value v;
    if (!vm.checkLimits()) return false;
    if (iteratorStep(vm, from, v)) {
      items.push(v);
      continue;
    }
    if (vm.hasException()) return false;
    isAtEnd = true;
    if (items.size() == 0 || (kind == Windows && (isFull || !allowsPartial))) return false;
    break;
  }
  Array* a = vm.array();
  for (const Value v : items) a->push(v);
  out = a;
  return true;
}

bool IteratorHelper::stepZip(VM& vm, Value& out) {
  const uint32_t n = items.size() / 2;
  if (n == 0) return false;
  ValueList results(vm);
  for (uint32_t i = 0; i < n; ++i) {
    Iterator it{items[2 * i], items[2 * i + 1]};
    if (it.object.isUndefined()) {
      results.push(padding[i]);
      continue;
    }
    Value v;
    if (iteratorStep(vm, it, v)) {
      results.push(v);
      continue;
    }
    items[2 * i] = Value();
    if (vm.hasException()) return closeAll(vm);
    if (mode == Shortest) return closeAll(vm);
    if (mode == Strict) {
      if (i > 0) {
        vm.throwTypeError("the iterators do not have the same length");
        return closeAll(vm);
      }
      // All others have to be at their end as well.
      for (uint32_t k = 1; k < n; ++k) {
        Iterator other{items[2 * k], items[2 * k + 1]};
        const Value result = iteratorNext(vm, other);
        if (!vm.hasException()) {
          const Value done = result.asObject()->get(vm, vm.names.done);
          if (!vm.hasException() && toBoolean(done)) {
            items[2 * k] = Value();
            continue;
          }
          if (!vm.hasException()) {
            vm.throwTypeError("the iterators do not have the same length");
            return closeAll(vm);
          }
        }
        items[2 * k] = Value();
        return closeAll(vm);
      }
      return false;
    }
    bool isAnyOpen = false;
    for (uint32_t k = 0; k < n; ++k) isAnyOpen |= !items[2 * k].isUndefined();
    if (!isAnyOpen) return false;
    results.push(padding[i]);
  }
  if (isKeyed) {
    Object* o = vm.objectWith(nullptr);
    for (uint32_t i = 0; i < n; ++i) o->createData(vm, toPropertyKey(vm, keys[i]), results[i]);
    out = o;
  } else {
    out = vm.arrayFrom(results);
  }
  return true;
}

bool IteratorHelper::close(VM& vm) {
  if (kind == Zip) {
    closeAll(vm);
  } else if (kind == Concat) {
    if (hasInner) iteratorClose(vm, inner);
  } else {
    if (hasInner) iteratorClose(vm, inner);
    if (!isAtEnd) iteratorClose(vm, from);
  }
  return !vm.hasException();
}

IteratorHelper* makeHelper(VM& vm, IteratorHelper::Kind kind) {
  return vm.heap().make<IteratorHelper>(vm.rootShape(vm.intrinsic(Intrinsic::IteratorHelperPrototype)), kind);
}

Value helperNext(VM& vm, Args& args) {
  TRY(auto* h, thisAs<IteratorHelper>(vm, args, "an iterator helper"));
  if (h->isRunning) return vm.throwTypeError("the iterator is already running");
  if (h->isDone) return vm.iterResult(Value(), true);
  if (!vm.checkStack()) return {};
  h->isRunning = true;
  h->isStarted = true;
  Value v;
  const bool found = h->step(vm, v);
  h->isRunning = false;
  if (found && !vm.hasException()) return vm.iterResult(v, false);
  h->isDone = true;
  return vm.hasException() ? Value() : Value(vm.iterResult(Value(), true));
}

Value helperReturn(VM& vm, Args& args) {
  TRY(auto* h, thisAs<IteratorHelper>(vm, args, "an iterator helper"));
  if (h->isRunning) return vm.throwTypeError("the iterator is already running");
  if (!h->isDone) {
    h->isDone = true;
    // Before the first step nobody notices that it is running.
    h->isRunning = h->isStarted;
    h->close(vm);
    h->isRunning = false;
    if (vm.hasException()) return {};
  }
  return vm.iterResult(Value(), true);
}

bool checkThis(VM& vm, const Args& args) {
  return args.thisValue.isObject() || vm.throwTypeError("'this' is not an object");
}

Value withFunction(VM& vm, Args& args, IteratorHelper::Kind kind) {
  TRY_VOID(checkThis(vm, args));
  if (!isCallable(args[0])) {
    vm.throwTypeError(describe(args[0]) + " is not a function");
    iteratorClose(vm, {args.thisValue, Value()});
    return {};
  }
  TRY(const Iterator it, getIteratorDirect(vm, args.thisValue));
  IteratorHelper* h = makeHelper(vm, kind);
  h->from = it;
  h->function = args[0];
  return h;
}

// The other way to say how many, which converts nothing.
bool checkCount(VM& vm, Value v, double least, double most, bool allowsInfinity) {
  const double n = v.isNumber() ? v.asNumber() : NAN;
  const bool isWhole = v.isNumber() && (std::isinf(n) ? allowsInfinity : std::trunc(n) == n);
  if (!isWhole) return vm.throwTypeError(describe(v) + " is not a whole number");
  if (n < least || (std::isfinite(n) && n > most)) return vm.throwRangeError("the number is out of range");
  return true;
}

Value inGroups(VM& vm, Args& args, IteratorHelper::Kind kind) {
  TRY_VOID(checkThis(vm, args));
  bool allowsPartial = false;
  if (checkCount(vm, args[0], 1, 4294967295.0, false) && kind == IteratorHelper::Windows && !args[1].isUndefined()) {
    const std::string how = args[1].isString() ? args[1].asString()->toUtf8() : "";
    allowsPartial = how == "allow-partial";
    if (!allowsPartial && how != "only-full") vm.throwTypeError("this has to be 'only-full' or 'allow-partial'");
  }
  if (vm.hasException()) {
    iteratorClose(vm, {args.thisValue, Value()});
    return {};
  }
  TRY(const Iterator it, getIteratorDirect(vm, args.thisValue));
  IteratorHelper* h = makeHelper(vm, kind);
  h->from = it;
  h->remaining = args[0].asNumber();
  h->allowsPartial = allowsPartial;
  return h;
}

Value includes(VM& vm, Args& args) {
  TRY_VOID(checkThis(vm, args));
  if (!args[1].isUndefined() && !checkCount(vm, args[1], 0, kMaxSafe, true)) {
    iteratorClose(vm, {args.thisValue, Value()});
    return {};
  }
  double skip = args[1].isUndefined() ? 0 : args[1].asNumber();
  TRY(Iterator it, getIteratorDirect(vm, args.thisValue));
  Value v;
  while (iteratorStep(vm, it, v)) {
    if (!vm.checkLimits()) return {};
    if (skip > 0) {
      --skip;
      continue;
    }
    if (!sameValueZero(v, args[0])) continue;
    iteratorClose(vm, it);
    return true;
  }
  return false;
}

Value withLimit(VM& vm, Args& args, IteratorHelper::Kind kind) {
  TRY_VOID(checkThis(vm, args));
  double n = toNumber(vm, args[0]);
  if (!vm.hasException()) {
    if (n != n || std::trunc(n) < 0 || (std::isfinite(n) && std::trunc(n) > kMaxSafe)) vm.throwRangeError("the limit is out of range");
  }
  if (vm.hasException()) {
    iteratorClose(vm, {args.thisValue, Value()});
    return {};
  }
  TRY(const Iterator it, getIteratorDirect(vm, args.thisValue));
  IteratorHelper* h = makeHelper(vm, kind);
  h->from = it;
  h->remaining = std::trunc(n);
  return h;
}

// Calls the function for each value until `f(result, value)` returns true.
template <typename F>
bool consume(VM& vm, Args& args, F f) {
  TRY_VOID(checkThis(vm, args));
  if (!isCallable(args[0])) {
    vm.throwTypeError(describe(args[0]) + " is not a function");
    return closeWith(vm, {args.thisValue, Value()});
  }
  TRY(Iterator it, getIteratorDirect(vm, args.thisValue));
  Value v;
  double k = 0;
  while (iteratorStep(vm, it, v)) {
    const Value result = call(vm, args[0], Value(), {v, Value::number(k++)});
    if (vm.hasException()) return closeWith(vm, it);
    if (f(result, v)) {
      iteratorClose(vm, it);
      return true;
    }
  }
  return true;
}

// ---- zip ----

bool zipMode(VM& vm, Value options, IteratorHelper::Mode& out, Value& padding) {
  if (options.isUndefined()) return true;
  if (!options.isObject()) return vm.throwTypeError("the options are not an object");
  TRY(const Value mode, options.asObject()->get(vm, vm.names.mode));
  if (!mode.isUndefined()) {
    const std::string s = mode.isString() ? mode.asString()->toUtf8() : "";
    if (s == "longest") {
      out = IteratorHelper::Longest;
    } else if (s == "strict") {
      out = IteratorHelper::Strict;
    } else if (s != "shortest") {
      return vm.throwTypeError("the mode has to be 'shortest', 'longest' or 'strict'");
    }
  }
  if (out == IteratorHelper::Longest) {
    TRY(padding, options.asObject()->get(vm, vm.names.padding));
    if (!padding.isUndefined() && !padding.isObject()) return vm.throwTypeError("the padding is not an object");
  }
  return true;
}

// With the exception that is pending.
Value closeItems(VM& vm, IteratorHelper* h) {
  h->close(vm);
  return {};
}

Value zip(VM& vm, Args& args) {
  if (!args[0].isObject()) return vm.throwTypeError(describe(args[0]) + " is not an object");
  IteratorHelper* h = makeHelper(vm, IteratorHelper::Zip);
  Value padding;
  TRY_VOID(zipMode(vm, args[1], h->mode, padding));
  TRY(Iterator input, getIterator(vm, args[0]));
  Value v;
  while (iteratorStep(vm, input, v)) {
    const Iterator it = flattenable(vm, v, false);
    if (vm.hasException()) {
      closeItems(vm, h);
      iteratorClose(vm, input);
      return {};
    }
    h->items.push(it.object);
    h->items.push(it.next);
  }
  if (vm.hasException()) return closeItems(vm, h);
  const uint32_t n = h->items.size() / 2;
  if (padding.isObject()) {
    Iterator it = getIterator(vm, padding);
    if (vm.hasException()) return closeItems(vm, h);
    bool isOpen = true;
    for (uint32_t i = 0; i < n; ++i) {
      Value p;
      if (isOpen) {
        isOpen = iteratorStep(vm, it, p);
        if (vm.hasException()) return closeItems(vm, h);
        if (!isOpen) p = Value();
      }
      h->padding.push(p);
    }
    if (isOpen) {
      iteratorClose(vm, it);
      if (vm.hasException()) return closeItems(vm, h);
    }
  } else {
    h->padding.resize(n);
  }
  return h;
}

Value zipKeyed(VM& vm, Args& args) {
  if (!args[0].isObject()) return vm.throwTypeError(describe(args[0]) + " is not an object");
  IteratorHelper* h = makeHelper(vm, IteratorHelper::Zip);
  h->isKeyed = true;
  Value padding;
  TRY_VOID(zipMode(vm, args[1], h->mode, padding));
  Object* from = args[0].asObject();
  ValueList keys(vm);
  TRY_VOID((from->ownKeys(vm, keys), 0));
  for (const Value k : keys) {
    const PropertyKey key = toPropertyKey(vm, k);
    PropertyDescriptor d;
    const bool found = from->getOwnProperty(vm, key, d);
    if (vm.hasException()) return closeItems(vm, h);
    if (!found || !d.enumerable) continue;
    const Value v = from->get(vm, key);
    if (vm.hasException()) return closeItems(vm, h);
    if (v.isUndefined()) continue;
    const Iterator it = flattenable(vm, v, false);
    if (vm.hasException()) return closeItems(vm, h);
    h->keys.push(k);
    h->items.push(it.object);
    h->items.push(it.next);
  }
  for (uint32_t i = 0; i < h->keys.size(); ++i) {
    Value p;
    if (padding.isObject()) {
      p = padding.asObject()->get(vm, toPropertyKey(vm, h->keys[i]));
      if (vm.hasException()) return closeItems(vm, h);
    }
    h->padding.push(p);
  }
  return h;
}

// ---- Objects with the iterator of another one ----

class WrapIterator final : public Object {
 public:
  static constexpr ObjectClass kClass = ObjectClass::WrapIterator;
  WrapIterator(Shape* shape, const Iterator& it) : Object(shape, kClass), from(it) {}
  void trace(Tracer& t) override {
    Object::trace(t);
    t.visit(from.object);
    t.visit(from.next);
  }
  Iterator from;
};

class AsyncFromSyncIterator final : public Object {
 public:
  static constexpr ObjectClass kClass = ObjectClass::AsyncFromSyncIterator;
  AsyncFromSyncIterator(Shape* shape, const Iterator& it) : Object(shape, kClass), from(it) {}
  void trace(Tracer& t) override {
    Object::trace(t);
    t.visit(from.object);
    t.visit(from.next);
  }
  Iterator from;
};

Value rejected(VM& vm, PromiseObject* p) {
  if (vm.isTerminating()) return {};
  rejectPromise(vm, p, vm.takeException());
  return p;
}

// Turns the result of the synchronous iterator into a promise.
Value continuation(VM& vm, Value result, PromiseObject* p, const Iterator& sync, bool closes) {
  const Value done = result.asObject()->get(vm, vm.names.done);
  if (vm.hasException()) return rejected(vm, p);
  const bool isDone = toBoolean(done);
  const Value v = result.asObject()->get(vm, vm.names.value);
  if (vm.hasException()) return rejected(vm, p);
  Object* wrapped = promiseResolve(vm, vm.intrinsic(Intrinsic::Promise), v);
  if (vm.hasException()) {
    if (!isDone && closes) iteratorClose(vm, sync);
    return rejected(vm, p);
  }
  const NativeCode unwrap = [](VM& vm2, Args& args) -> Value {
    resolvePromise(vm2, static_cast<PromiseObject*>(captured(args, 0).asObject()), vm2.iterResult(args[0], captured(args, 1).asBool()));
    return {};
  };
  const NativeCode fail = [](VM& vm2, Args& args) -> Value {
    if (!captured(args, 1).asBool() && !captured(args, 2).isUndefined()) {
      vm2.throwValue(args[0]);
      iteratorClose(vm2, {captured(args, 2), Value()});
      if (vm2.isTerminating()) return {};
      vm2.takeException();
    }
    rejectPromise(vm2, static_cast<PromiseObject*>(captured(args, 0).asObject()), args[0]);
    return {};
  };
  thenNative(vm, static_cast<PromiseObject*>(wrapped), unwrap, fail, {p, isDone, closes ? sync.object : Value()});
  return p;
}

Value asyncNext(VM& vm, Args& args) {
  auto* self = static_cast<AsyncFromSyncIterator*>(args.thisValue.asObject());
  PromiseObject* p = newPromise(vm);
  const Value result = call(vm, self->from.next, self->from.object, args.values, std::min(args.count, 1u));
  if (!vm.hasException() && !result.isObject()) vm.throwTypeError("the result of an iterator is not an object");
  if (vm.hasException()) return rejected(vm, p);
  return continuation(vm, result, p, self->from, true);
}

Value asyncEnd(VM& vm, Args& args, bool isThrow) {
  auto* self = static_cast<AsyncFromSyncIterator*>(args.thisValue.asObject());
  PromiseObject* p = newPromise(vm);
  const Value method = getMethod(vm, self->from.object, isThrow ? vm.names.throw_ : vm.names.return_);
  if (vm.hasException()) return rejected(vm, p);
  if (method.isUndefined()) {
    if (isThrow) {
      iteratorClose(vm, self->from);
      if (!vm.hasException()) vm.throwTypeError("the iterator has no throw() method");
      return rejected(vm, p);
    }
    resolvePromise(vm, p, vm.iterResult(args[0], true));
    return p;
  }
  const Value result = call(vm, method, self->from.object, args.values, std::min(args.count, 1u));
  if (!vm.hasException() && !result.isObject()) vm.throwTypeError("the result of an iterator is not an object");
  if (vm.hasException()) return rejected(vm, p);
  return continuation(vm, result, p, self->from, isThrow);
}

// For the two properties that behave like data, but only on the prototype itself.
template <bool IsTag>
Value weirdGetter(VM& vm, Args&) {
  return IsTag ? Value(vm.key("Iterator").string()) : Value(vm.intrinsic(Intrinsic::Iterator));
}
template <bool IsTag>
Value weirdSetter(VM& vm, Args& args) {
  if (!args.thisValue.isObject()) return vm.throwTypeError("'this' is not an object");
  Object* o = args.thisValue.asObject();
  if (o == vm.intrinsic(Intrinsic::IteratorPrototype)) return vm.throwTypeError("the property cannot be changed");
  const PropertyKey key = IsTag ? PropertyKey(vm.symbols.toStringTag) : vm.names.constructor;
  PropertyDescriptor d;
  TRY(const bool found, o->getOwnProperty(vm, key, d));
  TRY_VOID(found ? o->put(vm, key, args[0]) : o->createDataOrThrow(vm, key, args[0]));
  return {};
}

}  // namespace

Object* asyncFromSyncIterator(VM& vm, const Iterator& sync) {
  return vm.heap().make<AsyncFromSyncIterator>(vm.rootShape(vm.intrinsic(Intrinsic::AsyncFromSyncIteratorPrototype)), sync);
}

ArrayIterator* makeArrayIterator(VM& vm, Object* array, ArrayIterator::Kind kind) {
  return vm.heap().make<ArrayIterator>(vm.rootShape(vm.intrinsic(Intrinsic::ArrayIteratorPrototype)), array, kind);
}

bool ArrayIterator::step(VM& vm, Value& out) {
  if (!array) return false;
  const double i = index;  // getting the length may run code that moves on
  double length = 0;
  if (const auto* t = as<TypedArray>(array)) {
    if (t->isOutOfBounds()) return vm.throwTypeError("the typed array is out of bounds");
    length = static_cast<double>(t->length());
  } else {
    TRY(length, lengthOf(vm, array));
  }
  if (i >= length) {
    array = nullptr;
    return false;
  }
  index = i + 1;
  if (kind == Keys) {
    out = Value::number(i);
    return true;
  }
  TRY(out, array->get(vm, keyFromNumber(vm, i)));
  if (kind == Entries) out = vm.arrayFrom({Value::number(i), out});
  return true;
}

void setupIterators(VM& v) {
  Realm* const realm = v.realm();
  Object* p = makeIntrinsic(v, Intrinsic::IteratorPrototype);
  NativeFunction* c = defineConstructor(v, "Iterator", [](VM& vm, Args& args) -> Value {
    if (!args.isConstruct() || args.newTarget == Value(args.callee)) return vm.throwTypeError("Iterator is only for subclasses");
    TRY(Shape* shape, shapeForNew(vm, args, Intrinsic::IteratorPrototype));
    return vm.heap().make<Object>(shape);
  }, 0, Intrinsic::IteratorPrototype);
  realm->set(Intrinsic::Iterator, c);
  const auto weird = [&](PropertyKey key, NativeCode get, NativeCode set) {
    Object* getter = makeNative(v, get, key, 0, false, nullptr, "get");
    Object* setter = makeNative(v, set, key, 1, false, nullptr, "set");
    p->setDirect(v, key, Value::cell(v.heap().make<Accessor>(getter, setter)), kConfigurable | kAccessor);
  };
  weird(v.names.constructor, weirdGetter<false>, weirdSetter<false>);
  weird(v.symbols.toStringTag, weirdGetter<true>, weirdSetter<true>);
  defineFunctions(v, c, {
      {"concat", [](VM& vm, Args& args) -> Value {
         IteratorHelper* h = makeHelper(vm, IteratorHelper::Concat);
         for (uint32_t i = 0; i < args.count; ++i) {
           if (!args[i].isObject()) return vm.throwTypeError(describe(args[i]) + " is not an object");
           TRY(const Value method, getMethod(vm, args[i], vm.symbols.iterator));
           if (method.isUndefined()) return vm.throwTypeError(describe(args[i]) + " is not iterable");
           h->items.push(args[i]);
           h->items.push(method);
         }
         return h;
       }, 0},
      {"from", [](VM& vm, Args& args) -> Value {
         TRY(const Iterator it, flattenable(vm, args[0], true));
         TRY(const bool isOne, ordinaryHasInstance(vm, vm.intrinsic(Intrinsic::Iterator), it.object));
         if (isOne) return it.object;
         return vm.heap().make<WrapIterator>(vm.rootShape(vm.intrinsic(Intrinsic::WrapForValidIteratorPrototype)), it);
       }, 1},
      {"zip", zip, 1},
      {"zipKeyed", zipKeyed, 1},
  });
  defineFunctions(v, p, {
      {"@@iterator", [](VM&, Args& args) -> Value { return args.thisValue; }, 0},
      {"map", [](VM& vm, Args& args) -> Value { return withFunction(vm, args, IteratorHelper::Map); }, 1},
      {"filter", [](VM& vm, Args& args) -> Value { return withFunction(vm, args, IteratorHelper::Filter); }, 1},
      {"flatMap", [](VM& vm, Args& args) -> Value { return withFunction(vm, args, IteratorHelper::FlatMap); }, 1},
      {"take", [](VM& vm, Args& args) -> Value { return withLimit(vm, args, IteratorHelper::Take); }, 1},
      {"drop", [](VM& vm, Args& args) -> Value { return withLimit(vm, args, IteratorHelper::Drop); }, 1},
      {"chunks", [](VM& vm, Args& args) -> Value { return inGroups(vm, args, IteratorHelper::Chunks); }, 1},
      {"windows", [](VM& vm, Args& args) -> Value { return inGroups(vm, args, IteratorHelper::Windows); }, 1},
      {"includes", includes, 1},
      {"every", [](VM& vm, Args& args) -> Value {
         bool all = true;
         TRY_VOID(consume(vm, args, [&](Value result, Value) { return !(all = toBoolean(result)); }));
         return all;
       }, 1},
      {"some", [](VM& vm, Args& args) -> Value {
         bool any = false;
         TRY_VOID(consume(vm, args, [&](Value result, Value) { return any = toBoolean(result); }));
         return any;
       }, 1},
      {"find", [](VM& vm, Args& args) -> Value {
         Value found;
         TRY_VOID(consume(vm, args, [&](Value result, Value value) {
           if (toBoolean(result)) found = value;
           return toBoolean(result);
         }));
         return found;
       }, 1},
      {"forEach", [](VM& vm, Args& args) -> Value {
         TRY_VOID(consume(vm, args, [](Value, Value) { return false; }));
         return {};
       }, 1},
      {"reduce", [](VM& vm, Args& args) -> Value {
         TRY_VOID(checkThis(vm, args));
         if (!isCallable(args[0])) {
           vm.throwTypeError(describe(args[0]) + " is not a function");
           iteratorClose(vm, {args.thisValue, Value()});
           return {};
         }
         TRY(Iterator it, getIteratorDirect(vm, args.thisValue));
         Value result = args[1], item;
         double k = 0;
         if (args.count < 2) {
           const bool found = iteratorStep(vm, it, result);
           if (vm.hasException()) return {};
           if (!found) return vm.throwTypeError("there is nothing to start with");
           k = 1;
         }
         while (iteratorStep(vm, it, item)) {
           result = call(vm, args[0], Value(), {result, item, Value::number(k++)});
           if (vm.hasException()) {
             iteratorClose(vm, it);
             return {};
           }
         }
         return result;
       }, 1},
      {"toArray", [](VM& vm, Args& args) -> Value {
         TRY_VOID(checkThis(vm, args));
         TRY(Iterator it, getIteratorDirect(vm, args.thisValue));
         Array* out = vm.array();
         Value item;
         while (iteratorStep(vm, it, item)) {
           out->push(item);
           if (!vm.checkLimits()) return {};
         }
         return out;
       }, 0},
  });

  Object* helper = makeIntrinsic(v, Intrinsic::IteratorHelperPrototype, p);
  defineFunctions(v, helper, {{"next", helperNext, 0}, {"return", helperReturn, 0}});
  defineTag(v, helper, "Iterator Helper");

  Object* wrap = makeIntrinsic(v, Intrinsic::WrapForValidIteratorPrototype, p);
  defineFunctions(v, wrap, {
      {"next", [](VM& vm, Args& args) -> Value {
         TRY(auto* w, thisAs<WrapIterator>(vm, args, "from Iterator.from()"));
         return call(vm, w->from.next, w->from.object, {});
       }, 0},
      {"return", [](VM& vm, Args& args) -> Value {
         TRY(auto* w, thisAs<WrapIterator>(vm, args, "from Iterator.from()"));
         TRY(const Value method, getMethod(vm, w->from.object, vm.names.return_));
         if (method.isUndefined()) return vm.iterResult(Value(), true);
         return call(vm, method, w->from.object, {});
       }, 0},
  });

  Object* array = makeIntrinsic(v, Intrinsic::ArrayIteratorPrototype, p);
  defineFunctions(v, array, {{"next", [](VM& vm, Args& args) -> Value {
    TRY(auto* it, thisAs<ArrayIterator>(vm, args, "an array iterator"));
    Value item;
    const bool found = it->step(vm, item);
    if (vm.hasException()) return {};
    return vm.iterResult(found ? item : Value(), !found);
  }, 0}});
  realm->set(Intrinsic::ArrayIteratorNext, array->get(v, v.names.next).asObject());
  defineTag(v, array, "Array Iterator");

  Object* async = makeIntrinsic(v, Intrinsic::AsyncIteratorPrototype);
  defineFunctions(v, async, {{"@@asyncIterator", [](VM&, Args& args) -> Value { return args.thisValue; }, 0}});
  Object* fromSync = makeIntrinsic(v, Intrinsic::AsyncFromSyncIteratorPrototype, async);
  defineFunctions(v, fromSync, {
      {"next", asyncNext, 1},
      {"return", [](VM& vm, Args& args) -> Value { return asyncEnd(vm, args, false); }, 1},
      {"throw", [](VM& vm, Args& args) -> Value { return asyncEnd(vm, args, true); }, 1},
  });
}

}  // namespace twb::js
