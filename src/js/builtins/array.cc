#include <cmath>

#include "js/builtins/builtins.h"

namespace twb::js {
namespace {

constexpr double kMaxLength = 9007199254740991.0;  // of array-likes

struct Target {
  Object* object = nullptr;
  double length = 0;
};

Target target(VM& vm, const Args& args) {
  TRY(Object* o, toObject(vm, args.thisValue));
  TRY(const double n, lengthOf(vm, o));
  return {o, n};
}

Value at(VM& vm, Object* o, double i) { return o->get(vm, keyFromNumber(vm, i)); }
bool has(VM& vm, Object* o, double i) { return o->hasProperty(vm, keyFromNumber(vm, i)); }
bool put(VM& vm, Object* o, double i, Value v) { return o->put(vm, keyFromNumber(vm, i), v); }
bool remove(VM& vm, Object* o, double i) { return o->deleteOrThrow(vm, keyFromNumber(vm, i)); }
bool create(VM& vm, Object* o, double i, Value v) { return o->createDataOrThrow(vm, keyFromNumber(vm, i), v); }
bool putLength(VM& vm, Object* o, double n) { return o->put(vm, vm.names.length, Value::number(n)); }

// Null unless the elements can be used directly: nothing that scripts have done
// to this array or the prototypes makes a difference.
Array* plain(VM& vm, Object* o) {
  auto* a = as<Array>(o);
  return a && a->isDense() && a->isFlagExtensible() && a->isLengthWritable() && vm.realm()->arePrototypesPlain(a) ? a : nullptr;
}

bool checkFunction(VM& vm, Value f) { return isCallable(f) || vm.throwTypeError(describe(f) + " is not a function"); }

Array* newArray(VM& vm, double length) {
  if (length > 4294967295.0) return vm.throwRangeError("invalid array length");
  return vm.array(static_cast<uint32_t>(length));
}

Object* speciesCreate(VM& vm, Object* original, double length) {
  TRY(const bool array, isArray(vm, original));
  if (!array) return newArray(vm, length);
  TRY(Value c, original->get(vm, vm.names.constructor));
  if (isConstructor(c)) {
    TRY(const Realm* r, functionRealm(vm, c.asObject()));
    if (r != vm.realm() && c == Value(r->get(Intrinsic::Array))) c = Value();
  }
  if (c.isObject()) {
    TRY(c, c.asObject()->get(vm, vm.symbols.species));
    if (c.isNull()) c = Value();
  }
  if (c.isUndefined() || c == Value(vm.intrinsic(Intrinsic::Array))) return newArray(vm, length);
  if (!isConstructor(c)) return vm.throwTypeError("the species is not a constructor");
  TRY(const Value v, construct(vm, c, {Value::number(length)}));
  return v.asObject();
}

Value constructArray(VM& vm, Args& args) {
  if (!args.isConstruct()) args.newTarget = args.callee;
  TRY(Shape* shape, shapeForNew(vm, args, Intrinsic::ArrayPrototype));
  auto* a = vm.heap().make<Array>(shape);
  if (args.count == 1 && args[0].isNumber()) {
    const double n = args[0].asNumber();
    if (n < 0 || n > 4294967295.0 || n != std::trunc(n)) return vm.throwRangeError("invalid array length");
    a->setLengthDirect(static_cast<uint32_t>(n));
    return a;
  }
  for (uint32_t i = 0; i < args.count; ++i) a->push(args[i]);
  return a;
}

Value newFrom(VM& vm, Value c, double length, bool passLength) {
  if (!isConstructor(c)) return newArray(vm, length);
  return passLength ? construct(vm, c, {Value::number(length)}) : construct(vm, c, {});
}

Value arrayFrom(VM& vm, Args& args) {
  const Value mapper = args[1];
  if (!mapper.isUndefined()) {
    TRY_VOID(checkFunction(vm, mapper));
  }
  const auto map = [&](Value v, double k) { return mapper.isUndefined() ? v : call(vm, mapper, args[2], {v, Value::number(k)}); };
  TRY(const Value method, getMethod(vm, args[0], vm.symbols.iterator));
  if (!method.isUndefined()) {
    TRY(const Value out, newFrom(vm, args.thisValue, 0, false));
    TRY(Iterator it, getIteratorFrom(vm, args[0], method));
    Value v;
    double k = 0;
    while (iteratorStep(vm, it, v)) {
      v = map(v, k);
      if (!vm.hasException()) create(vm, out.asObject(), k, v);
      if (!vm.hasException()) vm.checkLimits();
      if (vm.hasException()) {
        iteratorClose(vm, it);
        return {};
      }
      ++k;
    }
    if (vm.hasException()) return {};
    TRY_VOID(putLength(vm, out.asObject(), k));
    return out;
  }
  TRY(Object* from, toObject(vm, args[0]));
  TRY(const double n, lengthOf(vm, from));
  TRY(const Value out, newFrom(vm, args.thisValue, n, true));
  for (double k = 0; k < n; ++k) {
    TRY(Value v, at(vm, from, k));
    TRY(v, map(v, k));
    TRY_VOID(create(vm, out.asObject(), k, v));
  }
  TRY_VOID(putLength(vm, out.asObject(), n));
  return out;
}

// Array.fromAsync() in terms of an async function. All it calls is passed in, as
// scripts can change everything else.
constexpr char kFromAsync[] = R"((async function(C, items, mapper, thisArg, call, open, create, finish, make, closer, check) {
  "use strict";
  const isMapping = mapper !== undefined;
  if (isMapping) check(mapper, 0);
  const it = open(items);
  if (it) {
    const iterator = it.object, next = it.next;
    const out = make(C);
    let k = 0;
    for (;;) {
      const result = await call(next, iterator);
      check(result, 1);
      if (result.done) return finish(out, k);
      let value = result.value;
      try {
        if (isMapping) value = await call(mapper, thisArg, value, k);
        create(out, k, value);
      } catch (e) {
        try {
          const f = closer(iterator);
          if (f) await call(f, iterator);
        } catch {}
        throw e;
      }
      ++k;
    }
  }
  const list = check(items, 2), length = check(list, 3), out = make(C, length);
  for (let k = 0; k < length; ++k) {
    let value = await list[k];
    if (isMapping) value = await call(mapper, thisArg, value, k);
    create(out, k, value);
  }
  return finish(out, length);
}))";

