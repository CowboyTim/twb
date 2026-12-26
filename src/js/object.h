#pragma once

#include <map>
#include <memory>
#include <unordered_map>
#include <vector>

#include "js/heap.h"
#include "js/string.h"

namespace twb::js {

class Realm;

enum Attributes : uint8_t {
  kNone = 0,
  kWritable = 1,
  kEnumerable = 2,
  kConfigurable = 4,
  kAccessor = 8,  // the value is an Accessor
  kDefault = kWritable | kEnumerable | kConfigurable,
  kHidden = kWritable | kConfigurable,  // what most built-in properties are
};

class Accessor final : public Cell {
 public:
  Accessor(Value get, Value set) : Cell(CellKind::Accessor), getter(get), setter(set) {}
  void trace(Tracer& t) override {
    t.visit(getter);
    t.visit(setter);
  }
  Value getter, setter;  // undefined if there is none
};

struct PropertyDescriptor {
  Value value, getter, setter;
  bool hasValue = false, hasGet = false, hasSet = false;
  bool hasWritable = false, hasEnumerable = false, hasConfigurable = false;
  bool writable = false, enumerable = false, configurable = false;

  static PropertyDescriptor data(Value v, uint8_t attributes) {
    PropertyDescriptor d;
    d.value = v;
    d.hasValue = d.hasWritable = d.hasEnumerable = d.hasConfigurable = true;
    d.writable = attributes & kWritable;
    d.enumerable = attributes & kEnumerable;
    d.configurable = attributes & kConfigurable;
    return d;
  }
  // From what is stored.
  static PropertyDescriptor from(Value stored, uint8_t attributes);
  bool isAccessor() const { return hasGet || hasSet; }
  bool isData() const { return hasValue || hasWritable; }
  uint8_t attributes() const {
    return static_cast<uint8_t>((writable ? kWritable : 0) | (enumerable ? kEnumerable : 0) |
                                (configurable ? kConfigurable : 0) | (isAccessor() ? kAccessor : 0));
  }
};

// Names with attributes, in the order in which they were added. The position is
// the slot that has the value.
class PropertyTable {
 public:
  struct Entry {
    PropertyKey key;  // not valid if deleted
    uint8_t attributes = 0;
  };
  static constexpr uint32_t kNotFound = UINT32_MAX;

  uint32_t find(PropertyKey key) const;
  void add(PropertyKey key, uint8_t attributes);
  void remove(uint32_t slot);
  std::vector<Entry>& entries() { return entries_; }
  const std::vector<Entry>& entries() const { return entries_; }
  uint32_t deleted() const { return deleted_; }
  void rebuild();

 private:
  std::vector<Entry> entries_;
  std::vector<uint32_t> buckets_;  // positions + 1; 0 is free
  uint32_t deleted_ = 0;
};

// What an object looks like: its prototype and the names of its properties, but
// not their values. Objects made in the same way share one, so that code can
// remember where a property is for the next object. Objects that change a lot
// have a unique one.
class Shape final : public Cell {
 public:
  Shape(Object* prototype, bool unique) : Cell(CellKind::Shape), prototype_(prototype), isUnique_(unique) {}
  Shape(Shape* parent, PropertyKey key, uint8_t attributes)
      : Cell(CellKind::Shape), prototype_(parent->prototype_), parent_(parent), key_(key), attributes_(attributes),
        count_(parent->count_ + 1), isUnique_(false) {}

  Object* prototype() const { return prototype_; }
  uint32_t count() const { return count_; }
  bool isUnique() const { return isUnique_; }
  bool isChildOf(const Shape* s) const { return parent_ == s; }
  uint32_t find(PropertyKey key, uint8_t* attributes) const;
  PropertyTable& table() const;

  void trace(Tracer& t) override;
  void afterMarking(Heap& heap) override;

 private:
  friend class Object;
  struct TransitionHash {
    size_t operator()(const std::pair<PropertyKey, uint8_t>& t) const { return t.first.hash() * 31 + t.second; }
  };
  Object* prototype_;
  Shape* const parent_ = nullptr;
  const PropertyKey key_;
  const uint8_t attributes_ = 0;
  uint32_t count_ = 0;  // of slots
  const bool isUnique_;

 public:
  // Someone relies on its slots, or on it not having some property. It must not
  // change in a way that breaks that.
  bool isCached = false, isAbsenceCached = false;

 private:
  mutable std::unique_ptr<PropertyTable> table_;
  std::unordered_map<std::pair<PropertyKey, uint8_t>, Shape*, TransitionHash> transitions_;  // weak
};

struct Args {
  Value thisValue;
  Value* values = nullptr;
  uint32_t count = 0;
  Value newTarget;  // undefined unless this is a construction
  Object* callee = nullptr;

