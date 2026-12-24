#include "js/object.h"

#include <algorithm>

#include "base/log.h"
#include "js/operations.h"
#include "js/vm.h"

namespace twb::js {
namespace {

// More properties than this, and the object is probably used as a map.
constexpr uint32_t kMaxShared = 128;
// Holes in an array beyond this many and a few times its size are not stored.
constexpr uint32_t kMaxGap = 4096;

}  // namespace

// ---- PropertyDescriptor ----

PropertyDescriptor PropertyDescriptor::from(Value stored, uint8_t attributes) {
  if (!(attributes & kAccessor)) return data(stored, attributes);
  PropertyDescriptor d;
  const auto* a = static_cast<Accessor*>(stored.asCell());
  d.getter = a->getter;
  d.setter = a->setter;
  d.hasGet = d.hasSet = d.hasEnumerable = d.hasConfigurable = true;
  d.enumerable = attributes & kEnumerable;
  d.configurable = attributes & kConfigurable;
  return d;
}

bool isCompatibleChange(bool isExtensible, const PropertyDescriptor& d, const PropertyDescriptor* current) {
  if (!current) return isExtensible;
  if (current->configurable) return true;
  if (d.hasConfigurable && d.configurable) return false;
  if (d.hasEnumerable && d.enumerable != current->enumerable) return false;
  if (!d.isAccessor() && !d.isData()) return true;
  if (d.isAccessor() != current->isAccessor()) return false;
  if (current->isAccessor()) {
    return !(d.hasGet && d.getter != current->getter) && !(d.hasSet && d.setter != current->setter);
  }
  if (current->writable) return true;
  return !(d.hasWritable && d.writable) && !(d.hasValue && !sameValue(d.value, current->value));
}

PropertyDescriptor merged(const PropertyDescriptor& current, const PropertyDescriptor& d) {
  PropertyDescriptor out = current;
  if (d.isAccessor() && !current.isAccessor()) {
    out.hasValue = out.hasWritable = out.writable = false;
    out.value = Value();
    out.hasGet = out.hasSet = true;
  } else if (d.isData() && current.isAccessor()) {
    out.hasGet = out.hasSet = false;
    out.getter = out.setter = Value();
    out.hasValue = out.hasWritable = true;
    out.writable = false;
  }
  if (d.hasValue) out.value = d.value;
  if (d.hasGet) out.getter = d.getter;
  if (d.hasSet) out.setter = d.setter;
  if (d.hasWritable) out.writable = d.writable;
  if (d.hasEnumerable) out.enumerable = d.enumerable;
  if (d.hasConfigurable) out.configurable = d.configurable;
  return out;
}

// ---- PropertyTable ----

uint32_t PropertyTable::find(PropertyKey key) const {
  if (buckets_.empty()) {
    for (uint32_t i = 0; i < entries_.size(); ++i) {
      if (entries_[i].key == key) return i;
    }
    return kNotFound;
  }
  const size_t mask = buckets_.size() - 1;
  for (size_t b = key.hash() & mask;; b = (b + 1) & mask) {
    if (buckets_[b] == 0) return kNotFound;
    if (entries_[buckets_[b] - 1].key == key) return buckets_[b] - 1;
  }
}

void PropertyTable::add(PropertyKey key, uint8_t attributes) {
  entries_.push_back({key, attributes});
  if (entries_.size() <= 8) return;
  if (entries_.size() * 2 > buckets_.size()) return rebuild();
  const size_t mask = buckets_.size() - 1;
  size_t b = key.hash() & mask;
  while (buckets_[b] != 0) b = (b + 1) & mask;
  buckets_[b] = static_cast<uint32_t>(entries_.size());
}

void PropertyTable::rebuild() {
  if (entries_.size() <= 8) return buckets_.clear();
  size_t size = 32;
  while (size < entries_.size() * 3) size *= 2;
  buckets_.assign(size, 0);
  for (uint32_t i = 0; i < entries_.size(); ++i) {
    size_t b = entries_[i].key.hash() & (size - 1);
    while (buckets_[b] != 0) b = (b + 1) & (size - 1);
    buckets_[b] = i + 1;
  }
}

void PropertyTable::remove(uint32_t slot) {
  // It stays in the buckets, where it matches nothing.
  entries_[slot] = {};
  ++deleted_;
}

// ---- Shape ----

PropertyTable& Shape::table() const {
  if (table_) return *table_;
  // The parent rarely needs its own again.
  std::vector<const Shape*> chain;
  const Shape* s = this;
  while (s->parent_ && !s->table_) {
    chain.push_back(s);
    s = s->parent_;
  }
  table_ = s->table_ ? std::move(s->table_) : std::make_unique<PropertyTable>();
  for (auto it = chain.rbegin(); it != chain.rend(); ++it) table_->add((*it)->key_, (*it)->attributes_);
  return *table_;
}

uint32_t Shape::find(PropertyKey key, uint8_t* attributes) const {
  if (count_ == 0) return PropertyTable::kNotFound;
  const PropertyTable& t = table();
  const uint32_t slot = t.find(key);
  if (slot != PropertyTable::kNotFound && attributes) *attributes = t.entries()[slot].attributes;
  return slot;
}

void Shape::trace(Tracer& t) {
  t.visit(prototype_);
  t.visit(parent_);
  t.visit(key_.cell());
  if (table_) {
    for (const auto& e : table_->entries()) t.visit(e.key.cell());
  }
  if (!transitions_.empty()) t.visitLater(this);
}

void Shape::afterMarking(Heap& heap) {
  std::erase_if(transitions_, [&](const auto& t) { return !heap.isMarked(t.second); });
}

// ---- Object: storage ----

void Object::trace(Tracer& t) {
  t.visit(shape_);
  t.visitAll(slots_);
  t.visitAll(elements_);
  if (sparse_) {
    for (const auto& [i, e] : *sparse_) t.visit(e.value);
  }
}

Shape* Object::uniqueShape(VM& vm, Object* prototype) const {
  auto* s = vm.heap().make<Shape>(prototype, true);
  s->table_ = std::make_unique<PropertyTable>(shape_->table());
  s->count_ = shape_->count_;
  return s;
}

void Object::addProperty(VM& vm, PropertyKey key, Value value, uint8_t attributes) {
  if (flags_ & kIsPrototype) vm.prototypeChanged();
  if (shape_->isUnique()) {
    if (shape_->isAbsenceCached) shape_ = uniqueShape(vm, prototype());
  } else if (shape_->count() >= kMaxShared) {
    shape_ = uniqueShape(vm, prototype());
  }
  if (shape_->isUnique()) {
    shape_->table_->add(key, attributes);
    ++shape_->count_;
  } else {
    const auto transition = std::pair(key, attributes);
    const auto it = shape_->transitions_.find(transition);
    if (it != shape_->transitions_.end()) {
      shape_ = it->second;
    } else {
      Shape* parent = shape_;
      Shape* next = vm.heap().make<Shape>(parent, key, attributes);
      parent->transitions_.emplace(transition, next);
      // Most objects of the parent's shape are on their way to this one.
      if (parent->table_) {
        next->table_ = std::move(parent->table_);
        next->table_->add(key, attributes);
      }
      shape_ = next;
    }
  }
  slots_.push(value);
}

void Object::addSlot(VM& vm, Shape* next, Value value) {
  if (flags_ & kIsPrototype) vm.prototypeChanged();
  addSlotOnly(next, value);
}

void Object::changeProperty(VM& vm, uint32_t slot, Value value, uint8_t attributes) {
  if (shape_->table().entries()[slot].attributes != attributes) {
    if (flags_ & kIsPrototype) vm.prototypeChanged();
    if (!shape_->isUnique() || shape_->isCached) shape_ = uniqueShape(vm, prototype());
    shape_->table_->entries()[slot].attributes = attributes;
  }
  slots_[slot] = value;
}

void Object::removeProperty(VM& vm, uint32_t slot) {
  if (flags_ & kIsPrototype) vm.prototypeChanged();
  if (!shape_->isUnique() || shape_->isCached) shape_ = uniqueShape(vm, prototype());
  PropertyTable& t = *shape_->table_;
  t.remove(slot);
  slots_[slot] = Value();
  if (t.deleted() < 16 || t.deleted() * 2 < t.entries().size()) return;
  // Mostly deleted ones: moves the others together. Nobody relies on the slots.
  auto packed = std::make_unique<PropertyTable>();
  ValueArray values;
  for (uint32_t i = 0; i < t.entries().size(); ++i) {
    if (!t.entries()[i].key.isValid()) continue;
    packed->add(t.entries()[i].key, t.entries()[i].attributes);
    values.push(slots_[i]);
  }
  shape_->table_ = std::move(packed);
  shape_->count_ = values.size();
  slots_ = std::move(values);
}

void Object::setDirect(VM& vm, PropertyKey key, Value value, uint8_t attributes) {
  if (key.isIndex()) {
    setElement(vm, key.index(), value, attributes);
    return;
  }
  const uint32_t slot = shape_->find(key, nullptr);
  if (slot != PropertyTable::kNotFound) return changeProperty(vm, slot, value, attributes);
  addProperty(vm, key, value, attributes);
}

bool Object::getDirect(PropertyKey key, Value& value, uint8_t& attributes) const {
  if (!key.isIndex()) {
    const uint32_t slot = shape_->find(key, &attributes);
    if (slot == PropertyTable::kNotFound) return false;
    value = slots_[slot];
    return true;
  }
  if (sparse_) {
    const auto it = sparse_->find(key.index());
    if (it == sparse_->end()) return false;
    value = it->second.value;
    attributes = it->second.attributes;
    return true;
  }
  if (key.index() >= elements_.size() || elements_[key.index()].isEmpty()) return false;
  value = elements_[key.index()];
  attributes = kDefault;
  return true;
}

void Object::makeSparse() {
  if (sparse_) return;
  sparse_ = std::make_unique<std::map<uint32_t, SparseElement>>();
  for (uint32_t i = 0; i < elements_.size(); ++i) {
    if (!elements_[i].isEmpty()) sparse_->emplace_hint(sparse_->end(), i, SparseElement{elements_[i], kDefault});
  }
  elements_.clear();
}

// Whether an element there would leave a list that is mostly holes. Looks at all
// elements only when the list would grow a lot, so it does not happen often.
bool Object::isFarOut(uint32_t index) const {
  const size_t size = elements_.size();
  if (index <= size + kMaxGap) return false;
  if (index / 4 > size) return true;
  if (index < size + size / 2) return false;
  const auto isThere = [](const Value& v) { return !v.isEmpty(); };
  return index / 8 > std::count_if(elements_.begin(), elements_.end(), isThere);
}

bool Object::setElement(VM& vm, uint32_t index, Value value, uint8_t attributes) {
  if (flags_ & kIsPrototype) vm.prototypeChanged();
  if (!sparse_ && (attributes != kDefault || isFarOut(index))) {
    makeSparse();
  }
  if (sparse_) {
    (*sparse_)[index] = {value, attributes};
    return true;
  }
  if (index < elements_.size()) {
    elements_[index] = value;
  } else {
    if (index > elements_.size()) elements_.resize(index, Value::empty());
    elements_.push(value);
  }
  return true;
}

// ---- Object: the internal methods ----

bool Object::getOwnProperty(VM&, PropertyKey key, PropertyDescriptor& out) {
  Value v;
  uint8_t attributes = 0;
  if (!getDirect(key, v, attributes)) return false;
  out = PropertyDescriptor::from(v, attributes);
  return true;
}

bool Object::defineOwnProperty(VM& vm, PropertyKey key, const PropertyDescriptor& d) {
  PropertyDescriptor current;
  TRY(const bool exists, getOwnProperty(vm, key, current));
  if (!exists) {
    if (flags_ & kNotExtensible) return false;
    const Value stored = d.isAccessor() ? Value::cell(vm.heap().make<Accessor>(d.getter, d.setter)) : d.value;
    if (key.isIndex()) return setElement(vm, key.index(), stored, d.attributes());
    addProperty(vm, key, stored, d.attributes());
    return true;
  }
  if (!isCompatibleChange(true, d, &current)) return false;
  const PropertyDescriptor next = merged(current, d);
  const Value stored =
      next.isAccessor() ? Value::cell(vm.heap().make<Accessor>(next.getter, next.setter)) : next.value;
  if (key.isIndex()) return setElement(vm, key.index(), stored, next.attributes());
  changeProperty(vm, shape_->find(key, nullptr), stored, next.attributes());
  return true;
}

bool Object::hasProperty(VM& vm, PropertyKey key) {
  Object* o = this;
  for (;;) {
    PropertyDescriptor d;
    TRY(const bool found, o->getOwnProperty(vm, key, d));
    if (found) return true;
    TRY(o, o->getPrototype(vm));
    if (!o) return false;
    if (o->objectClass() == ObjectClass::Proxy || o->objectClass() == ObjectClass::TypedArray ||
        o->objectClass() == ObjectClass::ModuleNamespace) {
      return o->hasProperty(vm, key);
    }
  }
}

Value Object::get(VM& vm, PropertyKey key, Value receiver) {
  Value v;
  uint8_t attributes = 0;
  if (getDirect(key, v, attributes)) {
    if (!(attributes & kAccessor)) return v;
    const Value getter = static_cast<Accessor*>(v.asCell())->getter;
    return getter.isUndefined() ? Value() : call(vm, getter, receiver, {});
  }
  if (flags_ & kExoticIndex) {
    PropertyDescriptor d;
    TRY(const bool found, getOwnProperty(vm, key, d));
    if (found) return d.value;
  }
  for (Object* p = prototype(); p; p = p->prototype()) {
    if (p->flags_ & kExoticIndex || (p->objectClass() == ObjectClass::Array && key == vm.names.length)) {
      return vm.checkStack() ? p->get(vm, key, receiver) : Value();
    }
    if (!p->getDirect(key, v, attributes)) continue;
    if (!(attributes & kAccessor)) return v;
    const Value getter = static_cast<Accessor*>(v.asCell())->getter;
    return getter.isUndefined() ? Value() : call(vm, getter, receiver, {});
  }
  return {};
}

bool Object::set(VM& vm, PropertyKey key, Value value, Value receiver) {
  Value stored;
  uint8_t attributes = 0;
  if (getDirect(key, stored, attributes)) {
    if (attributes == kDefault && receiver == Value(this)) {
      if (key.isIndex()) return setElement(vm, key.index(), value, kDefault);
      slots_[shape_->find(key, nullptr)] = value;
      return true;
    }
    return ordinarySetWithOwn(vm, key, value, receiver, true, PropertyDescriptor::from(stored, attributes));
  }
  PropertyDescriptor own;
  bool found = false;
  if (flags_ & kExoticIndex) {
    TRY(found, getOwnProperty(vm, key, own));
  }
  return ordinarySetWithOwn(vm, key, value, receiver, found, own);
}

bool Object::ordinarySetWithOwn(VM& vm, PropertyKey key, Value value, Value receiver, bool isFound,
                                const PropertyDescriptor& ownProperty) {
  PropertyDescriptor own = ownProperty;
  if (!isFound) {
    if (!vm.checkStack()) return false;
    TRY(Object* parent, getPrototype(vm));
    if (parent) return parent->set(vm, key, value, receiver);
    own = PropertyDescriptor::data(Value(), kDefault);
  }
  if (own.isAccessor()) {
    if (own.setter.isUndefined()) return false;
    TRY_VOID(call(vm, own.setter, receiver, {value}));
    return true;
  }
  if (!own.writable || !receiver.isObject()) return false;
  Object* target = receiver.asObject();
  PropertyDescriptor existing;
  TRY(const bool exists, target->getOwnProperty(vm, key, existing));
  if (!exists) return target->createData(vm, key, value);
  if (existing.isAccessor() || !existing.writable) return false;
  PropertyDescriptor change;
  change.value = value;
  change.hasValue = true;
  return target->defineOwnProperty(vm, key, change);
}

bool Object::deleteProperty(VM& vm, PropertyKey key) {
  Value v;
  uint8_t attributes = 0;
  if (!getDirect(key, v, attributes)) return true;
  if (!(attributes & kConfigurable)) return false;
  if (!key.isIndex()) {
    removeProperty(vm, shape_->find(key, nullptr));
  } else if (sparse_) {
    sparse_->erase(key.index());
  } else {
    elements_[key.index()] = Value::empty();
  }
  return true;
}

void Object::ordinaryOwnKeys(VM& vm, const Object& o, ValueList& out) {
  for (uint32_t i = 0; i < o.elements_.size(); ++i) {
    if (!o.elements_[i].isEmpty()) out.push(PropertyKey(i).toValue(vm));
  }
  if (o.sparse_) {
    for (const auto& [i, e] : *o.sparse_) out.push(PropertyKey(i).toValue(vm));
  }
  if (o.shape_->count() == 0) return;
  const auto& entries = o.shape_->table().entries();
  for (const auto& e : entries) {
    if (e.key.isValid() && e.key.isString()) out.push(e.key.string());
  }
  for (const auto& e : entries) {
    if (e.key.isValid() && e.key.isSymbol() && !e.key.isPrivate()) out.push(e.key.symbol());
  }
}

void Object::ownKeys(VM& vm, ValueList& out) { ordinaryOwnKeys(vm, *this, out); }

Object* Object::getPrototype(VM&) { return prototype(); }

bool Object::setPrototype(VM& vm, Object* p) {
  if (p == prototype()) return true;
  if (flags_ & (kNotExtensible | kFixedPrototype)) return false;
  for (Object* o = p; o; o = o->prototype()) {
    if (o == this) return false;
    if (o->objectClass() == ObjectClass::Proxy) break;
  }
  if (p) p->flags_ |= kIsPrototype;
  if (flags_ & kIsPrototype) vm.prototypeChanged();
  shape_ = shape_->count() == 0 && !shape_->isUnique() ? vm.rootShape(p) : uniqueShape(vm, p);
  return true;
}

bool Object::isExtensible(VM&) { return !(flags_ & kNotExtensible); }

bool Object::preventExtensions(VM& vm) {
  if (flags_ & kNotExtensible) return true;
  flags_ |= kNotExtensible;
  // Code that adds properties looks at the shape only.
  shape_ = uniqueShape(vm, prototype());
  makeSparse();
  return true;
}

Value Object::invoke(VM& vm, Args&) { return vm.throwTypeError("not a function"); }

// ---- Object: shorthands ----

bool Object::put(VM& vm, PropertyKey key, Value value) {
  TRY(const bool ok, set(vm, key, value, Value(this)));
  if (!ok) vm.throwTypeError("cannot set property '" + key.toUtf8() + "'");
  return ok;
}

bool Object::createDataOrThrow(VM& vm, PropertyKey key, Value value) {
  TRY(const bool ok, createData(vm, key, value));
  if (!ok) vm.throwTypeError("cannot define property '" + key.toUtf8() + "'");
  return ok;
}

bool Object::defineOrThrow(VM& vm, PropertyKey key, const PropertyDescriptor& d) {
  TRY(const bool ok, defineOwnProperty(vm, key, d));
  if (!ok) vm.throwTypeError("cannot redefine property '" + key.toUtf8() + "'");
  return ok;
}

bool Object::deleteOrThrow(VM& vm, PropertyKey key) {
  TRY(const bool ok, deleteProperty(vm, key));
  if (!ok) vm.throwTypeError("cannot delete property '" + key.toUtf8() + "'");
  return ok;
}

// ---- Array ----

bool Array::setLength(VM&, uint32_t length) {
  if (length >= length_) {
    length_ = length;
    return true;
  }
  if (sparse_) {
    while (!sparse_->empty()) {
      const auto last = std::prev(sparse_->end());
      if (last->first < length) break;
      if (!(last->second.attributes & kConfigurable)) {
        length_ = last->first + 1;
        return false;
      }
      sparse_->erase(last);
    }
  } else if (elements_.size() > length) {
    elements_.resize(length);
  }
  length_ = length;
  return true;
}

bool Array::getOwnProperty(VM& vm, PropertyKey key, PropertyDescriptor& out) {
  if (key == vm.names.length) {
    out = PropertyDescriptor::data(Value::number(length_), isLengthWritable_ ? kWritable : kNone);
    return true;
  }
  return Object::getOwnProperty(vm, key, out);
}

bool Array::defineOwnProperty(VM& vm, PropertyKey key, const PropertyDescriptor& d) {
  if (key.isIndex()) {
    const uint32_t index = key.index();
    if (index >= length_ && !isLengthWritable_) return false;
    if (!Object::defineOwnProperty(vm, key, d)) return false;
    if (index >= length_) length_ = index + 1;
    return true;
  }
  if (key != vm.names.length) return Object::defineOwnProperty(vm, key, d);
  uint32_t length = length_;
  if (d.hasValue) {
    TRY(length, toUint32(vm, d.value));
    TRY(const double n, toNumber(vm, d.value));
    if (length != n) return vm.throwRangeError("invalid array length");
  }
  PropertyDescriptor asked = d, current;
  asked.value = Value::number(length);
  getOwnProperty(vm, key, current);
  if (!isCompatibleChange(true, asked, &current)) return false;
  const bool ok = length == length_ || setLength(vm, length);
  if (d.hasWritable && !d.writable) isLengthWritable_ = false;
  return ok;
}

Value Array::get(VM& vm, PropertyKey key, Value receiver) {
  if (key == vm.names.length) return Value::number(length_);
  return Object::get(vm, key, receiver);
}

bool Array::set(VM& vm, PropertyKey key, Value value, Value receiver) {
  if (key == vm.names.length) {
    return ordinarySetWithOwn(vm, key, value, receiver, true,
                              PropertyDescriptor::data(Value::number(length_), isLengthWritable_ ? kWritable : kNone));
  }
  return Object::set(vm, key, value, receiver);
}

bool Array::deleteProperty(VM& vm, PropertyKey key) {
  return key != vm.names.length && Object::deleteProperty(vm, key);
}

void Array::ownKeys(VM& vm, ValueList& out) {
  const size_t before = out.size();
  Object::ownKeys(vm, out);
  // Right behind the indices.
  size_t at = before + elements_.size() - static_cast<size_t>(std::count_if(elements_.begin(), elements_.end(), [](Value v) { return v.isEmpty(); }));
  if (sparse_) at += sparse_->size();
  out.vector().insert(out.vector().begin() + static_cast<std::ptrdiff_t>(at), Value(vm.names.length.string()));
}

// ---- PrimitiveObject: the characters of String objects ----

bool PrimitiveObject::getStringProperty(VM& vm, PropertyKey key, PropertyDescriptor& out) const {
  if (objectClass() != ObjectClass::String) return false;
  String* s = value.asString();
  if (key == vm.names.length) {
    out = PropertyDescriptor::data(Value::number(s->length()), kNone);
  } else if (key.isIndex() && key.index() < s->length()) {
    out = PropertyDescriptor::data(vm.character((*s)[key.index()]), kEnumerable);
  } else {
    return false;
  }
  return true;
}

bool PrimitiveObject::getOwnProperty(VM& vm, PropertyKey key, PropertyDescriptor& out) {
  return getStringProperty(vm, key, out) || Object::getOwnProperty(vm, key, out);
}

bool PrimitiveObject::defineOwnProperty(VM& vm, PropertyKey key, const PropertyDescriptor& d) {
  PropertyDescriptor current;
  if (getStringProperty(vm, key, current)) return isCompatibleChange(true, d, &current);
  return Object::defineOwnProperty(vm, key, d);
}

bool PrimitiveObject::deleteProperty(VM& vm, PropertyKey key) {
  PropertyDescriptor current;
  return !getStringProperty(vm, key, current) && Object::deleteProperty(vm, key);
}

void PrimitiveObject::ownKeys(VM& vm, ValueList& out) {
  if (objectClass() != ObjectClass::String) return Object::ownKeys(vm, out);
  const uint32_t n = value.asString()->length();
  for (uint32_t i = 0; i < n; ++i) out.push(PropertyKey(i).toValue(vm));
  const size_t before = out.size();
  Object::ownKeys(vm, out);
  // The length comes before the other names, but after all indices.
  size_t at = before;
  if (!hasNoElements()) {
    while (at < out.size() && out[at].isString() && vm.key(out[at].asString()).isIndex()) ++at;
  }
  out.vector().insert(out.vector().begin() + static_cast<std::ptrdiff_t>(at), Value(vm.names.length.string()));
}

}  // namespace twb::js