// What it calls, in the order of its parameters.
constexpr NativeCode kHelpers[] = {
    // call
    [](VM& vm, Args& args) -> Value { return call(vm, args[0], args[1], args.values + 2, args.count > 2 ? args.count - 2 : 0); },
    // open
    [](VM& vm, Args& args) -> Value {
      TRY(const Value async, getMethod(vm, args[0], vm.symbols.asyncIterator));
      Iterator it;
      if (!async.isUndefined()) {
        TRY(it, getIteratorFrom(vm, args[0], async));
      } else {
        TRY(const Value sync, getMethod(vm, args[0], vm.symbols.iterator));
        if (sync.isUndefined()) return {};
        TRY(it, getIteratorFrom(vm, args[0], sync));
        TRY(it, getIteratorDirect(vm, asyncFromSyncIterator(vm, it)));
      }
      Object* o = vm.objectWith(nullptr);
      o->setDirect(vm, vm.key("object"), it.object);
      o->setDirect(vm, vm.names.next, it.next);
      return o;
    },
    // create
    [](VM& vm, Args& args) -> Value { return create(vm, args[0].asObject(), args[1].asNumber(), args[2]); },
    // finish
    [](VM& vm, Args& args) -> Value {
      TRY_VOID(putLength(vm, args[0].asObject(), args[1].asNumber()));
      return args[0];
    },
    // make
    [](VM& vm, Args& args) -> Value { return newFrom(vm, args[0], args.count > 1 ? args[1].asNumber() : 0, args.count > 1); },
    // closer
    [](VM& vm, Args& args) -> Value { return getMethod(vm, args[0], vm.names.return_); },
    // check
    [](VM& vm, Args& args) -> Value {
      switch (args[1].asInt()) {
        case 0: return checkFunction(vm, args[0]);
        case 1: return args[0].isObject() ? Value() : vm.throwTypeError("the result of an iterator is not an object");
        case 2: return toObject(vm, args[0]);
        default: return Value::number(lengthOf(vm, args[0].asObject()));
      }
    },
};

Value fromAsync(VM& vm, Args& args) {
  auto* self = static_cast<NativeFunction*>(args.callee);
  if (self->data[0].isUndefined()) {
    TRY(const Value f, vm.runScriptUtf8(kFromAsync, "Array.fromAsync"));
    self->data[0] = f;
  }
  Value values[4 + std::size(kHelpers)] = {args.thisValue, args[0], args[1], args[2]};
  for (size_t i = 0; i < std::size(kHelpers); ++i) values[4 + i] = makeNative(vm, kHelpers[i], vm.names.empty, 0);
  return call(vm, self->data[0], Value(), values, std::size(values));
}

// ---- Searching ----