  Value operator[](size_t i) const { return i < count ? values[i] : Value(); }
  bool isConstruct() const { return !newTarget.isUndefined(); }
};

enum class ObjectClass : uint8_t {
  Ordinary, Array, Arguments, ScriptFunction, NativeFunction, BoundFunction, Error, Boolean, Number, String,
  Symbol, BigInt, Date, RegExp, Map, Set, WeakMap, WeakSet, WeakRef, FinalizationRegistry, ArrayBuffer,
  TypedArray, DataView, Promise, Proxy, Generator, AsyncGenerator, ModuleNamespace, Iterator, MapIterator,
  StringIterator, RegExpStringIterator, IteratorHelper, WrapIterator, AsyncFromSyncIterator, RawJson, Intl, Host
};

struct SparseElement {
  Value value;
  uint8_t attributes;
};

// An object. The virtual functions are the internal methods of the
// specification; those that return bool may throw, and then return false.
class Object : public Cell {
 public:
  static constexpr ObjectClass kClass = ObjectClass::Ordinary;

  explicit Object(Shape* shape, ObjectClass c = ObjectClass::Ordinary) : Cell(CellKind::Object), shape_(shape) {
    class_ = static_cast<uint8_t>(c);
  }

  virtual bool getOwnProperty(VM& vm, PropertyKey key, PropertyDescriptor& out);
  virtual bool defineOwnProperty(VM& vm, PropertyKey key, const PropertyDescriptor& d);
  virtual bool hasProperty(VM& vm, PropertyKey key);
  virtual Value get(VM& vm, PropertyKey key, Value receiver);
  virtual bool set(VM& vm, PropertyKey key, Value value, Value receiver);
  virtual bool deleteProperty(VM& vm, PropertyKey key);
  virtual void ownKeys(VM& vm, ValueList& out);  // strings and symbols
  virtual Object* getPrototype(VM& vm);
  virtual bool setPrototype(VM& vm, Object* prototype);
  virtual bool isExtensible(VM& vm);
  virtual bool preventExtensions(VM& vm);
  // [[Call]] or, if there is a new target, [[Construct]].
  virtual Value invoke(VM& vm, Args& args);

  void trace(Tracer& t) override;

  ObjectClass objectClass() const { return static_cast<ObjectClass>(class_); }
  bool isCallable() const { return flags_ & kCallable; }
  bool isConstructor() const { return flags_ & kConstructor; }
  bool isHtmlDda() const { return flags_ & kHtmlDda; }
  // Stands for a window: a global object, or what other windows see of it.
  // Several objects are one to scripts if they have the same identity.
  bool isWindow() const { return flags_ & kWindow; }
  virtual const void* identity() const { return this; }
  // Does some properties in its own way, so that nothing can be remembered.
  bool isExotic() const { return flags_ & kExoticIndex; }
  void setHtmlDda() { flags_ |= kHtmlDda; }
  void setFixedPrototype() { flags_ |= kFixedPrototype; }

  Value get(VM& vm, PropertyKey key) { return get(vm, key, Value(this)); }
  // Throws if it fails.
  bool put(VM& vm, PropertyKey key, Value value);

  // Like CreateDataProperty: an own property with default attributes.
  bool createData(VM& vm, PropertyKey key, Value value) {
    return defineOwnProperty(vm, key, PropertyDescriptor::data(value, kDefault));
  }
  bool createDataOrThrow(VM& vm, PropertyKey key, Value value);
  bool defineOrThrow(VM& vm, PropertyKey key, const PropertyDescriptor& d);
  bool deleteOrThrow(VM& vm, PropertyKey key);
  bool hasOwn(VM& vm, PropertyKey key) {
    PropertyDescriptor d;
    return getOwnProperty(vm, key, d);
  }

  // ---- Without side effects, for objects that are known to be ordinary ----

  Shape* shape() const { return shape_; }
  Object* prototype() const { return shape_->prototype(); }
  Value* slots() { return slots_.begin(); }
  Value& slot(uint32_t i) { return slots_[i]; }
  // Sets an own property, also a private one, whether or not it is there already.
  void setDirect(VM& vm, PropertyKey key, Value value, uint8_t attributes = kDefault);
  // The stored value, which may be an Accessor. Returns false if there is none.
  bool getDirect(PropertyKey key, Value& value, uint8_t& attributes) const;
  // Follows the prototypes, as long as they are ordinary.
  bool isFlagExtensible() const { return !(flags_ & kNotExtensible); }

  ValueArray& elements() { return elements_; }
  const ValueArray& elements() const { return elements_; }
  bool hasSparse() const { return sparse_ != nullptr; }
  // No indices of its own, dense or otherwise.
  bool hasNoElements() const { return elements_.empty() && !sparse_; }
  // Private names and what is defined in advance do not count.
  static void ordinaryOwnKeys(VM& vm, const Object& o, ValueList& out);

