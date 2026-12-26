#pragma once

#include <map>
#include <memory>
#include <optional>
#include <span>
#include <unordered_set>
#include <vector>

#include "js/function.h"
#include "js/interpreter.h"
#include "js/object.h"
#include "js/operations.h"
#include "js/regexp.h"
#include "js/vm.h"

// The objects behind the built-in classes, and what other code needs of them.
namespace twb::js {

// ---- Setting up a realm; each file adds its part ----

void setupObject(VM& vm);
void setupFunction(VM& vm);
void setupError(VM& vm);
void setupSymbol(VM& vm);
void setupIterators(VM& vm);
void setupArray(VM& vm);
void setupString(VM& vm);
void setupNumber(VM& vm);
void setupMath(VM& vm);
void setupJson(VM& vm);
void setupCollections(VM& vm);
void setupPromise(VM& vm);
void setupGenerators(VM& vm);
void setupProxy(VM& vm);
void setupRegExp(VM& vm);
void setupDate(VM& vm);
void setupBuffers(VM& vm);
void setupGlobals(VM& vm);
void setupIntl(VM& vm);

// `this` as an object of the class, or a TypeError.
template <typename T>
T* thisAs(VM& vm, Args& args, const char* what) {
  if (T* o = as<T>(args.thisValue)) return o;
  return vm.throwTypeError(std::string("'this' is not ") + what);
}
// The prototype for a new object of a native constructor.
Shape* shapeForNew(VM& vm, Args& args, Intrinsic prototype);

// What a function made by makeClosure() has been given.
inline Value captured(const Args& args, size_t i) { return static_cast<NativeFunction*>(args.callee)->data[i]; }
// A function without a name that has some values.
NativeFunction* makeClosure(VM& vm, NativeCode code, int length, std::initializer_list<Value> data);
void defineTag(VM& vm, Object* o, const char* tag);
// The getter that returns `this`, as Symbol.species of constructors.
void defineSpecies(VM& vm, Object* constructor);
// A new ordinary object that becomes one of the intrinsics.
Object* makeIntrinsic(VM& vm, Intrinsic i, Object* prototype = nullptr);

// Groups the items by what the callback returns, as a property key or as a value.
struct Groups {
  explicit Groups(VM& vm) : keys(vm), arrays(vm) {}
  ValueList keys, arrays;
};
bool groupBy(VM& vm, Value items, Value callback, bool byProperty, Groups& out);

// Sorts as Array.prototype.sort() does. Returns false after an exception.
bool sortList(VM& vm, ValueList& list, Value comparator);

// $1, $& and so on, in the text that replaces something.
bool addSubstitution(VM& vm, StringBuilder& out, String* matched, String* s, double position, const ValueList& captures,
                     Value groups, String* text);

// ---- Proxy ----

class Proxy final : public Object {
 public:
  static constexpr ObjectClass kClass = ObjectClass::Proxy;
  Proxy(Shape* shape, Object* t, Object* h) : Object(shape, kClass), target(t), handler(h) {
    flags_ |= kExoticIndex | (t->isCallable() ? kCallable : 0) | (t->isConstructor() ? kConstructor : 0);
  }
  void trace(Tracer& t) override {
    Object::trace(t);
    t.visit(target);
    t.visit(handler);
  }
  bool getOwnProperty(VM& vm, PropertyKey key, PropertyDescriptor& out) override;
  bool defineOwnProperty(VM& vm, PropertyKey key, const PropertyDescriptor& d) override;
  bool hasProperty(VM& vm, PropertyKey key) override;
  Value get(VM& vm, PropertyKey key, Value receiver) override;
  bool set(VM& vm, PropertyKey key, Value value, Value receiver) override;
  bool deleteProperty(VM& vm, PropertyKey key) override;
  void ownKeys(VM& vm, ValueList& out) override;
  Object* getPrototype(VM& vm) override;
  bool setPrototype(VM& vm, Object* prototype) override;
  bool isExtensible(VM& vm) override;
  bool preventExtensions(VM& vm) override;
  Value invoke(VM& vm, Args& args) override;
  using Object::get;