template <bool IsLast, bool WantsIndex>
Value find(VM& vm, Args& args) {
  TRY(const Target t, target(vm, args));
  TRY_VOID(checkFunction(vm, args[0]));
  for (double i = 0; i < t.length; ++i) {
    const double k = IsLast ? t.length - 1 - i : i;
    TRY(const Value v, at(vm, t.object, k));
    TRY(const Value found, call(vm, args[0], args[1], {v, Value::number(k), t.object}));
    if (toBoolean(found)) return WantsIndex ? Value::number(k) : v;
  }
  return WantsIndex ? Value(-1) : Value();
}

enum class Loop : uint8_t { ForEach, Map, Filter, Some, Every };

template <Loop L>
Value loop(VM& vm, Args& args) {
  TRY(const Target t, target(vm, args));
  TRY_VOID(checkFunction(vm, args[0]));
  Object* out = nullptr;
  if (L == Loop::Map || L == Loop::Filter) {
    TRY(out, speciesCreate(vm, t.object, L == Loop::Map ? t.length : 0));
  }
  double to = 0;
  for (double k = 0; k < t.length; ++k) {
    TRY(const bool found, has(vm, t.object, k));
    if (!found) {
      if (!vm.checkLimits()) return {};
      continue;
    }
    TRY(const Value v, at(vm, t.object, k));
    TRY(const Value result, call(vm, args[0], args[1], {v, Value::number(k), t.object}));
    if (L == Loop::Map) {
      TRY_VOID(create(vm, out, k, result));
    } else if (L == Loop::Filter) {
      if (toBoolean(result)) {
        TRY_VOID(create(vm, out, to++, v));
      }
    } else if (L == Loop::Some) {
      if (toBoolean(result)) return true;
    } else if (L == Loop::Every) {
      if (!toBoolean(result)) return false;
    }
  }
  if (out) return out;
  return L == Loop::ForEach ? Value() : Value(L == Loop::Every);
}

template <bool IsRight>
Value reduce(VM& vm, Args& args) {
  TRY(const Target t, target(vm, args));
  TRY_VOID(checkFunction(vm, args[0]));
  Value result = args[1];
  bool hasResult = args.count > 1;
  for (double i = 0; i < t.length; ++i) {
    const double k = IsRight ? t.length - 1 - i : i;
    TRY(const bool found, has(vm, t.object, k));
    if (!found) {
      if (!vm.checkLimits()) return {};
      continue;
    }
    TRY(const Value v, at(vm, t.object, k));
    if (!hasResult) {
      result = v;
      hasResult = true;
      continue;
    }
    TRY(result, call(vm, args[0], Value(), {result, v, Value::number(k), t.object}));
  }
  if (!hasResult) return vm.throwTypeError("there is nothing to start with");
  return result;
}

Value indexOf(VM& vm, Args& args) {
  TRY(const Target t, target(vm, args));
  if (t.length == 0) return -1;
  TRY(const double from, toRelativeIndex(vm, args[1], t.length, 0));
  if (const Array* a = plain(vm, t.object)) {
    for (auto i = static_cast<uint32_t>(from); i < a->length(); ++i) {
      const Value v = a->elements()[i];
      if (!v.isEmpty() && strictEquals(v, args[0])) return Value::number(i);
    }
    return -1;
  }
  for (double k = from; k < t.length; ++k) {
    TRY(const bool found, has(vm, t.object, k));
    if (!found) {
      if (!vm.checkLimits()) return {};
      continue;
    }
    TRY(const Value v, at(vm, t.object, k));
    if (strictEquals(v, args[0])) return Value::number(k);
  }
  return -1;
}

Value lastIndexOf(VM& vm, Args& args) {
  TRY(const Target t, target(vm, args));
  if (t.length == 0) return -1;
  double from = t.length - 1;
  if (args.count > 1) {
    TRY(const double n, toIntegerOrInfinity(vm, args[1]));
    from = n < 0 ? t.length + n : std::min(n, t.length - 1);
  }
  for (double k = from; k >= 0; --k) {
    TRY(const bool found, has(vm, t.object, k));
    if (!found) {
      if (!vm.checkLimits()) return {};
      continue;
    }
    TRY(const Value v, at(vm, t.object, k));
    if (strictEquals(v, args[0])) return Value::number(k);
  }
  return -1;
}

Value includes(VM& vm, Args& args) {
  TRY(const Target t, target(vm, args));
  if (t.length == 0) return false;
  TRY(const double from, toRelativeIndex(vm, args[1], t.length, 0));
  for (double k = from; k < t.length; ++k) {
    TRY(const Value v, at(vm, t.object, k));
    if (sameValueZero(v, args[0])) return true;
  }
  return false;
}

// ---- Adding and removing ----