  // For the code that remembers shapes.
  uint32_t findSlot(PropertyKey key, uint8_t* attributes) const { return shape_->find(key, attributes); }
  void addSlot(VM& vm, Shape* next, Value value);
  void addSlotOnly(Shape* next, Value value) {
    shape_ = next;
    slots_.push(value);
  }

  bool ordinarySetWithOwn(VM& vm, PropertyKey key, Value value, Value receiver, bool isFound,
                          const PropertyDescriptor& own);

 protected:
  static constexpr uint8_t kCallable = 1, kConstructor = 2, kNotExtensible = 4, kIsPrototype = 8, kHtmlDda = 16,
                           kExoticIndex = 32,  // the subclass handles some properties itself
                           kFixedPrototype = 64, kWindow = 128;

  void addProperty(VM& vm, PropertyKey key, Value value, uint8_t attributes);
  void changeProperty(VM& vm, uint32_t slot, Value value, uint8_t attributes);
  void removeProperty(VM& vm, uint32_t slot);
  bool setElement(VM& vm, uint32_t index, Value value, uint8_t attributes);
  void makeSparse();
  bool isFarOut(uint32_t index) const;
  Shape* uniqueShape(VM& vm, Object* prototype) const;  // a copy of the current one

  friend class VM;
  Shape* shape_;
  ValueArray slots_;
  ValueArray elements_;  // with default attributes, from index 0
  // Instead of `elements_`, if they are far apart or have other attributes.
  std::unique_ptr<std::map<uint32_t, SparseElement>> sparse_;
};

// Whether the change is allowed, by ValidateAndApplyPropertyDescriptor. With
// `current` null, the property does not exist.
bool isCompatibleChange(bool isExtensible, const PropertyDescriptor& d, const PropertyDescriptor* current);
// `current` with the fields that `d` has.
PropertyDescriptor merged(const PropertyDescriptor& current, const PropertyDescriptor& d);

template <typename T>
bool is(const Object* o) { return o->objectClass() == T::kClass; }
template <typename T>
bool is(Value v) { return v.isObject() && is<T>(v.asObject()); }
// Null if it is something else.
template <typename T>
T* as(Value v) { return is<T>(v) ? static_cast<T*>(v.asObject()) : nullptr; }

class GlobalObject final : public Object {
 public:
  GlobalObject(Shape* shape, Realm* r) : Object(shape), realm(r) { flags_ |= kWindow; }
  const void* identity() const override { return window ? window : this; }
  void trace(Tracer& t) override;
  Realm* const realm;
  const void* window = nullptr;  // set by the host
};

class Array final : public Object {
 public:
  static constexpr ObjectClass kClass = ObjectClass::Array;
  explicit Array(Shape* shape) : Object(shape, kClass) {}

  uint32_t length() const { return length_; }
  bool isLengthWritable() const { return isLengthWritable_; }
  // With all elements in `elements()`, and nothing special about them.
  bool isDense() const { return !sparse_ && elements_.size() == length_; }
  // For those that are dense and extensible.
  void push(Value v) {
    elements_.push(v);
    ++length_;
  }
  // Returns false if some elements cannot be deleted.
  bool setLength(VM& vm, uint32_t length);
  // Only for arrays that are filled in by native code.
  void setLengthDirect(uint32_t length) { length_ = length; }

  bool getOwnProperty(VM& vm, PropertyKey key, PropertyDescriptor& out) override;
  bool defineOwnProperty(VM& vm, PropertyKey key, const PropertyDescriptor& d) override;
  Value get(VM& vm, PropertyKey key, Value receiver) override;
  bool set(VM& vm, PropertyKey key, Value value, Value receiver) override;
  bool deleteProperty(VM& vm, PropertyKey key) override;
  void ownKeys(VM& vm, ValueList& out) override;
  using Object::get;

 private:
  uint32_t length_ = 0;
  bool isLengthWritable_ = true;
};

// An object that stands for a primitive, or has one value of its own.
class PrimitiveObject final : public Object {
 public:
  PrimitiveObject(Shape* shape, ObjectClass c, Value v) : Object(shape, c), value(v) {
    if (c == ObjectClass::String) flags_ |= kExoticIndex;
  }
  void trace(Tracer& t) override {
    Object::trace(t);
    t.visit(value);
  }
  bool getOwnProperty(VM& vm, PropertyKey key, PropertyDescriptor& out) override;
  bool defineOwnProperty(VM& vm, PropertyKey key, const PropertyDescriptor& d) override;
  bool deleteProperty(VM& vm, PropertyKey key) override;
  void ownKeys(VM& vm, ValueList& out) override;
  Value value;

 private:
  bool getStringProperty(VM& vm, PropertyKey key, PropertyDescriptor& out) const;
};

}  // namespace twb::js