  Object *target, *handler;  // null once it is revoked

 private:
  // The function of the handler, or undefined. Throws if revoked.
  Value trap(VM& vm, PropertyKey name);
};

// ---- Iterators ----

class ArrayIterator final : public Object {
 public:
  static constexpr ObjectClass kClass = ObjectClass::Iterator;
  enum Kind : uint8_t { Keys, Values, Entries };
  ArrayIterator(Shape* shape, Object* a, Kind k) : Object(shape, kClass), array(a), kind(k) {}
  void trace(Tracer& t) override {
    Object::trace(t);
    t.visit(array);
  }
  // Returns false at the end, or after an exception.
  bool step(VM& vm, Value& out);
  Object* array;  // null after the end
  Kind kind;
  double index = 0;
};
ArrayIterator* makeArrayIterator(VM& vm, Object* array, ArrayIterator::Kind kind);

// What for-in goes through.
class ForInIterator final : public Cell {
 public:
  explicit ForInIterator(Object* o) : Cell(CellKind::Other), object(o) {}
  void trace(Tracer& t) override {
    t.visit(object);
    t.visitAll(keys);
  }
  bool step(VM& vm, Value& out);
  Object* object;
  bool hasKeys = false;
  ValueArray keys;
  uint32_t index = 0;
  std::unordered_set<uint64_t> seen;  // kept alive by `keys`
};

// ---- Promises ----

class PromiseObject final : public Object {
 public:
  static constexpr ObjectClass kClass = ObjectClass::Promise;
  enum class State : uint8_t { Pending, Fulfilled, Rejected };
  // What to do once it is settled. Either a generator goes on, or a handler is
  // called and the result settles `promise` through resolve and reject.
  struct Reaction final : public Cell {
    Reaction() : Cell(CellKind::Other) {}
    void trace(Tracer& t) override {
      for (const Value v : {onFulfilled, onRejected, promise, resolve, reject}) t.visit(v);
      t.visit(generator);
    }
    Value onFulfilled, onRejected, promise, resolve, reject;
    Generator* generator = nullptr;
  };
  explicit PromiseObject(Shape* shape) : Object(shape, kClass) {}
  void trace(Tracer& t) override {
    Object::trace(t);
    t.visit(result);
    for (const Reaction* r : reactions) t.visit(r);
  }
  State state = State::Pending;
  bool isHandled = false;
  Value result;
  std::vector<Reaction*> reactions;
};

PromiseObject* newPromise(VM& vm);
void resolvePromise(VM& vm, PromiseObject* p, Value v);  // follows thenables
void fulfillPromise(VM& vm, PromiseObject* p, Value v);
void rejectPromise(VM& vm, PromiseObject* p, Value reason);
Object* promiseResolve(VM& vm, Value constructor, Value v);
void addReaction(VM& vm, PromiseObject* p, PromiseObject::Reaction* r);
// With native handlers, for the engine itself. `data` ends up in the functions.
void thenNative(VM& vm, PromiseObject* p, NativeCode onFulfilled, NativeCode onRejected, std::initializer_list<Value> data);
// Goes on with the generator when the value is there. May throw.
bool awaitValue(VM& vm, Generator* g, Value v);
struct Capability {
  Value promise, resolve, reject;
};
bool newCapability(VM& vm, Value constructor, Capability& out);
void runJob(VM& vm, VM::Job& job);

// ---- Generators ----

// Called when an async generator has yielded, finished or thrown.
void asyncGeneratorStopped(VM& vm, Generator* g, Value result);

// ---- Collections ----

// Keeps the order of insertion. Entries that are deleted leave a gap, so that
// iterators keep their place.
class HashTable {
 public:
  HashTable() = default;
  ~HashTable() { Heap::addExternal(-accounted_); }
  HashTable(const HashTable&) = delete;
  HashTable& operator=(const HashTable&) = delete;

  struct Entry {
    Value key, value;  // key: empty if deleted
  };
  uint32_t find(Value key) const;  // position, or kNotFound
  bool set(Value key, Value value);  // whether it is new
  bool remove(Value key);
  void clear();
  void trace(Tracer& t) const;
  static uint64_t hash(Value v);