Value push(VM& vm, Args& args) {
  if (args.thisValue.isObject()) {
    if (Array* a = plain(vm, args.thisValue.asObject()); a && a->length() < 0xFFFFFFFFu - args.count) {
      for (uint32_t i = 0; i < args.count; ++i) a->push(args[i]);
      return Value::number(a->length());
    }
  }
  TRY(const Target t, target(vm, args));
  if (t.length + args.count > kMaxLength) return vm.throwTypeError("the array would be too long");
  for (uint32_t i = 0; i < args.count; ++i) {
    TRY_VOID(put(vm, t.object, t.length + i, args[i]));
  }
  TRY_VOID(putLength(vm, t.object, t.length + args.count));
  return Value::number(t.length + args.count);
}

Value pop(VM& vm, Args& args) {
  TRY(const Target t, target(vm, args));
  if (t.length == 0) {
    TRY_VOID(putLength(vm, t.object, 0));
    return {};
  }
  if (Array* a = plain(vm, t.object)) {
    const Value v = a->elements().back();
    a->setLength(vm, a->length() - 1);
    return v.isEmpty() ? Value() : v;
  }
  TRY(const Value v, at(vm, t.object, t.length - 1));
  TRY_VOID(remove(vm, t.object, t.length - 1));
  TRY_VOID(putLength(vm, t.object, t.length - 1));
  return v;
}

// Moves elements, holes included. The order allows both to overlap.
bool move(VM& vm, Object* o, double from, double to, double count) {
  const bool isForward = to < from;
  for (double i = 0; i < count; ++i) {
    const double k = isForward ? i : count - 1 - i;
    TRY(const bool found, has(vm, o, from + k));
    if (found) {
      TRY(const Value v, at(vm, o, from + k));
      TRY_VOID(put(vm, o, to + k, v));
    } else {
      TRY_VOID(remove(vm, o, to + k));
      if (!vm.checkLimits()) return false;
    }
  }
  return true;
}

Value shift(VM& vm, Args& args) {
  TRY(const Target t, target(vm, args));
  if (t.length == 0) {
    TRY_VOID(putLength(vm, t.object, 0));
    return {};
  }
  if (Array* a = plain(vm, t.object)) {
    const Value v = a->elements()[0];
    a->elements().erase(0, 1);
    a->setLengthDirect(a->length() - 1);
    return v.isEmpty() ? Value() : v;
  }
  TRY(const Value first, at(vm, t.object, 0));
  TRY_VOID(move(vm, t.object, 1, 0, t.length - 1));
  TRY_VOID(remove(vm, t.object, t.length - 1));
  TRY_VOID(putLength(vm, t.object, t.length - 1));
  return first;
}

Value unshift(VM& vm, Args& args) {
  TRY(const Target t, target(vm, args));
  const uint32_t n = args.count;
  if (Array* a = plain(vm, t.object); a && a->length() < 0xFFFFFFFFu - n) {
    a->elements().insert(0, n, Value());
    for (uint32_t i = 0; i < n; ++i) a->elements()[i] = args[i];
    a->setLengthDirect(a->length() + n);
    return Value::number(a->length());
  }
  if (n > 0) {
    if (t.length + n > kMaxLength) return vm.throwTypeError("the array would be too long");
    TRY_VOID(move(vm, t.object, 0, n, t.length));
    for (uint32_t i = 0; i < n; ++i) {
      TRY_VOID(put(vm, t.object, i, args[i]));
    }
  }
  TRY_VOID(putLength(vm, t.object, t.length + n));
  return Value::number(t.length + n);
}

Value splice(VM& vm, Args& args) {
  TRY(const Target t, target(vm, args));
  TRY(const double start, toRelativeIndex(vm, args[0], t.length, 0));
  double count = 0;
  if (args.count == 1) {
    count = t.length - start;
  } else if (args.count > 1) {
    TRY(const double n, toIntegerOrInfinity(vm, args[1]));
    count = std::clamp(n, 0.0, t.length - start);
  }
  const uint32_t added = args.count > 2 ? args.count - 2 : 0;
  if (t.length + added - count > kMaxLength) return vm.throwTypeError("the array would be too long");
  TRY(Object* out, speciesCreate(vm, t.object, count));
  Array *a = plain(vm, t.object), *b = as<Array>(out);
  if (a && b && a != b && b->length() == count && b->hasNoElements() && b->isFlagExtensible() && a->length() == t.length &&
      vm.realm()->arePrototypesPlain(b) && b->shape() == vm.realm()->arrayShape) {
    const auto s = static_cast<uint32_t>(start), c = static_cast<uint32_t>(count);
    b->setLengthDirect(0);
    for (uint32_t i = 0; i < c; ++i) b->push(a->elements()[s + i]);
    if (added > c) a->elements().insert(s, added - c, Value());
    if (added < c) a->elements().erase(s, c - added);
    for (uint32_t i = 0; i < added; ++i) a->elements()[s + i] = args[i + 2];
    a->setLengthDirect(a->length() + added - c);
    return b;
  }
  for (double k = 0; k < count; ++k) {
    TRY(const bool found, has(vm, t.object, start + k));
    if (!found) {
      if (!vm.checkLimits()) return {};
      continue;
    }
    TRY(const Value v, at(vm, t.object, start + k));
    TRY_VOID(create(vm, out, k, v));
  }
  TRY_VOID(putLength(vm, out, count));
  if (added != count) {
    TRY_VOID(move(vm, t.object, start + count, start + added, t.length - count - start));
    for (double k = t.length; k > t.length - count + added; --k) {
      TRY_VOID(remove(vm, t.object, k - 1));
      if (!vm.checkLimits()) return {};
    }
  }
  for (uint32_t i = 0; i < added; ++i) {
    TRY_VOID(put(vm, t.object, start + i, args[i + 2]));
  }
  TRY_VOID(putLength(vm, t.object, t.length - count + added));
  return out;
}

