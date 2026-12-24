#include <bit>
#include <cmath>

#include "js/bigint.h"
#include "js/builtins/builtins.h"

// Map, Set, and those with weak references.
namespace twb::js {

// ---- Hash table ----

uint64_t HashTable::hash(Value v) {
  uint64_t h = v.bits();
  if (v.isString()) {
    h = v.asString()->hash();
  } else if (v.isBigInt()) {
    h = v.asBigInt()->isNegative();
    for (const uint32_t d : v.asBigInt()->digits()) h = h * 31 + d;
  } else if (v.isNumber()) {
    // Integers that came about as doubles are the same.
    const double d = v.asNumber();
    h = std::bit_cast<uint64_t>(d == 0 ? 0.0 : d != d ? std::numeric_limits<double>::quiet_NaN() : d);
  } else if (v.isObject() && v.asObject()->isWindow()) {
    h = reinterpret_cast<uintptr_t>(v.asObject()->identity());
  }
  h ^= h >> 32;
  h *= 0x9E3779B97F4A7C15ull;
  return h ^ h >> 29;
}

void HashTable::account() {
  const auto bytes = static_cast<std::ptrdiff_t>(entries.capacity() * sizeof(Entry) + buckets_.capacity() * sizeof(uint32_t));
  if (bytes == accounted_) return;
  Heap::addExternal(bytes - accounted_);
  accounted_ = bytes;
}

uint32_t HashTable::find(Value key) const {
  if (buckets_.empty()) return kNotFound;
  const size_t mask = buckets_.size() - 1;
  for (size_t i = hash(key) & mask; buckets_[i] != 0; i = (i + 1) & mask) {
    const uint32_t at = buckets_[i] - 1;
    if (!entries[at].key.isEmpty() && sameValueZero(entries[at].key, key)) return at;
  }
  return kNotFound;
}

bool HashTable::set(Value key, Value value) {
  const uint32_t at = find(key);
  if (at != kNotFound) {
    entries[at].value = value;
    return false;
  }
  if ((entries.size() + 1) * 2 > buckets_.size()) rebuild();
  entries.push_back({key, value});
  ++size;
  const size_t mask = buckets_.size() - 1;
  size_t i = hash(key) & mask;
  while (buckets_[i] != 0) i = (i + 1) & mask;
  buckets_[i] = static_cast<uint32_t>(entries.size());
  account();
  return true;
}

bool HashTable::remove(Value key) {
  const uint32_t at = find(key);
  if (at == kNotFound) return false;
  entries[at] = {Value::empty(), Value()};
  --size;
  return true;
}

void HashTable::clear() {
  auto next = std::make_shared<Generation>();
  generation_->isCleared = true;
  generation_->next = next;
  generation_ = next;
  entries.clear();
  buckets_.clear();
  size = 0;
}

void HashTable::rebuild() {
  if (size < entries.size()) {
    auto next = std::make_shared<Generation>();
    uint32_t kept = 0;
    for (uint32_t i = 0; i < entries.size(); ++i) {
      if (entries[i].key.isEmpty()) {
        generation_->removed.push_back(i);
      } else {
        entries[kept++] = entries[i];
      }
    }
    entries.resize(kept);
    // Nobody who holds it: no need to remember.
    generation_->next = next;
    generation_ = next;
  }
  buckets_.assign(std::bit_ceil(std::max<size_t>(8, (entries.size() + 1) * 4)), 0);
  const size_t mask = buckets_.size() - 1;
  for (uint32_t at = 0; at < entries.size(); ++at) {
    size_t i = hash(entries[at].key) & mask;
    while (buckets_[i] != 0) i = (i + 1) & mask;
    buckets_[i] = at + 1;
  }
}

const HashTable::Entry* HashTable::next(Position& p) const {
  while (p.generation != generation_) {
    if (p.generation->isCleared) {
      p.index = 0;
    } else {
      const auto& gone = p.generation->removed;
      p.index -= static_cast<uint32_t>(std::lower_bound(gone.begin(), gone.end(), p.index) - gone.begin());
    }
    p.generation = p.generation->next;
  }
  while (p.index < entries.size()) {
    const Entry& e = entries[p.index++];
    if (!e.key.isEmpty()) return &e;
  }
  return nullptr;
}

void HashTable::trace(Tracer& t) const {
  for (const Entry& e : entries) {
    t.visit(e.key);
    t.visit(e.value);
  }
}

namespace {

// ---- Map and Set ----

Value canonical(Value key) { return key.isDouble() && key.asDouble() == 0 ? Value(0) : key; }

class MapIterator final : public Object {
 public:
  static constexpr ObjectClass kClass = ObjectClass::MapIterator;
  enum Kind : uint8_t { Keys, Values, Entries };
  MapIterator(Shape* shape, MapObject* m, Kind k) : Object(shape, kClass), map(m), kind(k), position(m->table.begin()) {
    isSet = m->objectClass() == ObjectClass::Set;
  }
  void trace(Tracer& t) override {
    Object::trace(t);
    t.visit(map);
  }
  MapObject* map;  // null after the end
  const Kind kind;
  bool isSet;
  HashTable::Position position;
};

template <ObjectClass C>
MapObject* thisMap(VM& vm, const Args& args) {
  if (args.thisValue.isObject() && args.thisValue.asObject()->objectClass() == C) return static_cast<MapObject*>(args.thisValue.asObject());
  return vm.throwTypeError(C == ObjectClass::Map ? "'this' is not a Map" : "'this' is not a Set");
}

template <ObjectClass C, MapIterator::Kind K>
Value iterator(VM& vm, Args& args) {
  TRY(MapObject* m, thisMap<C>(vm, args));
  const Intrinsic p = C == ObjectClass::Map ? Intrinsic::MapIteratorPrototype : Intrinsic::SetIteratorPrototype;
  return vm.heap().make<MapIterator>(vm.rootShape(vm.intrinsic(p)), m, K);
}

template <bool IsSet>
Value iteratorNextOf(VM& vm, Args& args) {
  TRY(auto* it, thisAs<MapIterator>(vm, args, IsSet ? "a Set iterator" : "a Map iterator"));
  if (it->isSet != IsSet) return vm.throwTypeError("the iterator is for something else");
  const HashTable::Entry* e = it->map ? it->map->table.next(it->position) : nullptr;
  if (!e) {
    it->map = nullptr;
    return vm.iterResult(Value(), true);
  }
  const Value k = e->key, value = IsSet ? e->key : e->value;
  return vm.iterResult(it->kind == MapIterator::Keys     ? k
                       : it->kind == MapIterator::Values ? value
                                                         : Value(vm.arrayFrom({k, value})), false);
}

// Fills a new collection by its own `add` or `set` method.
bool fill(VM& vm, Object* o, Value items, bool isMap) {
  if (items.isNullish()) return true;
  TRY(const Value adder, o->get(vm, isMap ? vm.names.set : vm.names.add));
  if (!isCallable(adder)) return vm.throwTypeError("there is no function to add entries with");
  return iterate(vm, items, [&](Value item) -> bool {
    if (!isMap) {
      TRY_VOID(call(vm, adder, o, {item}));
      return true;
    }
    if (!item.isObject()) return vm.throwTypeError("an entry is not an object");
    TRY(const Value k, item.asObject()->get(vm, PropertyKey(0u)));
    TRY(const Value value, item.asObject()->get(vm, PropertyKey(1u)));
    TRY_VOID(call(vm, adder, o, {k, value}));
    return true;
  });
}

template <ObjectClass C>
Value constructMap(VM& vm, Args& args) {
  constexpr bool kIsMap = C == ObjectClass::Map;
  if (!args.isConstruct()) return vm.throwTypeError(kIsMap ? "Map needs 'new'" : "Set needs 'new'");
  TRY(Shape* shape, shapeForNew(vm, args, kIsMap ? Intrinsic::MapPrototype : Intrinsic::SetPrototype));
  auto* m = vm.heap().make<MapObject>(shape, C);
  TRY_VOID(fill(vm, m, args[0], kIsMap));
  return m;
}

template <ObjectClass C>
Value forEach(VM& vm, Args& args) {
  TRY(MapObject* m, thisMap<C>(vm, args));
  if (!isCallable(args[0])) return vm.throwTypeError(describe(args[0]) + " is not a function");
  HashTable::Position p = m->table.begin();
  while (const HashTable::Entry* e = m->table.next(p)) {
    const Value k = e->key, value = C == ObjectClass::Map ? e->value : e->key;
    TRY_VOID(call(vm, args[0], args[1], {value, k, m}));
  }
  return {};
}

template <ObjectClass C>
Value sizeOf(VM& vm, Args& args) {
  TRY(const MapObject* m, thisMap<C>(vm, args));
  return Value::number(m->table.size);
}
template <ObjectClass C>
Value hasKey(VM& vm, Args& args) {
  TRY(const MapObject* m, thisMap<C>(vm, args));
  return m->table.find(args[0]) != HashTable::kNotFound;
}
template <ObjectClass C>
Value removeKey(VM& vm, Args& args) {
  TRY(MapObject* m, thisMap<C>(vm, args));
  return m->table.remove(args[0]);
}
template <ObjectClass C>
Value clearAll(VM& vm, Args& args) {
  TRY(MapObject* m, thisMap<C>(vm, args));
  m->table.clear();
  return {};
}

// ---- Operations with other sets ----

// Anything with a size, has() and keys().
struct SetRecord {
  Value object, has, keys;
  double size = 0;
};

bool setRecord(VM& vm, Value v, SetRecord& out) {
  if (!v.isObject()) return vm.throwTypeError(describe(v) + " is not like a set");
  out.object = v;
  TRY(const Value size, v.asObject()->get(vm, vm.names.size));
  TRY(const double n, toNumber(vm, size));
  if (n != n) return vm.throwTypeError("the size of the set is not a number");
  out.size = std::trunc(n) + 0.0;
  if (out.size < 0) return vm.throwRangeError("the size of the set is negative");
  TRY(out.has, v.asObject()->get(vm, vm.names.has));
  if (!isCallable(out.has)) return vm.throwTypeError("'has' is not a function");
  TRY(out.keys, v.asObject()->get(vm, vm.names.keys));
  if (!isCallable(out.keys)) return vm.throwTypeError("'keys' is not a function");
  return true;
}

bool contains(VM& vm, const SetRecord& r, Value v) {
  TRY(const Value found, call(vm, r.has, r.object, {v}));
  return toBoolean(found);
}

// Calls `f` with each key; if it returns false, that is all.
template <typename F>
bool eachKey(VM& vm, const SetRecord& r, F f) {
  TRY(const Value object, call(vm, r.keys, r.object, {}));
  if (!object.isObject()) return vm.throwTypeError("the iterator is not an object");
  TRY(Iterator it, getIteratorDirect(vm, object));
  Value v;
  while (iteratorStep(vm, it, v)) {
    if (!f(canonical(v))) {
      iteratorClose(vm, it);
      break;
    }
  }
  return !vm.hasException();
}

enum class SetOp : uint8_t { Union, Intersection, Difference, SymmetricDifference, Subset, Superset, Disjoint };

template <SetOp Op>
Value setOperation(VM& vm, Args& args) {
  TRY(MapObject* self, thisMap<ObjectClass::Set>(vm, args));
  SetRecord other;
  TRY_VOID(setRecord(vm, args[0], other));
  HashTable& mine = self->table;
  constexpr bool kIsTest = Op >= SetOp::Subset;
  auto* out = kIsTest ? nullptr : vm.heap().make<MapObject>(vm.rootShape(vm.intrinsic(Intrinsic::SetPrototype)), ObjectClass::Set);
  if (Op == SetOp::Union || Op == SetOp::Difference || Op == SetOp::SymmetricDifference) {
    for (const auto& e : mine.entries) {
      if (!e.key.isEmpty()) out->table.set(e.key, Value());
    }
  }
  // Goes through this set, as scripts may change it on the way.
  const auto eachOfMine = [&](auto f) -> bool {
    HashTable::Position p = mine.begin();
    while (const HashTable::Entry* e = mine.next(p)) {
      const Value k = e->key;
      TRY(const bool found, contains(vm, other, k));
      if (!f(k, found)) break;
    }
    return true;
  };
  bool result = true;
  switch (Op) {
    case SetOp::Union:
      TRY_VOID(eachKey(vm, other, [&](Value k) {
        out->table.set(k, Value());
        return true;
      }));
      break;
    case SetOp::Intersection:
      if (mine.size <= other.size) {
        TRY_VOID(eachOfMine([&](Value k, bool found) {
          if (found) out->table.set(k, Value());
          return true;
        }));
      } else {
        TRY_VOID(eachKey(vm, other, [&](Value k) {
          if (mine.find(k) != HashTable::kNotFound) out->table.set(k, Value());
          return true;
        }));
      }
      break;
    case SetOp::Difference:
      if (mine.size <= other.size) {
        TRY_VOID(eachOfMine([&](Value k, bool found) {
          if (found) out->table.remove(k);
          return true;
        }));
      } else {
        TRY_VOID(eachKey(vm, other, [&](Value k) {
          out->table.remove(k);
          return true;
        }));
      }
      break;
    case SetOp::SymmetricDifference:
      TRY_VOID(eachKey(vm, other, [&](Value k) {
        if (mine.find(k) != HashTable::kNotFound) {
          out->table.remove(k);
        } else {
          out->table.set(k, Value());
        }
        return true;
      }));
      break;
    case SetOp::Subset:
      if (mine.size > other.size) return false;
      TRY_VOID(eachOfMine([&](Value, bool found) { return result = found; }));
      break;
    case SetOp::Superset:
      if (mine.size < other.size) return false;
      TRY_VOID(eachKey(vm, other, [&](Value k) { return result = mine.find(k) != HashTable::kNotFound; }));
      break;
    case SetOp::Disjoint:
      if (mine.size <= other.size) {
        TRY_VOID(eachOfMine([&](Value, bool found) { return result = !found; }));
      } else {
        TRY_VOID(eachKey(vm, other, [&](Value k) { return result = mine.find(k) == HashTable::kNotFound; }));
      }
      break;
  }
  return kIsTest ? Value(result) : Value(out);
}

// ---- Weak ones ----

// What can be a key: whatever nobody can make again.
bool canBeWeak(Value v) { return v.isObject() || (v.isSymbol() && !v.asSymbol()->isRegistered()); }

class WeakMapObject final : public Object {
 public:
  WeakMapObject(Shape* shape, ObjectClass c) : Object(shape, c) {}
  void trace(Tracer& t) override {
    Object::trace(t);
    t.addEphemerons(this);
    t.visitLater(this);
  }
  // Values live as long as their keys do.
  bool traceEphemerons(Tracer& t) override {
    bool any = false;
    for (auto& [bits, entry] : entries) {
      if (!entry.isVisited && t.isMarked(Value::fromBits(bits).asCell())) {
        entry.isVisited = true;
        t.visit(entry.value);
        any = true;
      }
    }
    return any;
  }
  void afterMarking(Heap& heap) override {
    std::erase_if(entries, [&](const auto& e) { return !heap.isMarked(Value::fromBits(e.first).asCell()); });
    for (auto& [bits, entry] : entries) entry.isVisited = false;
  }
  struct Entry {
    Value value;
    bool isVisited = false;
  };
  std::unordered_map<uint64_t, Entry> entries;
};

template <ObjectClass C>
WeakMapObject* thisWeak(VM& vm, const Args& args) {
  if (args.thisValue.isObject() && args.thisValue.asObject()->objectClass() == C) return static_cast<WeakMapObject*>(args.thisValue.asObject());
  return vm.throwTypeError(C == ObjectClass::WeakMap ? "'this' is not a WeakMap" : "'this' is not a WeakSet");
}

template <ObjectClass C>
Value constructWeak(VM& vm, Args& args) {
  constexpr bool kIsMap = C == ObjectClass::WeakMap;
  if (!args.isConstruct()) return vm.throwTypeError(kIsMap ? "WeakMap needs 'new'" : "WeakSet needs 'new'");
  TRY(Shape* shape, shapeForNew(vm, args, kIsMap ? Intrinsic::WeakMapPrototype : Intrinsic::WeakSetPrototype));
  auto* m = vm.heap().make<WeakMapObject>(shape, C);
  TRY_VOID(fill(vm, m, args[0], kIsMap));
  return m;
}
template <ObjectClass C>
Value weakHas(VM& vm, Args& args) {
  TRY(const auto* m, thisWeak<C>(vm, args));
  return m->entries.contains(args[0].bits());
}
template <ObjectClass C>
Value weakDelete(VM& vm, Args& args) {
  TRY(auto* m, thisWeak<C>(vm, args));
  return m->entries.erase(args[0].bits()) > 0;
}

class WeakRefObject final : public Object {
 public:
  static constexpr ObjectClass kClass = ObjectClass::WeakRef;
  WeakRefObject(Shape* shape, Value v) : Object(shape, kClass), target(v) {}
  void trace(Tracer& t) override {
    Object::trace(t);
    t.visitLater(this);
  }
  void afterMarking(Heap& heap) override {
    if (target.isCell() && !heap.isMarked(target.asCell())) target = Value();
  }
  Value target;
};

class Registry final : public Object {
 public:
  static constexpr ObjectClass kClass = ObjectClass::FinalizationRegistry;
  Registry(Shape* shape, VM& v, Value f) : Object(shape, kClass), vm(v), cleanup(f), realm(v.realm()) {}
  void trace(Tracer& t) override {
    Object::trace(t);
    t.visit(cleanup);
    t.visit(realm);
    for (const Entry& e : entries) t.visit(e.held);
    t.visitLater(this);
  }
  void afterMarking(Heap& heap) override {
    bool any = false;
    for (Entry& e : entries) {
      if (e.token.isCell() && !heap.isMarked(e.token.asCell())) e.token = Value();
      if (!e.isDead && !heap.isMarked(e.target.asCell())) {
        e.isDead = any = true;
        e.target = Value();
      }
    }
    if (any) vm.enqueue({VM::JobKind::Native, realm, this, Value(), Value(), Value(), run});
  }
  static Value run(VM& vm, Args& args) {
    auto* self = static_cast<Registry*>(args[0].asObject());
    for (;;) {
      const auto it = std::find_if(self->entries.begin(), self->entries.end(), [](const Entry& e) { return e.isDead; });
      if (it == self->entries.end()) return {};
      const Value held = it->held;
      self->entries.erase(it);
      TRY_VOID(call(vm, self->cleanup, Value(), {held}));
    }
  }
  struct Entry {
    Value target, held, token;
    bool isDead = false;
  };
  VM& vm;
  const Value cleanup;
  Realm* const realm;
  std::vector<Entry> entries;
};

template <bool Computes, ObjectClass C>
Value getOrInsert(VM& vm, Args& args) {
  constexpr bool kIsMap = C == ObjectClass::Map;
  MapObject* m = nullptr;
  WeakMapObject* w = nullptr;
  if (kIsMap) {
    TRY(m, thisMap<ObjectClass::Map>(vm, args));
  } else {
    TRY(w, thisWeak<ObjectClass::WeakMap>(vm, args));
    if (!canBeWeak(args[0])) return vm.throwTypeError(describe(args[0]) + " cannot be the key of a WeakMap");
  }
  if (Computes && !isCallable(args[1])) return vm.throwTypeError(describe(args[1]) + " is not a function");
  const Value key = canonical(args[0]);
  if (kIsMap) {
    const uint32_t at = m->table.find(key);
    if (at != HashTable::kNotFound) return m->table.entries[at].value;
  } else if (const auto it = w->entries.find(key.bits()); it != w->entries.end()) {
    return it->second.value;
  }
  Value value = args[1];
  if (Computes) {
    TRY(value, call(vm, args[1], Value(), {key}));
  }
  if (kIsMap) {
    m->table.set(key, value);
  } else {
    w->entries[key.bits()] = {value};
  }
  return value;
}

}  // namespace

void setupCollections(VM& v) {
  Realm* const realm = v.realm();
  Object* iteratorPrototype = v.intrinsic(Intrinsic::IteratorPrototype);
  constexpr ObjectClass M = ObjectClass::Map, S = ObjectClass::Set, WM = ObjectClass::WeakMap, WS = ObjectClass::WeakSet;

  Object* map = makeIntrinsic(v, Intrinsic::MapPrototype);
  NativeFunction* c = defineConstructor(v, "Map", constructMap<M>, 0, Intrinsic::MapPrototype);
  realm->set(Intrinsic::Map, c);
  defineSpecies(v, c);
  defineFunctions(v, c, {{"groupBy", [](VM& vm, Args& args) -> Value {
    Groups groups(vm);
    TRY_VOID(groupBy(vm, args[0], args[1], false, groups));
    auto* m = vm.heap().make<MapObject>(vm.rootShape(vm.intrinsic(Intrinsic::MapPrototype)), ObjectClass::Map);
    for (size_t i = 0; i < groups.keys.size(); ++i) m->table.set(groups.keys[i], groups.arrays[i]);
    return m;
  }, 2}});
  defineFunctions(v, map, {
      {"clear", clearAll<M>, 0},
      {"delete", removeKey<M>, 1},
      {"entries", iterator<M, MapIterator::Entries>, 0},
      {"forEach", forEach<M>, 1},
      {"get", [](VM& vm, Args& args) -> Value {
         TRY(const MapObject* m, thisMap<ObjectClass::Map>(vm, args));
         const uint32_t at = m->table.find(args[0]);
         return at == HashTable::kNotFound ? Value() : m->table.entries[at].value;
       }, 1},
      {"getOrInsert", getOrInsert<false, M>, 2},
      {"getOrInsertComputed", getOrInsert<true, M>, 2},
      {"has", hasKey<M>, 1},
      {"keys", iterator<M, MapIterator::Keys>, 0},
      {"set", [](VM& vm, Args& args) -> Value {
         TRY(MapObject* m, thisMap<ObjectClass::Map>(vm, args));
         m->table.set(canonical(args[0]), args[1]);
         return m;
       }, 2},
      {"values", iterator<M, MapIterator::Values>, 0},
  });
  map->setDirect(v, v.symbols.iterator, map->get(v, v.key("entries")), kHidden);
  defineGetter(v, map, "size", sizeOf<M>);
  defineTag(v, map, "Map");
  Object* mapIterator = makeIntrinsic(v, Intrinsic::MapIteratorPrototype, iteratorPrototype);
  defineFunctions(v, mapIterator, {{"next", iteratorNextOf<false>, 0}});
  defineTag(v, mapIterator, "Map Iterator");

  Object* set = makeIntrinsic(v, Intrinsic::SetPrototype);
  c = defineConstructor(v, "Set", constructMap<S>, 0, Intrinsic::SetPrototype);
  realm->set(Intrinsic::Set, c);
  defineSpecies(v, c);
  defineFunctions(v, set, {
      {"add", [](VM& vm, Args& args) -> Value {
         TRY(MapObject* m, thisMap<ObjectClass::Set>(vm, args));
         m->table.set(canonical(args[0]), Value());
         return m;
       }, 1},
      {"clear", clearAll<S>, 0},
      {"delete", removeKey<S>, 1},
      {"difference", setOperation<SetOp::Difference>, 1},
      {"entries", iterator<S, MapIterator::Entries>, 0},
      {"forEach", forEach<S>, 1},
      {"has", hasKey<S>, 1},
      {"intersection", setOperation<SetOp::Intersection>, 1},
      {"isDisjointFrom", setOperation<SetOp::Disjoint>, 1},
      {"isSubsetOf", setOperation<SetOp::Subset>, 1},
      {"isSupersetOf", setOperation<SetOp::Superset>, 1},
      {"symmetricDifference", setOperation<SetOp::SymmetricDifference>, 1},
      {"union", setOperation<SetOp::Union>, 1},
      {"values", iterator<S, MapIterator::Values>, 0},
  });
  const Value values = set->get(v, v.key("values"));
  set->setDirect(v, v.names.keys, values, kHidden);
  set->setDirect(v, v.symbols.iterator, values, kHidden);
  defineGetter(v, set, "size", sizeOf<S>);
  defineTag(v, set, "Set");
  Object* setIterator = makeIntrinsic(v, Intrinsic::SetIteratorPrototype, iteratorPrototype);
  defineFunctions(v, setIterator, {{"next", iteratorNextOf<true>, 0}});
  defineTag(v, setIterator, "Set Iterator");

  Object* weakMap = makeIntrinsic(v, Intrinsic::WeakMapPrototype);
  defineConstructor(v, "WeakMap", constructWeak<WM>, 0, Intrinsic::WeakMapPrototype);
  defineFunctions(v, weakMap, {
      {"delete", weakDelete<WM>, 1},
      {"get", [](VM& vm, Args& args) -> Value {
         TRY(const auto* m, thisWeak<ObjectClass::WeakMap>(vm, args));
         const auto it = m->entries.find(args[0].bits());
         return it == m->entries.end() ? Value() : it->second.value;
       }, 1},
      {"getOrInsert", getOrInsert<false, WM>, 2},
      {"getOrInsertComputed", getOrInsert<true, WM>, 2},
      {"has", weakHas<WM>, 1},
      {"set", [](VM& vm, Args& args) -> Value {
         TRY(auto* m, thisWeak<ObjectClass::WeakMap>(vm, args));
         if (!canBeWeak(args[0])) return vm.throwTypeError(describe(args[0]) + " cannot be the key of a WeakMap");
         m->entries[args[0].bits()] = {args[1]};
         return m;
       }, 2},
  });
  defineTag(v, weakMap, "WeakMap");

  Object* weakSet = makeIntrinsic(v, Intrinsic::WeakSetPrototype);
  defineConstructor(v, "WeakSet", constructWeak<WS>, 0, Intrinsic::WeakSetPrototype);
  defineFunctions(v, weakSet, {
      {"add", [](VM& vm, Args& args) -> Value {
         TRY(auto* m, thisWeak<ObjectClass::WeakSet>(vm, args));
         if (!canBeWeak(args[0])) return vm.throwTypeError(describe(args[0]) + " cannot be in a WeakSet");
         m->entries[args[0].bits()] = {};
         return m;
       }, 1},
      {"delete", weakDelete<WS>, 1},
      {"has", weakHas<WS>, 1},
  });
  defineTag(v, weakSet, "WeakSet");

  Object* weakRef = makeIntrinsic(v, Intrinsic::WeakRefPrototype);
  defineConstructor(v, "WeakRef", [](VM& vm, Args& args) -> Value {
    if (!args.isConstruct()) return vm.throwTypeError("WeakRef needs 'new'");
    if (!canBeWeak(args[0])) return vm.throwTypeError(describe(args[0]) + " cannot be the target of a WeakRef");
    TRY(Shape* shape, shapeForNew(vm, args, Intrinsic::WeakRefPrototype));
    vm.keepDuringJob(args[0]);
    return vm.heap().make<WeakRefObject>(shape, args[0]);
  }, 1, Intrinsic::WeakRefPrototype);
  defineFunctions(v, weakRef, {{"deref", [](VM& vm, Args& args) -> Value {
    TRY(const auto* r, thisAs<WeakRefObject>(vm, args, "a WeakRef"));
    if (!r->target.isUndefined()) vm.keepDuringJob(r->target);
    return r->target;
  }, 0}});
  defineTag(v, weakRef, "WeakRef");

  Object* registry = makeIntrinsic(v, Intrinsic::FinalizationRegistryPrototype);
  defineConstructor(v, "FinalizationRegistry", [](VM& vm, Args& args) -> Value {
    if (!args.isConstruct()) return vm.throwTypeError("FinalizationRegistry needs 'new'");
    if (!isCallable(args[0])) return vm.throwTypeError(describe(args[0]) + " is not a function");
    TRY(Shape* shape, shapeForNew(vm, args, Intrinsic::FinalizationRegistryPrototype));
    return vm.heap().make<Registry>(shape, vm, args[0]);
  }, 1, Intrinsic::FinalizationRegistryPrototype);
  defineFunctions(v, registry, {
      {"register", [](VM& vm, Args& args) -> Value {
         TRY(auto* r, thisAs<Registry>(vm, args, "a FinalizationRegistry"));
         if (!canBeWeak(args[0])) return vm.throwTypeError(describe(args[0]) + " cannot be registered");
         if (sameValue(args[0], args[1])) return vm.throwTypeError("the target and the held value are the same");
         if (!canBeWeak(args[2]) && !args[2].isUndefined()) return vm.throwTypeError(describe(args[2]) + " cannot be a token");
         r->entries.push_back({args[0], args[1], args[2]});
         return {};
       }, 2},
      {"unregister", [](VM& vm, Args& args) -> Value {
         TRY(auto* r, thisAs<Registry>(vm, args, "a FinalizationRegistry"));
         if (!canBeWeak(args[0])) return vm.throwTypeError(describe(args[0]) + " cannot be a token");
         return std::erase_if(r->entries, [&](const Registry::Entry& e) { return e.token == args[0]; }) > 0;
       }, 1},
  });
  defineTag(v, registry, "FinalizationRegistry");
}

}  // namespace twb::js