  // When entries move together, whoever goes through them has to know which ones
  // have gone. Everyone holds the generation they know, and the table the last.
  struct Generation {
    // Not by recursion, as there may be many.
    ~Generation() {
      while (next && next.use_count() == 1) next = std::exchange(next->next, nullptr);
    }
    std::vector<uint32_t> removed;
    bool isCleared = false;
    std::shared_ptr<Generation> next;
  };
  struct Position {
    std::shared_ptr<Generation> generation;
    uint32_t index = 0;
  };
  Position begin() const { return {generation_, 0}; }
  // The entry there, and moves on. Null at the end.
  const Entry* next(Position& p) const;

  static constexpr uint32_t kNotFound = UINT32_MAX;
  std::vector<Entry> entries;
  uint32_t size = 0;

 private:
  void rebuild();
  void account();  // tells the heap how much memory this takes
  std::ptrdiff_t accounted_ = 0;
  std::vector<uint32_t> buckets_;  // positions + 1
  std::shared_ptr<Generation> generation_ = std::make_shared<Generation>();
};

class MapObject final : public Object {  // also Set, with keys only
 public:
  static constexpr ObjectClass kClass = ObjectClass::Map;
  MapObject(Shape* shape, ObjectClass c) : Object(shape, c) {}
  void trace(Tracer& t) override {
    Object::trace(t);
    table.trace(t);
  }
  HashTable table;
};

// ---- Buffers ----

// The nearest number that has only 16 bits.
double toHalf(double d);

class ArrayBuffer final : public Object {
 public:
  static constexpr ObjectClass kClass = ObjectClass::ArrayBuffer;
  explicit ArrayBuffer(Shape* shape) : Object(shape, kClass) {}
  ~ArrayBuffer() override;
  static constexpr size_t kMaxSize = size_t{1} << 32;
  // Zeroed. Throws a RangeError if there is not enough memory.
  static ArrayBuffer* make(VM& vm, Shape* shape, double size, std::optional<double> maxSize = {});

  uint8_t* data = nullptr;
  size_t size = 0, maxSize = 0;
  bool isResizable = false, isDetached = false;
  void detach();
};

enum class ElementType : uint8_t { Int8, Uint8, Uint8Clamped, Int16, Uint16, Int32, Uint32, BigInt64, BigUint64, Float16, Float32, Float64 };
constexpr size_t kElementTypes = 12;
size_t elementSize(ElementType t);

class TypedArray final : public Object {
 public:
  static constexpr ObjectClass kClass = ObjectClass::TypedArray;
  TypedArray(Shape* shape, ElementType t, ArrayBuffer* b, size_t offset, size_t length, bool tracksLength)
      : Object(shape, kClass), type(t), buffer(b), byteOffset(offset), fixedLength(length), isTracking(tracksLength) {
    flags_ |= kExoticIndex;
  }
  void trace(Tracer& t) override {
    Object::trace(t);
    t.visit(buffer);
  }
  bool isOutOfBounds() const {
    if (buffer->isDetached || byteOffset > buffer->size) return true;
    return !isTracking && byteOffset + fixedLength * elementSize(type) > buffer->size;
  }
  size_t length() const {
    if (isOutOfBounds()) return 0;
    return isTracking ? (buffer->size - byteOffset) / elementSize(type) : fixedLength;
  }
  uint8_t* data() const { return buffer->data + byteOffset; }
  Value read(VM& vm, size_t index) const;                 // must be within
  void write(size_t index, Value converted);              // after convert()
  Value convert(VM& vm, Value v) const;                   // to a number or BigInt; may throw
  bool isBigInt() const { return type == ElementType::BigInt64 || type == ElementType::BigUint64; }