Value slice(VM& vm, Args& args) {
  TRY(const Target t, target(vm, args));
  TRY(const double from, toRelativeIndex(vm, args[0], t.length, 0));
  TRY(const double to, toRelativeIndex(vm, args[1], t.length, t.length));
  const double count = std::max(to - from, 0.0);
  TRY(Object* out, speciesCreate(vm, t.object, count));
  double n = 0;
  for (double k = from; k < to; ++k, ++n) {
    TRY(const bool found, has(vm, t.object, k));
    if (!found) {
      if (!vm.checkLimits()) return {};
      continue;
    }
    TRY(const Value v, at(vm, t.object, k));
    TRY_VOID(create(vm, out, n, v));
  }
  TRY_VOID(putLength(vm, out, n));
  return out;
}

Value concat(VM& vm, Args& args) {
  TRY(Object* o, toObject(vm, args.thisValue));
  TRY(Object* out, speciesCreate(vm, o, 0));
  double n = 0;
  for (uint32_t i = 0; i <= args.count; ++i) {
    const Value item = i == 0 ? Value(o) : args[i - 1];
    bool spreads = false;
    if (item.isObject()) {
      TRY(const Value wish, item.asObject()->get(vm, vm.symbols.isConcatSpreadable));
      if (wish.isUndefined()) {
        TRY(spreads, isArray(vm, item));
      } else {
        spreads = toBoolean(wish);
      }
    }
    if (!spreads) {
      if (n >= kMaxLength) return vm.throwTypeError("the array would be too long");
      TRY_VOID(create(vm, out, n++, item));
      continue;
    }
    TRY(const double length, lengthOf(vm, item.asObject()));
    if (n + length > kMaxLength) return vm.throwTypeError("the array would be too long");
    for (double k = 0; k < length; ++k, ++n) {
      TRY(const bool found, has(vm, item.asObject(), k));
      if (!found) {
        if (!vm.checkLimits()) return {};
        continue;
      }
      TRY(const Value v, at(vm, item.asObject(), k));
      TRY_VOID(create(vm, out, n, v));
    }
  }
  TRY_VOID(putLength(vm, out, n));
  return out;
}

double flatten(VM& vm, Object* out, Object* from, double length, double start, double depth, Value mapper, Value thisArg) {
  if (!vm.checkStack()) return 0;
  for (double k = 0; k < length; ++k) {
    TRY(const bool found, has(vm, from, k));
    if (!found) {
      if (!vm.checkLimits()) return 0;
      continue;
    }
    TRY(Value v, at(vm, from, k));
    if (!mapper.isUndefined()) {
      TRY(v, call(vm, mapper, thisArg, {v, Value::number(k), from}));
    }
    bool isNested = false;
    if (depth > 0) {
      TRY(isNested, isArray(vm, v));
    }
    if (isNested) {
      TRY(const double n, lengthOf(vm, v.asObject()));
      TRY(start, flatten(vm, out, v.asObject(), n, start, depth - 1, Value(), Value()));
    } else {
      if (start >= kMaxLength) return vm.throwTypeError("the array would be too long");
      TRY_VOID(create(vm, out, start++, v));
    }
  }
  return start;
}

// ---- Sorting ----

// Keeps the order of equal ones. The comparison may throw or make no sense.
bool sortValues(VM& vm, ValueList& list, Value comparator) {
  // Undefined ones go to the end without any questions.
  const auto middle = std::stable_partition(list.begin(), list.end(), [](Value v) { return !v.isUndefined(); });
  const auto n = static_cast<size_t>(middle - list.begin());
  ValueList strings(vm);
  std::vector<uint32_t> order(n), scratch(n);
  for (size_t i = 0; i < n; ++i) order[i] = static_cast<uint32_t>(i);
  bool areNumbers = false;
  if (comparator.isUndefined()) {
    areNumbers = std::all_of(list.begin(), middle, [](Value v) { return v.isInt() && v.asInt() >= 0 && v.asInt() < 10; });
    for (size_t i = 0; i < n && !areNumbers; ++i) {
      TRY(const Value s, Value(toString(vm, list[i])));
      strings.push(s);
    }
  }
  const auto isAfter = [&](uint32_t a, uint32_t b) -> bool {
    if (areNumbers) return list[a].asInt() > list[b].asInt();
    if (comparator.isUndefined()) return strings[a].asString()->chars().compare(strings[b].asString()->chars()) > 0;
    TRY(const Value v, call(vm, comparator, Value(), {list[a], list[b]}));
    TRY(const double d, toNumber(vm, v));
    return d > 0;
  };
  for (size_t width = 1; width < n; width *= 2) {
    for (size_t from = 0; from < n; from += 2 * width) {
      const size_t half = std::min(from + width, n), end = std::min(from + 2 * width, n);
      size_t a = from, b = half, out = from;
      while (a < half && b < end) {
        TRY(const bool swap, isAfter(order[a], order[b]));
        scratch[out++] = swap ? order[b++] : order[a++];
      }
      while (a < half) scratch[out++] = order[a++];
      while (b < end) scratch[out++] = order[b++];
    }
    std::swap(order, scratch);
    if (!vm.checkLimits()) return false;
  }
  ValueList sorted(vm);
  for (const uint32_t i : order) sorted.push(list[i]);
  std::copy(sorted.begin(), sorted.end(), list.begin());
  return true;
}

bool checkComparator(VM& vm, Value f) {
  return f.isUndefined() || isCallable(f) || vm.throwTypeError(describe(f) + " is not a function");
}

Value sort(VM& vm, Args& args) {
  TRY_VOID(checkComparator(vm, args[0]));
  TRY(const Target t, target(vm, args));
  if (t.length <= 1) return t.object;
  ValueList list(vm);
  for (double k = 0; k < t.length; ++k) {
    TRY(const bool found, has(vm, t.object, k));
    if (!found) {
      if (!vm.checkLimits()) return {};
      continue;
    }
    TRY(const Value v, at(vm, t.object, k));
    list.push(v);
  }
  TRY_VOID(sortValues(vm, list, args[0]));
  for (size_t i = 0; i < list.size(); ++i) {
    TRY_VOID(put(vm, t.object, static_cast<double>(i), list[i]));
  }
  for (double k = static_cast<double>(list.size()); k < t.length; ++k) {
    TRY_VOID(remove(vm, t.object, k));
    if (!vm.checkLimits()) return {};
  }
  return t.object;
}

// ---- Text ----

// Those that are being joined right now. An array within itself is empty.
thread_local std::vector<const Object*> joining;

// With `locale`, those are the arguments of toLocaleString().
String* join(VM& vm, Object* o, double length, String* separator, const Args* locale) {
  if (!vm.checkStack()) return nullptr;
  if (std::find(joining.begin(), joining.end(), o) != joining.end()) return vm.emptyString();
  joining.push_back(o);
  const auto run = [&]() -> String* {
    StringBuilder b;
    for (double k = 0; k < length; ++k) {
      if (k > 0) b.add(separator);
      TRY(Value v, at(vm, o, k));
      if (!v.isNullish()) {
        if (locale) {
          TRY(v, callMethod(vm, v, vm.key("toLocaleString"), {(*locale)[0], (*locale)[1]}));
        }
        TRY(const String* s, toString(vm, v));
        b.add(s);
      } else if (!vm.checkLimits()) {
        return nullptr;
      }
      if (b.size() > String::kMaxLength) break;
    }
    return b.finish(vm);
  };
  String* out = run();
  joining.pop_back();
  return out;
}

template <ArrayIterator::Kind K>
Value iterator(VM& vm, Args& args) {
  TRY(Object* o, toObject(vm, args.thisValue));
  return makeArrayIterator(vm, o, K);
}

}  // namespace

bool sortList(VM& vm, ValueList& list, Value comparator) { return sortValues(vm, list, comparator); }