  bool getOwnProperty(VM& vm, PropertyKey key, PropertyDescriptor& out) override;
  bool defineOwnProperty(VM& vm, PropertyKey key, const PropertyDescriptor& d) override;
  bool hasProperty(VM& vm, PropertyKey key) override;
  Value get(VM& vm, PropertyKey key, Value receiver) override;
  bool set(VM& vm, PropertyKey key, Value value, Value receiver) override;
  bool deleteProperty(VM& vm, PropertyKey key) override;
  void ownKeys(VM& vm, ValueList& out) override;
  bool preventExtensions(VM& vm) override;
  using Object::get;

  const ElementType type;
  ArrayBuffer* const buffer;
  const size_t byteOffset, fixedLength;
  const bool isTracking;
};

class DataView final : public Object {
 public:
  static constexpr ObjectClass kClass = ObjectClass::DataView;
  DataView(Shape* shape, ArrayBuffer* b, size_t offset, size_t length, bool tracks)
      : Object(shape, kClass), buffer(b), byteOffset(offset), fixedLength(length), isTracking(tracks) {}
  void trace(Tracer& t) override {
    Object::trace(t);
    t.visit(buffer);
  }
  bool isOutOfBounds() const {
    return buffer->isDetached || byteOffset > buffer->size || (!isTracking && byteOffset + fixedLength > buffer->size);
  }
  size_t length() const { return isTracking ? buffer->size - byteOffset : fixedLength; }
  ArrayBuffer* const buffer;
  const size_t byteOffset, fixedLength;
  const bool isTracking;
};

// The bytes of an ArrayBuffer, or those that a view of one shows. Returns false
// for anything else. Valid until a script runs.
bool bytesOf(Value v, std::span<uint8_t>& out);

// ---- Regular expressions ----

class RegExpObject final : public Object {
 public:
  static constexpr ObjectClass kClass = ObjectClass::RegExp;
  explicit RegExpObject(Shape* shape) : Object(shape, kClass) {}
  void trace(Tracer& t) override {
    Object::trace(t);
    t.visit(source);
    t.visit(flagText);
    t.visit(realm);
  }
  std::shared_ptr<const regexp::Compiled> compiled;
  uint8_t flags = 0;
  String *source = nullptr, *flagText = nullptr;
  Realm* realm = nullptr;
};
RegExpObject* makeRegExp(VM& vm, String* source, String* flags);

// ---- Others ----

// Arguments of sloppy functions, which are the parameters themselves.
class ArgumentsObject final : public Object {
 public:
  static constexpr ObjectClass kClass = ObjectClass::Arguments;
  explicit ArgumentsObject(Shape* shape) : Object(shape, kClass) {}
  void trace(Tracer& t) override {
    Object::trace(t);
    t.visit(environment);
  }
  void map(Environment* env, const std::vector<int32_t>& s, uint32_t count) {
    environment = env;
    slots.assign(s.begin(), s.begin() + std::min<std::ptrdiff_t>(count, static_cast<std::ptrdiff_t>(s.size())));
    flags_ |= kExoticIndex;
  }
  Value* mapped(PropertyKey key) const {
    if (!key.isIndex() || key.index() >= slots.size() || slots[key.index()] < 0) return nullptr;
    return &environment->slots()[slots[key.index()]];
  }
  bool getOwnProperty(VM& vm, PropertyKey key, PropertyDescriptor& out) override;
  bool defineOwnProperty(VM& vm, PropertyKey key, const PropertyDescriptor& d) override;
  Value get(VM& vm, PropertyKey key, Value receiver) override;
  bool set(VM& vm, PropertyKey key, Value value, Value receiver) override;
  bool deleteProperty(VM& vm, PropertyKey key) override;
  using Object::get;

  Environment* environment = nullptr;
  std::vector<int32_t> slots;  // -1: not connected (any more)
};
Object* makeArguments(VM& vm, const Frame& frame, Environment* env, bool isMapped);

// Runs text as a script. For a direct eval `env` is where it is called.
Value evaluate(VM& vm, Value text, bool isDirect, bool isStrictCaller, Environment* env, Value thisValue);
// A function from text, as by `new Function(a, b, body)`.
Value functionFromText(VM& vm, Args& args, bool isAsync, bool isGenerator);
Object* templateObject(VM& vm, CodeBlock* code, uint32_t constant);

}  // namespace twb::js