void setupArray(VM& v) {
  Realm* const realm = v.realm();
  Object* p = v.intrinsic(Intrinsic::ArrayPrototype);
  NativeFunction* c = defineConstructor(v, "Array", constructArray, 1, Intrinsic::ArrayPrototype);
  realm->set(Intrinsic::Array, c);
  defineSpecies(v, c);
  defineFunctions(v, c, {
      {"from", arrayFrom, 1},
      {"fromAsync", fromAsync, 1},
      {"isArray", [](VM& vm, Args& args) -> Value { return isArray(vm, args[0]); }, 1},
      {"of", [](VM& vm, Args& args) -> Value {
         TRY(const Value out, newFrom(vm, args.thisValue, args.count, true));
         for (uint32_t i = 0; i < args.count; ++i) {
           TRY_VOID(create(vm, out.asObject(), i, args[i]));
         }
         TRY_VOID(putLength(vm, out.asObject(), args.count));
         return out;
       }, 0},
  });
  defineFunctions(v, p, {
      {"at", [](VM& vm, Args& args) -> Value {
         TRY(const Target t, target(vm, args));
         TRY(double i, toIntegerOrInfinity(vm, args[0]));
         if (i < 0) i += t.length;
         return i < 0 || i >= t.length ? Value() : at(vm, t.object, i);
       }, 1},
      {"concat", concat, 1},
      {"copyWithin", [](VM& vm, Args& args) -> Value {
         TRY(const Target t, target(vm, args));
         TRY(const double to, toRelativeIndex(vm, args[0], t.length, 0));
         TRY(const double from, toRelativeIndex(vm, args[1], t.length, 0));
         TRY(const double end, toRelativeIndex(vm, args[2], t.length, t.length));
         TRY_VOID(move(vm, t.object, from, to, std::min(end - from, t.length - to)));
         return t.object;
       }, 2},
      {"entries", iterator<ArrayIterator::Entries>, 0},
      {"every", loop<Loop::Every>, 1},
      {"fill", [](VM& vm, Args& args) -> Value {
         TRY(const Target t, target(vm, args));
         TRY(const double from, toRelativeIndex(vm, args[1], t.length, 0));
         TRY(const double to, toRelativeIndex(vm, args[2], t.length, t.length));
         for (double k = from; k < to; ++k) {
           TRY_VOID(put(vm, t.object, k, args[0]));
           if (!vm.checkLimits()) return {};
         }
         return t.object;
       }, 1},
      {"filter", loop<Loop::Filter>, 1},
      {"find", find<false, false>, 1},
      {"findIndex", find<false, true>, 1},
      {"findLast", find<true, false>, 1},
      {"findLastIndex", find<true, true>, 1},
      {"flat", [](VM& vm, Args& args) -> Value {
         TRY(const Target t, target(vm, args));
         double depth = 1;
         if (!args[0].isUndefined()) {
           TRY(depth, toIntegerOrInfinity(vm, args[0]));
         }
         TRY(Object* out, speciesCreate(vm, t.object, 0));
         TRY_VOID(flatten(vm, out, t.object, t.length, 0, depth, Value(), Value()));
         return out;
       }, 0},
      {"flatMap", [](VM& vm, Args& args) -> Value {
         TRY(const Target t, target(vm, args));
         TRY_VOID(checkFunction(vm, args[0]));
         TRY(Object* out, speciesCreate(vm, t.object, 0));
         TRY_VOID(flatten(vm, out, t.object, t.length, 0, 1, args[0], args[1]));
         return out;
       }, 1},
      {"forEach", loop<Loop::ForEach>, 1},
      {"includes", includes, 1},
      {"indexOf", indexOf, 1},
      {"join", [](VM& vm, Args& args) -> Value {
         TRY(const Target t, target(vm, args));
         String* separator = vm.character(u',');
         if (!args[0].isUndefined()) {
           TRY(separator, toString(vm, args[0]));
         }
         TRY(const String* s, join(vm, t.object, t.length, separator, nullptr));
         return s;
       }, 1},
      {"keys", iterator<ArrayIterator::Keys>, 0},
      {"lastIndexOf", lastIndexOf, 1},
      {"map", loop<Loop::Map>, 1},
      {"pop", pop, 0},
      {"push", push, 1},
      {"reduce", reduce<false>, 1},
      {"reduceRight", reduce<true>, 1},
      {"reverse", [](VM& vm, Args& args) -> Value {
         TRY(const Target t, target(vm, args));
         if (Array* a = plain(vm, t.object)) {
           std::reverse(a->elements().begin(), a->elements().end());
           return a;
         }
         for (double low = 0; low < std::floor(t.length / 2); ++low) {
           const double high = t.length - 1 - low;
           Value a, b;
           TRY(const bool hasLow, has(vm, t.object, low));
           if (hasLow) {
             TRY(a, at(vm, t.object, low));
           }
           TRY(const bool hasHigh, has(vm, t.object, high));
           if (hasHigh) {
             TRY(b, at(vm, t.object, high));
             TRY_VOID(put(vm, t.object, low, b));
           } else if (hasLow) {
             TRY_VOID(remove(vm, t.object, low));
           }
           if (hasLow) {
             TRY_VOID(put(vm, t.object, high, a));
           } else if (hasHigh) {
             TRY_VOID(remove(vm, t.object, high));
           }
           if (!vm.checkLimits()) return {};
         }
         return t.object;
       }, 0},
      {"shift", shift, 0},
      {"slice", slice, 2},
      {"some", loop<Loop::Some>, 1},
      {"sort", sort, 1},
      {"splice", splice, 2},
      {"toLocaleString", [](VM& vm, Args& args) -> Value {
         TRY(const Target t, target(vm, args));
         TRY(const String* s, join(vm, t.object, t.length, vm.character(u','), &args));
         return s;
       }, 0},
      {"toReversed", [](VM& vm, Args& args) -> Value {
         TRY(const Target t, target(vm, args));
         TRY(Array* out, newArray(vm, t.length));
         out->setLengthDirect(0);
         for (double k = t.length - 1; k >= 0; --k) {
           TRY(const Value e, at(vm, t.object, k));
           out->push(e);
         }
         return out;
       }, 0},
      {"toSorted", [](VM& vm, Args& args) -> Value {
         TRY_VOID(checkComparator(vm, args[0]));
         TRY(const Target t, target(vm, args));
         TRY_VOID(newArray(vm, t.length));
         ValueList list(vm);
         for (double k = 0; k < t.length; ++k) {
           TRY(const Value e, at(vm, t.object, k));
           list.push(e);
         }
         TRY_VOID(sortValues(vm, list, args[0]));
         return vm.arrayFrom(list);
       }, 1},
      {"toSpliced", [](VM& vm, Args& args) -> Value {
         TRY(const Target t, target(vm, args));
         TRY(const double start, toRelativeIndex(vm, args[0], t.length, 0));
         double skip = args.count == 0 ? 0 : t.length - start;
         if (args.count > 1) {
           TRY(const double n, toIntegerOrInfinity(vm, args[1]));
           skip = std::clamp(n, 0.0, t.length - start);
         }
         const uint32_t added = args.count > 2 ? args.count - 2 : 0;
         const double length = t.length + added - skip;
         if (length > kMaxLength) return vm.throwTypeError("the array would be too long");
         TRY(Array* out, newArray(vm, length));
         out->setLengthDirect(0);
         for (double k = 0; k < t.length + added; ++k) {
           if (k >= start && k < start + added) {
             out->push(args[static_cast<size_t>(k - start) + 2]);
             continue;
           }
           const double from = k < start ? k : k - added;
           if (from >= start && from < start + skip) {
             k += skip - 1;
             continue;
           }
           TRY(const Value e, at(vm, t.object, from));
           out->push(e);
         }
         return out;
       }, 2},
      {"toString", [](VM& vm, Args& args) -> Value {
         TRY(Object* o, toObject(vm, args.thisValue));
         TRY(const Value f, o->get(vm, vm.names.join));
         return call(vm, isCallable(f) ? f : Value(vm.intrinsic(Intrinsic::ObjectToString)), o, {});
       }, 0},
      {"unshift", unshift, 1},
      {"values", iterator<ArrayIterator::Values>, 0},
      {"with", [](VM& vm, Args& args) -> Value {
         TRY(const Target t, target(vm, args));
         TRY(double i, toIntegerOrInfinity(vm, args[0]));
         if (i < 0) i += t.length;
         if (i < 0 || i >= t.length) return vm.throwRangeError("the index is out of range");
         TRY(Array* out, newArray(vm, t.length));
         out->setLengthDirect(0);
         for (double k = 0; k < t.length; ++k) {
           Value e = args[1];
           if (k != i) {
             TRY(e, at(vm, t.object, k));
           }
           out->push(e);
         }
         return out;
       }, 2},
  });
  const Value values = p->get(v, v.key("values"));
  realm->set(Intrinsic::ArrayValues, values.asObject());
  realm->set(Intrinsic::ArrayToString, p->get(v, v.names.toString).asObject());
  p->setDirect(v, v.symbols.iterator, values, kHidden);
  Object* unscopables = v.objectWith(nullptr);
  for (const char* name : {"at", "copyWithin", "entries", "fill", "find", "findIndex", "findLast", "findLastIndex", "flat",
                           "flatMap", "includes", "keys", "toReversed", "toSorted", "toSpliced", "values"}) {
    unscopables->setDirect(v, v.key(name), true);
  }
  p->setDirect(v, v.symbols.unscopables, unscopables, kConfigurable);
}

}  // namespace twb::js
