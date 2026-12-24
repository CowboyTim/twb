#include <algorithm>
#include <bit>
#include <cmath>
#include <cstring>

#include "js/bigint.h"
#include "js/builtins/builtins.h"
#include "js/numbers.h"

// ArrayBuffer, the typed arrays and DataView.
namespace twb::js {

// ---- ArrayBuffer ----

ArrayBuffer* ArrayBuffer::make(VM& vm, Shape* shape, double size, std::optional<double> maxSize) {
  if (maxSize && size > *maxSize) return vm.throwRangeError("the buffer is larger than its maximum");
  const double most = maxSize.value_or(size);
  if (most > static_cast<double>(kMaxSize)) return vm.throwRangeError("the buffer is too large");
  const auto bytes = static_cast<size_t>(most);
  if (!vm.heap().hasRoomFor(bytes)) return vm.throwRangeError("not enough memory for the buffer");
  auto* b = vm.heap().make<ArrayBuffer>(shape);
  // Pages that are not touched cost nothing, so all of it is there from the start.
  if (bytes > 0) {
    b->data = static_cast<uint8_t*>(std::calloc(bytes, 1));
    if (!b->data) return vm.throwRangeError("not enough memory for the buffer");
  }
  Heap::addExternal(static_cast<std::ptrdiff_t>(bytes));
  b->size = static_cast<size_t>(size);
  b->maxSize = bytes;
  b->isResizable = maxSize.has_value();
  return b;
}

void ArrayBuffer::detach() {
  std::free(data);
  Heap::addExternal(-static_cast<std::ptrdiff_t>(maxSize));
  data = nullptr;
  size = maxSize = 0;
  isDetached = true;
}

ArrayBuffer::~ArrayBuffer() {
  if (!isDetached) detach();
}

// ---- Elements ----

size_t elementSize(ElementType t) {
  constexpr uint8_t kSizes[] = {1, 1, 1, 2, 2, 4, 4, 8, 8, 2, 4, 8};
  return kSizes[static_cast<size_t>(t)];
}

namespace {

double fromHalf(uint16_t h) {
  const int exponent = h >> 10 & 31, fraction = h & 1023;
  double d = 0;
  if (exponent == 31) {
    d = fraction ? NAN : INFINITY;
  } else {
    d = exponent == 0 ? std::ldexp(fraction, -24) : std::ldexp(1024 + fraction, exponent - 25);
  }
  return h & 0x8000 ? -d : d;
}

uint16_t halfBits(double d) {
  if (d != d) return 0x7E00;
  d = toHalf(d);
  const auto sign = static_cast<uint16_t>(std::signbit(d) ? 0x8000 : 0);
  d = std::abs(d);
  if (std::isinf(d)) return sign | 0x7C00;
  if (d < 0x1p-14) return static_cast<uint16_t>(sign | static_cast<uint16_t>(std::ldexp(d, 24)));
  const int exponent = std::ilogb(d);
  return static_cast<uint16_t>(sign | (exponent + 15) << 10 | (static_cast<uint16_t>(std::ldexp(d, 10 - exponent)) & 1023));
}

// The bytes at `p` in the order of this machine, which has to be little-endian.
static_assert(std::endian::native == std::endian::little);

template <typename T>
T load(const uint8_t* p) {
  T v;
  std::memcpy(&v, p, sizeof(T));
  return v;
}

Value readElement(VM& vm, ElementType t, const uint8_t* p) {
  switch (t) {
    case ElementType::Int8: return int32_t{load<int8_t>(p)};
    case ElementType::Uint8:
    case ElementType::Uint8Clamped: return int32_t{*p};
    case ElementType::Int16: return int32_t{load<int16_t>(p)};
    case ElementType::Uint16: return int32_t{load<uint16_t>(p)};
    case ElementType::Int32: return load<int32_t>(p);
    case ElementType::Uint32: return Value::number(load<uint32_t>(p));
    case ElementType::BigInt64: return BigInt::fromInt64(vm, load<int64_t>(p));
    case ElementType::BigUint64: return BigInt::fromUint64(vm, load<uint64_t>(p));
    case ElementType::Float16: return Value::number(fromHalf(load<uint16_t>(p)));
    case ElementType::Float32: return Value::number(static_cast<double>(load<float>(p)));
    case ElementType::Float64: return Value::number(load<double>(p));
  }
  return {};
}

// Returns the bits of what is stored; only as many as the type has count.
uint64_t elementBits(ElementType t, Value v) {
  switch (t) {
    case ElementType::BigInt64:
    case ElementType::BigUint64: return v.asBigInt()->toUint64();
    case ElementType::Uint8Clamped: {
      const double d = v.asNumber();
      return d > 0 ? static_cast<uint64_t>(std::nearbyint(std::min(d, 255.0))) : 0;
    }
    case ElementType::Float16: return halfBits(v.asNumber());
    case ElementType::Float32: return std::bit_cast<uint32_t>(static_cast<float>(v.asNumber()));
    case ElementType::Float64: return std::bit_cast<uint64_t>(v.asNumber());
    default: return v.isInt() ? static_cast<uint32_t>(v.asInt()) : toUint32(v.asDouble());
  }
}

void writeElement(ElementType t, uint8_t* p, Value v) {
  const uint64_t bits = elementBits(t, v);
  std::memcpy(p, &bits, elementSize(t));
}

bool isBig(ElementType t) { return t == ElementType::BigInt64 || t == ElementType::BigUint64; }

Value convertFor(VM& vm, ElementType t, Value v) {
  if (isBig(t)) {
    TRY(const BigInt* b, toBigInt(vm, v));
    return b;
  }
  if (v.isNumber()) return v;
  TRY(const double d, toNumber(vm, v));
  return Value::number(d);
}

// Whether the key stands for a number, which then can only be an element.
// `index` is -1 if there cannot be such an element.
bool isNumeric(PropertyKey key, double& index) {
  if (key.isIndex()) {
    index = key.index();
    return true;
  }
  if (!key.isString() || key.string()->empty()) return false;
  const Chars c = key.string()->chars();
  const char16_t first = c[0];
  if (first != '-' && first != 'I' && first != 'N' && (first < '0' || first > '9')) return false;
  index = -1;
  if (c == Chars("-0")) return true;
  const double d = stringToNumber(c);
  const std::string text = numberToString(d);
  if (!(c == Chars(std::string_view(text)))) return false;
  if (d >= 0 && d == std::trunc(d) && std::isfinite(d)) index = d;
  return true;
}

}  // namespace

Value TypedArray::read(VM& vm, size_t index) const { return readElement(vm, type, data() + index * elementSize(type)); }
void TypedArray::write(size_t index, Value v) { writeElement(type, data() + index * elementSize(type), v); }
Value TypedArray::convert(VM& vm, Value v) const { return convertFor(vm, type, v); }

bool TypedArray::getOwnProperty(VM& vm, PropertyKey key, PropertyDescriptor& out) {
  double i = 0;
  if (!isNumeric(key, i)) return Object::getOwnProperty(vm, key, out);
  if (i < 0 || i >= static_cast<double>(length())) return false;
  out = PropertyDescriptor::data(read(vm, static_cast<size_t>(i)), kDefault);
  return true;
}

bool TypedArray::defineOwnProperty(VM& vm, PropertyKey key, const PropertyDescriptor& d) {
  double i = 0;
  if (!isNumeric(key, i)) return Object::defineOwnProperty(vm, key, d);
  if (i < 0 || i >= static_cast<double>(length())) return false;
  if ((d.hasConfigurable && !d.configurable) || (d.hasEnumerable && !d.enumerable) || d.isAccessor() || (d.hasWritable && !d.writable)) return false;
  if (d.hasValue) {
    TRY(const Value v, convert(vm, d.value));
    if (i < static_cast<double>(length())) write(static_cast<size_t>(i), v);
  }
  return true;
}

bool TypedArray::hasProperty(VM& vm, PropertyKey key) {
  double i = 0;
  if (!isNumeric(key, i)) return Object::hasProperty(vm, key);
  return i >= 0 && i < static_cast<double>(length());
}

Value TypedArray::get(VM& vm, PropertyKey key, Value receiver) {
  double i = 0;
  if (!isNumeric(key, i)) return Object::get(vm, key, receiver);
  return i >= 0 && i < static_cast<double>(length()) ? read(vm, static_cast<size_t>(i)) : Value();
}

bool TypedArray::set(VM& vm, PropertyKey key, Value value, Value receiver) {
  double i = 0;
  if (!isNumeric(key, i)) return Object::set(vm, key, value, receiver);
  if (receiver == Value(this)) {
    TRY(const Value v, convert(vm, value));
    if (i >= 0 && i < static_cast<double>(length())) write(static_cast<size_t>(i), v);
    return true;
  }
  if (i < 0 || i >= static_cast<double>(length())) return true;
  PropertyDescriptor own;
  const bool found = getOwnProperty(vm, key, own);
  return ordinarySetWithOwn(vm, key, value, receiver, found, own);
}

bool TypedArray::deleteProperty(VM& vm, PropertyKey key) {
  double i = 0;
  if (!isNumeric(key, i)) return Object::deleteProperty(vm, key);
  return i < 0 || i >= static_cast<double>(length());
}

void TypedArray::ownKeys(VM& vm, ValueList& out) {
  const size_t n = length();
  for (size_t i = 0; i < n; ++i) out.push(vm.string(std::to_string(i)));
  Object::ownKeys(vm, out);
}

bool TypedArray::preventExtensions(VM& vm) {
  if (isTracking || buffer->isResizable) return false;
  return Object::preventExtensions(vm);
}

namespace {

struct TypeInfo {
  const char* name;
  Intrinsic prototype, constructor;
};
constexpr TypeInfo kTypes[kElementTypes] = {
#define X(name) {#name, Intrinsic::name##Prototype, Intrinsic::name},
    X(Int8Array) X(Uint8Array) X(Uint8ClampedArray) X(Int16Array) X(Uint16Array) X(Int32Array) X(Uint32Array)
    X(BigInt64Array) X(BigUint64Array) X(Float16Array) X(Float32Array) X(Float64Array)
#undef X
};
const TypeInfo& infoOf(ElementType t) { return kTypes[static_cast<size_t>(t)]; }

ArrayBuffer* newBuffer(VM& vm, double size) {
  return ArrayBuffer::make(vm, vm.rootShape(vm.intrinsic(Intrinsic::ArrayBufferPrototype)), size);
}

// ---- ArrayBuffer for scripts ----

Value constructBuffer(VM& vm, Args& args) {
  if (!args.isConstruct()) return vm.throwTypeError("ArrayBuffer needs 'new'");
  TRY(const double size, toIndex(vm, args[0]));
  std::optional<double> most;
  if (args[1].isObject()) {
    TRY(const Value v, args[1].asObject()->get(vm, vm.names.maxByteLength));
    if (!v.isUndefined()) {
      TRY(most, toIndex(vm, v));
      if (size > *most) return vm.throwRangeError("the buffer is larger than its largest size");
    }
  }
  TRY(Shape* shape, shapeForNew(vm, args, Intrinsic::ArrayBufferPrototype));
  return ArrayBuffer::make(vm, shape, size, most);
}

ArrayBuffer* thisBuffer(VM& vm, Args& args) { return thisAs<ArrayBuffer>(vm, args, "an ArrayBuffer"); }

Value detachedError(VM& vm) { return vm.throwTypeError("the buffer is detached"); }

Value sliceBuffer(VM& vm, Args& args) {
  TRY(ArrayBuffer* b, thisBuffer(vm, args));
  if (b->isDetached) return detachedError(vm);
  const auto size = static_cast<double>(b->size);
  TRY(const double from, toRelativeIndex(vm, args[0], size, 0));
  TRY(const double to, toRelativeIndex(vm, args[1], size, size));
  const double count = std::max(to - from, 0.0);
  TRY(const Value c, speciesConstructor(vm, b, vm.intrinsic(Intrinsic::ArrayBuffer)));
  TRY(const Value made, construct(vm, c, {Value::number(count)}));
  auto* out = as<ArrayBuffer>(made);
  if (!out) return vm.throwTypeError("the species did not make an ArrayBuffer");
  if (out->isDetached) return detachedError(vm);
  if (out == b) return vm.throwTypeError("the species returned the same buffer");
  if (static_cast<double>(out->size) < count) return vm.throwTypeError("the species made a buffer that is too small");
  if (b->isDetached) return detachedError(vm);
  if (from < static_cast<double>(b->size) && count > 0) {
    const auto start = static_cast<size_t>(from);
    std::memcpy(out->data, b->data + start, std::min(static_cast<size_t>(count), b->size - start));
  }
  return out;
}

template <bool KeepsResizable>
Value transfer(VM& vm, Args& args) {
  TRY(ArrayBuffer* b, thisBuffer(vm, args));
  double size = static_cast<double>(b->size);
  if (!args[0].isUndefined()) {
    TRY(size, toIndex(vm, args[0]));
  }
  if (b->isDetached) return detachedError(vm);
  std::optional<double> most;
  if (KeepsResizable && b->isResizable) most = static_cast<double>(b->maxSize);
  TRY(ArrayBuffer* out, ArrayBuffer::make(vm, vm.rootShape(vm.intrinsic(Intrinsic::ArrayBufferPrototype)), size, most));
  if (const size_t n = std::min(out->size, b->size)) std::memcpy(out->data, b->data, n);
  b->detach();
  return out;
}

// ---- Making typed arrays ----

TypedArray* makeTyped(VM& vm, Shape* shape, ElementType t, ArrayBuffer* b, size_t offset, size_t length, bool isTracking = false) {
  return vm.heap().make<TypedArray>(shape, t, b, offset, length, isTracking);
}

// With a new buffer. The prototype is `newTarget`'s, or the usual one.
TypedArray* newTyped(VM& vm, ElementType t, double length, Shape* shape = nullptr) {
  if (!shape) shape = vm.rootShape(vm.intrinsic(infoOf(t).prototype));
  TRY(ArrayBuffer* b, newBuffer(vm, length * static_cast<double>(elementSize(t))));
  return makeTyped(vm, shape, t, b, 0, static_cast<size_t>(length));
}

// Throws unless it can be used.
TypedArray* validated(VM& vm, Value v) {
  auto* a = as<TypedArray>(v);
  if (!a) return vm.throwTypeError(describe(v) + " is not a typed array");
  if (a->isOutOfBounds()) return vm.throwTypeError("the typed array is detached or out of bounds");
  return a;
}

TypedArray* createFrom(VM& vm, Value constructor, const Value* values, size_t count) {
  TRY(const Value v, construct(vm, constructor, values, count));
  TRY(TypedArray* a, validated(vm, v));
  if (count == 1 && values[0].isNumber() && static_cast<double>(a->length()) < values[0].asNumber()) {
    return vm.throwTypeError("the new typed array is too short");
  }
  return a;
}

TypedArray* speciesCreate(VM& vm, TypedArray* like, std::initializer_list<Value> values) {
  TRY(const Value c, speciesConstructor(vm, like, vm.intrinsic(infoOf(like->type).constructor)));
  TRY(TypedArray* a, createFrom(vm, c, values.begin(), values.size()));
  if (a->isBigInt() != like->isBigInt()) return vm.throwTypeError("the new typed array has other values");
  return a;
}

// Copies elements between arrays that may have the same memory.
void copyElements(VM& vm, TypedArray* from, size_t start, TypedArray* to, size_t at, size_t count) {
  if (count == 0) return;
  const size_t size = elementSize(from->type);
  const auto isByte = [](ElementType t) { return t == ElementType::Int8 || t == ElementType::Uint8; };
  if (from->type == to->type || (isByte(from->type) && isByte(to->type)) || (from->type == ElementType::Uint8Clamped && isByte(to->type))) {
    std::memmove(to->data() + at * size, from->data() + start * size, count * size);
    return;
  }
  std::vector<uint8_t> copy;
  const uint8_t* bytes = from->data() + start * size;
  if (from->buffer == to->buffer) {
    copy.assign(bytes, bytes + count * size);
    bytes = copy.data();
  }
  for (size_t i = 0; i < count; ++i) to->write(at + i, readElement(vm, from->type, bytes + i * size));
}

template <ElementType T>
Value constructTyped(VM& vm, Args& args) {
  const TypeInfo& info = infoOf(T);
  if (!args.isConstruct()) return vm.throwTypeError(std::string(info.name) + " needs 'new'");
  const Value first = args[0];
  if (!first.isObject()) {
    TRY(const double length, toIndex(vm, first));
    TRY(Shape* shape, shapeForNew(vm, args, info.prototype));
    return newTyped(vm, T, length, shape);
  }
  TRY(Shape* shape, shapeForNew(vm, args, info.prototype));
  const size_t size = elementSize(T);
  if (auto* b = as<ArrayBuffer>(first)) {
    TRY(const double offset, toIndex(vm, args[1]));
    if (std::fmod(offset, static_cast<double>(size)) != 0) return vm.throwRangeError("the offset does not fit to the size of the elements");
    double length = -1;
    if (!args[2].isUndefined()) {
      TRY(length, toIndex(vm, args[2]));
    }
    if (b->isDetached) return detachedError(vm);
    const auto bytes = static_cast<double>(b->size);
    if (length < 0) {
      if (b->isResizable) {
        if (offset > bytes) return vm.throwRangeError("the offset is outside of the buffer");
        return makeTyped(vm, shape, T, b, static_cast<size_t>(offset), 0, true);
      }
      if (b->size % size != 0) return vm.throwRangeError("the size of the buffer does not fit to that of the elements");
      if (offset > bytes) return vm.throwRangeError("the offset is outside of the buffer");
      length = (bytes - offset) / static_cast<double>(size);
    } else if (offset + length * static_cast<double>(size) > bytes) {
      return vm.throwRangeError("the buffer is too small");
    }
    return makeTyped(vm, shape, T, b, static_cast<size_t>(offset), static_cast<size_t>(length));
  }
  if (auto* from = as<TypedArray>(first)) {
    if (from->isOutOfBounds()) return vm.throwTypeError("the typed array is detached or out of bounds");
    const size_t n = from->length();
    TRY(TypedArray* a, newTyped(vm, T, static_cast<double>(n), shape));
    if (a->isBigInt() != from->isBigInt()) return vm.throwTypeError("BigInts and numbers do not mix");
    copyElements(vm, from, 0, a, 0, n);
    return a;
  }
  ValueList list(vm);
  TRY(const Value method, getMethod(vm, first, vm.symbols.iterator));
  if (!method.isUndefined()) {
    TRY(Iterator it, getIteratorFrom(vm, first, method));
    Value v;
    while (iteratorStep(vm, it, v)) {
      list.push(v);
      if (!vm.checkLimits()) return {};
    }
    if (vm.hasException()) return {};
    TRY(TypedArray* a, newTyped(vm, T, static_cast<double>(list.size()), shape));
    for (size_t i = 0; i < list.size(); ++i) {
      TRY_VOID(a->set(vm, keyFromNumber(vm, static_cast<double>(i)), list[i], a));
    }
    return a;
  }
  TRY(const double n, lengthOf(vm, first.asObject()));
  TRY(TypedArray* a, newTyped(vm, T, n, shape));
  for (double i = 0; i < n; ++i) {
    TRY(const Value v, first.asObject()->get(vm, keyFromNumber(vm, i)));
    TRY_VOID(a->set(vm, keyFromNumber(vm, i), v, a));
  }
  return a;
}

// ---- Methods ----

TypedArray* self(VM& vm, const Args& args) { return validated(vm, args.thisValue); }

// An element that may have gone in the meantime.
Value elementAt(VM& vm, const TypedArray* a, size_t i) { return i < a->length() ? a->read(vm, i) : Value(); }

bool checkFunction(VM& vm, Value f) { return isCallable(f) || vm.throwTypeError(describe(f) + " is not a function"); }

template <bool IsLast, bool WantsIndex>
Value find(VM& vm, Args& args) {
  TRY(TypedArray* a, self(vm, args));
  const size_t n = a->length();
  TRY_VOID(checkFunction(vm, args[0]));
  for (size_t i = 0; i < n; ++i) {
    const size_t k = IsLast ? n - 1 - i : i;
    const Value v = elementAt(vm, a, k);
    TRY(const Value found, call(vm, args[0], args[1], {v, Value::number(k), a}));
    if (toBoolean(found)) return WantsIndex ? Value::number(k) : v;
  }
  return WantsIndex ? Value(-1) : Value();
}

enum class Loop : uint8_t { ForEach, Map, Filter, Some, Every };

template <Loop L>
Value loop(VM& vm, Args& args) {
  TRY(TypedArray* a, self(vm, args));
  const size_t n = a->length();
  TRY_VOID(checkFunction(vm, args[0]));
  TypedArray* out = nullptr;
  if (L == Loop::Map) {
    TRY(out, speciesCreate(vm, a, {Value::number(n)}));
  }
  ValueList kept(vm);
  for (size_t k = 0; k < n; ++k) {
    const Value v = elementAt(vm, a, k);
    TRY(const Value result, call(vm, args[0], args[1], {v, Value::number(k), a}));
    if (L == Loop::Map) {
      TRY_VOID(out->put(vm, keyFromNumber(vm, static_cast<double>(k)), result));
    }
    if (L == Loop::Filter && toBoolean(result)) kept.push(v);
    if (L == Loop::Some && toBoolean(result)) return true;
    if (L == Loop::Every && !toBoolean(result)) return false;
  }
  if (L == Loop::Filter) {
    TRY(out, speciesCreate(vm, a, {Value::number(kept.size())}));
    for (size_t i = 0; i < kept.size(); ++i) {
      TRY_VOID(out->put(vm, keyFromNumber(vm, static_cast<double>(i)), kept[i]));
    }
  }
  if (out) return out;
  return L == Loop::ForEach ? Value() : Value(L == Loop::Every);
}

template <bool IsRight>
Value reduce(VM& vm, Args& args) {
  TRY(TypedArray* a, self(vm, args));
  const size_t n = a->length();
  TRY_VOID(checkFunction(vm, args[0]));
  Value result = args[1];
  size_t i = 0;
  if (args.count < 2) {
    if (n == 0) return vm.throwTypeError("there is nothing to start with");
    result = elementAt(vm, a, IsRight ? n - 1 : 0);
    i = 1;
  }
  for (; i < n; ++i) {
    const size_t k = IsRight ? n - 1 - i : i;
    TRY(result, call(vm, args[0], Value(), {result, elementAt(vm, a, k), Value::number(k), a}));
  }
  return result;
}

enum class Search : uint8_t { IndexOf, LastIndexOf, Includes };

template <Search S>
Value searchFor(VM& vm, Args& args) {
  TRY(TypedArray* a, self(vm, args));
  const auto n = static_cast<double>(a->length());
  const Value none = S == Search::Includes ? Value(false) : Value(-1);
  if (n == 0) return none;
  if (S == Search::LastIndexOf) {
    double from = n - 1;
    if (args.count > 1) {
      TRY(const double d, toIntegerOrInfinity(vm, args[1]));
      from = d < 0 ? n + d : std::min(d, n - 1);
    }
    for (double k = from; k >= 0; --k) {
      if (k < static_cast<double>(a->length()) && strictEquals(a->read(vm, static_cast<size_t>(k)), args[0])) return Value::number(k);
    }
    return none;
  }
  TRY(const double from, toRelativeIndex(vm, args[1], n, 0));
  for (double k = from; k < n; ++k) {
    const bool exists = k < static_cast<double>(a->length());
    if (S == Search::IndexOf) {
      if (exists && strictEquals(a->read(vm, static_cast<size_t>(k)), args[0])) return Value::number(k);
    } else if (sameValueZero(exists ? a->read(vm, static_cast<size_t>(k)) : Value(), args[0])) {
      return true;
    }
  }
  return none;
}

template <bool IsLocale>
Value join(VM& vm, Args& args) {
  TRY(TypedArray* a, self(vm, args));
  const size_t n = a->length();
  String* separator = vm.character(u',');
  if (!IsLocale && !args[0].isUndefined()) {
    TRY(separator, toString(vm, args[0]));
  }
  StringBuilder b;
  for (size_t i = 0; i < n; ++i) {
    if (i > 0) b.add(separator);
    Value v = elementAt(vm, a, i);
    if (v.isUndefined()) continue;
    if (IsLocale) {
      TRY(v, callMethod(vm, v, vm.key("toLocaleString"), {}));
    }
    TRY(const String* s, toString(vm, v));
    b.add(s);
    if (b.size() > String::kMaxLength) break;
  }
  return b.finish(vm);
}

Value set(VM& vm, Args& args) {
  TRY(auto* a, thisAs<TypedArray>(vm, args, "a typed array"));
  TRY(const double offset, toIntegerOrInfinity(vm, args[1]));
  if (offset < 0) return vm.throwRangeError("the offset is negative");
  if (a->isOutOfBounds()) return vm.throwTypeError("the typed array is detached or out of bounds");
  const auto n = static_cast<double>(a->length());
  if (auto* from = as<TypedArray>(args[0])) {
    if (from->isOutOfBounds()) return vm.throwTypeError("the typed array is detached or out of bounds");
    if (a->isBigInt() != from->isBigInt()) return vm.throwTypeError("BigInts and numbers do not mix");
    if (offset + static_cast<double>(from->length()) > n) return vm.throwRangeError("there is not enough space");
    copyElements(vm, from, 0, a, static_cast<size_t>(offset), from->length());
    return {};
  }
  TRY(Object* from, toObject(vm, args[0]));
  TRY(const double count, lengthOf(vm, from));
  if (offset + count > n) return vm.throwRangeError("there is not enough space");
  for (double i = 0; i < count; ++i) {
    TRY(const Value v, from->get(vm, keyFromNumber(vm, i)));
    TRY_VOID(a->set(vm, keyFromNumber(vm, offset + i), v, a));
  }
  return {};
}

Value slice(VM& vm, Args& args) {
  TRY(TypedArray* a, self(vm, args));
  const auto n = static_cast<double>(a->length());
  TRY(const double from, toRelativeIndex(vm, args[0], n, 0));
  TRY(double to, toRelativeIndex(vm, args[1], n, n));
  const double count = std::max(to - from, 0.0);
  TRY(TypedArray* out, speciesCreate(vm, a, {Value::number(count)}));
  if (count == 0) return out;
  if (a->isOutOfBounds()) return vm.throwTypeError("the typed array is detached or out of bounds");
  to = std::min(to, static_cast<double>(a->length()));
  if (to <= from) return out;
  const auto start = static_cast<size_t>(from);
  size_t rest = static_cast<size_t>(to) - start;
  if (a->type == out->type) {
    // By bytes from the front, which one can tell if they overlap.
    const size_t size = elementSize(a->type);
    rest = std::min(rest, out->length());
    const uint8_t* source = a->data() + start * size;
    uint8_t* target = out->data();
    for (size_t i = 0; i < rest * size; ++i) target[i] = source[i];
    return out;
  }
  for (size_t i = 0; i < rest; ++i) {
    TRY_VOID(out->put(vm, keyFromNumber(vm, static_cast<double>(i)), elementAt(vm, a, start + i)));
  }
  return out;
}

Value subarray(VM& vm, Args& args) {
  TRY(auto* a, thisAs<TypedArray>(vm, args, "a typed array"));
  const auto n = static_cast<double>(a->length());
  TRY(const double from, toRelativeIndex(vm, args[0], n, 0));
  const Value start = Value::number(static_cast<double>(a->byteOffset) + from * static_cast<double>(elementSize(a->type)));
  if (a->isTracking && args[1].isUndefined()) return speciesCreate(vm, a, {a->buffer, start});
  TRY(const double to, toRelativeIndex(vm, args[1], n, n));
  return speciesCreate(vm, a, {a->buffer, start, Value::number(std::max(to - from, 0.0))});
}

bool sortElements(VM& vm, TypedArray* a, ValueList& list, Value comparator) {
  const size_t n = a->length();
  for (size_t i = 0; i < n; ++i) list.push(a->read(vm, i));
  if (!comparator.isUndefined()) return sortList(vm, list, comparator);
  std::stable_sort(list.begin(), list.end(), [](Value x, Value y) {
    if (x.isBigInt()) return BigInt::compare(x.asBigInt(), y.asBigInt()) < 0;
    const double p = x.asNumber(), q = y.asNumber();
    if (p != p || q != q) return p == p;
    return p < q || (p == 0 && q == 0 && std::signbit(p) && !std::signbit(q));
  });
  return true;
}

bool checkComparator(VM& vm, Value f) {
  return f.isUndefined() || isCallable(f) || vm.throwTypeError(describe(f) + " is not a function");
}

template <ArrayIterator::Kind K>
Value iterator(VM& vm, Args& args) {
  TRY(TypedArray* a, self(vm, args));
  return makeArrayIterator(vm, a, K);
}

Value typedFrom(VM& vm, Args& args) {
  if (!isConstructor(args.thisValue)) return vm.throwTypeError("'this' is not a constructor");
  const bool isMapping = !args[1].isUndefined();
  if (isMapping) {
    TRY_VOID(checkFunction(vm, args[1]));
  }
  TRY(const Value method, getMethod(vm, args[0], vm.symbols.iterator));
  ValueList list(vm);
  Object* from = nullptr;
  double n = 0;
  if (!method.isUndefined()) {
    TRY(Iterator it, getIteratorFrom(vm, args[0], method));
    Value v;
    while (iteratorStep(vm, it, v)) {
      list.push(v);
      if (!vm.checkLimits()) return {};
    }
    if (vm.hasException()) return {};
    n = static_cast<double>(list.size());
  } else {
    TRY(from, toObject(vm, args[0]));
    TRY(n, lengthOf(vm, from));
  }
  const Value length = Value::number(n);
  TRY(TypedArray* out, createFrom(vm, args.thisValue, &length, 1));
  for (double k = 0; k < n; ++k) {
    Value v;
    if (from) {
      TRY(v, from->get(vm, keyFromNumber(vm, k)));
    } else {
      v = list[static_cast<size_t>(k)];
    }
    if (isMapping) {
      TRY(v, call(vm, args[1], args[2], {v, Value::number(k)}));
    }
    TRY_VOID(out->put(vm, keyFromNumber(vm, k), v));
  }
  return out;
}

// ---- Uint8Array and text ----

TypedArray* thisBytes(VM& vm, const Args& args) {
  auto* a = as<TypedArray>(args.thisValue);
  if (!a || a->type != ElementType::Uint8) return vm.throwTypeError("'this' is not a Uint8Array");
  return a;
}

enum class LastChunk : uint8_t { Loose, Strict, StopBefore };
struct Base64Options {
  bool isUrl = false, omitsPadding = false;
  LastChunk last = LastChunk::Loose;
};

bool base64Options(VM& vm, Value v, bool isReading, Base64Options& out) {
  if (v.isUndefined()) return true;
  if (!v.isObject()) return vm.throwTypeError("the options are not an object");
  Object* o = v.asObject();
  TRY(const Value alphabet, o->get(vm, vm.names.alphabet));
  if (!alphabet.isUndefined()) {
    const std::string s = alphabet.isString() ? alphabet.asString()->toUtf8() : "";
    if (s != "base64" && s != "base64url") return vm.throwTypeError("the alphabet has to be 'base64' or 'base64url'");
    out.isUrl = s == "base64url";
  }
  if (!isReading) {
    TRY(const Value omit, o->get(vm, vm.names.omitPadding));
    out.omitsPadding = toBoolean(omit);
    return true;
  }
  TRY(const Value last, o->get(vm, vm.names.lastChunkHandling));
  if (!last.isUndefined()) {
    const std::string s = last.isString() ? last.asString()->toUtf8() : "";
    if (s == "strict") {
      out.last = LastChunk::Strict;
    } else if (s == "stop-before-partial") {
      out.last = LastChunk::StopBefore;
    } else if (s != "loose") {
      return vm.throwTypeError("lastChunkHandling has to be 'loose', 'strict' or 'stop-before-partial'");
    }
  }
  return true;
}

struct Decoded {
  std::vector<uint8_t> bytes;
  size_t read = 0;
  const char* problem = nullptr;  // what is before it still counts
};

Decoded fromBase64(const Chars& s, const Base64Options& options, size_t most) {
  Decoded out;
  if (most == 0) return out;
  const auto skip = [&](size_t i) {
    while (i < s.size && (s[i] == ' ' || (s[i] >= '\t' && s[i] <= '\r' && s[i] != '\v'))) ++i;
    return i;
  };
  uint32_t chunk = 0;
  int count = 0;
  size_t i = 0;
  // Adds the bytes of an incomplete chunk. Returns false if bits are lost that must not be.
  const auto finishPartial = [&](bool isStrict) {
    if (count == 2) {
      if (isStrict && (chunk & 15)) return false;
      out.bytes.push_back(static_cast<uint8_t>(chunk >> 4));
    } else {
      if (isStrict && (chunk & 3)) return false;
      out.bytes.push_back(static_cast<uint8_t>(chunk >> 10));
      out.bytes.push_back(static_cast<uint8_t>(chunk >> 2));
    }
    return true;
  };
  for (;;) {
    i = skip(i);
    if (i == s.size) {
      if (count > 0) {
        if (options.last == LastChunk::StopBefore) return out;
        if (options.last == LastChunk::Strict || count == 1) {
          out.problem = "the text ends within a group";
          return out;
        }
        finishPartial(false);
      }
      out.read = s.size;
      return out;
    }
    const char16_t c = s[i++];
    if (c == '=') {
      if (count < 2) {
        out.problem = "unexpected padding";
        return out;
      }
      i = skip(i);
      if (count == 2) {
        if (i == s.size) {
          if (options.last != LastChunk::StopBefore) out.problem = "the padding is not complete";
          return out;
        }
        if (s[i] == '=') {
          i = skip(i + 1);
        } else {
          out.problem = "the padding is not complete";
          return out;
        }
      }
      if (i < s.size) {
        out.problem = "there is something after the padding";
        return out;
      }
      if (!finishPartial(options.last == LastChunk::Strict)) {
        out.problem = "there are bits left over";
        return out;
      }
      out.read = s.size;
      return out;
    }
    int digit = -1;
    if (c >= 'A' && c <= 'Z') digit = c - 'A';
    if (c >= 'a' && c <= 'z') digit = c - 'a' + 26;
    if (c >= '0' && c <= '9') digit = c - '0' + 52;
    if (c == (options.isUrl ? '-' : '+')) digit = 62;
    if (c == (options.isUrl ? '_' : '/')) digit = 63;
    if (digit < 0) {
      out.problem = "unexpected character";
      return out;
    }
    const size_t left = most - out.bytes.size();
    // Stops before a group that would not fit.
    if ((left == 1 && count == 2) || (left == 2 && count == 3)) return out;
    chunk = chunk << 6 | static_cast<uint32_t>(digit);
    if (++count < 4) continue;
    for (int shift = 16; shift >= 0; shift -= 8) out.bytes.push_back(static_cast<uint8_t>(chunk >> shift));
    chunk = 0;
    count = 0;
    out.read = i;
    if (out.bytes.size() == most) return out;
  }
}

Decoded fromHex(const Chars& s, size_t most) {
  Decoded out;
  if (s.size % 2 != 0) {
    out.problem = "the text has an odd length";
    return out;
  }
  while (out.read < s.size && out.bytes.size() < most) {
    const int high = digitValue(s[out.read]), low = digitValue(s[out.read + 1]);
    if (high > 15 || low > 15) {
      out.problem = "unexpected character";
      return out;
    }
    out.bytes.push_back(static_cast<uint8_t>(high * 16 + low));
    out.read += 2;
  }
  return out;
}

Value bytesFrom(VM& vm, const Decoded& d) {
  if (d.problem) return vm.throwSyntaxError(d.problem);
  TRY(TypedArray* a, newTyped(vm, ElementType::Uint8, static_cast<double>(d.bytes.size())));
  std::copy(d.bytes.begin(), d.bytes.end(), a->data());
  return a;
}

Value bytesInto(VM& vm, TypedArray* a, const Decoded& d) {
  std::copy(d.bytes.begin(), d.bytes.end(), a->data());
  if (d.problem) return vm.throwSyntaxError(d.problem);
  Object* o = vm.object();
  o->setDirect(vm, vm.names.read, Value::number(d.read));
  o->setDirect(vm, vm.names.written, Value::number(d.bytes.size()));
  return o;
}

Value toBase64(VM& vm, Args& args) {
  TRY(const TypedArray* a, thisBytes(vm, args));
  Base64Options options;
  TRY_VOID(base64Options(vm, args[0], false, options));
  if (a->isOutOfBounds()) return vm.throwTypeError("the typed array is detached or out of bounds");
  std::string alphabet = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
  if (options.isUrl) alphabet.replace(62, 2, "-_");
  std::string out;
  const size_t n = a->length();
  const uint8_t* p = a->data();
  for (size_t i = 0; i < n; i += 3) {
    const size_t have = std::min<size_t>(3, n - i);
    const uint32_t chunk = static_cast<uint32_t>(p[i]) << 16 | (have > 1 ? p[i + 1] << 8 : 0) | (have > 2 ? p[i + 2] : 0);
    for (size_t k = 0; k < 4; ++k) {
      if (k <= have) {
        out += alphabet[chunk >> (18 - 6 * k) & 63];
      } else if (!options.omitsPadding) {
        out += '=';
      }
    }
  }
  return vm.string(Chars(std::string_view(out)));
}

// ---- DataView ----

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

Value constructView(VM& vm, Args& args) {
  if (!args.isConstruct()) return vm.throwTypeError("DataView needs 'new'");
  auto* b = as<ArrayBuffer>(args[0]);
  if (!b) return vm.throwTypeError(describe(args[0]) + " is not an ArrayBuffer");
  TRY(const double offset, toIndex(vm, args[1]));
  if (b->isDetached) return detachedError(vm);
  if (offset > static_cast<double>(b->size)) return vm.throwRangeError("the offset is outside of the buffer");
  double length = static_cast<double>(b->size) - offset;
  const bool isTracking = args[2].isUndefined() && b->isResizable;
  if (!args[2].isUndefined()) {
    TRY(length, toIndex(vm, args[2]));
    if (offset + length > static_cast<double>(b->size)) return vm.throwRangeError("the buffer is too small");
  }
  TRY(Shape* shape, shapeForNew(vm, args, Intrinsic::DataViewPrototype));
  if (b->isDetached) return detachedError(vm);
  if (offset > static_cast<double>(b->size) || (!isTracking && offset + length > static_cast<double>(b->size))) {
    return vm.throwRangeError("the buffer is too small");
  }
  return vm.heap().make<DataView>(shape, b, static_cast<size_t>(offset), static_cast<size_t>(length), isTracking);
}

template <ElementType T, bool IsSet>
Value access(VM& vm, Args& args) {
  TRY(auto* d, thisAs<DataView>(vm, args, "a DataView"));
  TRY(const double index, toIndex(vm, args[0]));
  Value v;
  if (IsSet) {
    TRY(v, convertFor(vm, T, args[1]));
  }
  constexpr bool kIsByte = T == ElementType::Int8 || T == ElementType::Uint8;
  const bool isLittle = kIsByte || toBoolean(args[IsSet ? 2 : 1]);
  if (d->isOutOfBounds()) return vm.throwTypeError("the view is detached or out of bounds");
  const size_t size = elementSize(T);
  if (index + static_cast<double>(size) > static_cast<double>(d->length())) return vm.throwRangeError("the offset is outside of the view");
  uint8_t* const p = d->buffer->data + d->byteOffset + static_cast<size_t>(index);
  uint8_t bytes[8] = {};
  if (IsSet) {
    writeElement(T, bytes, v);
    if (!isLittle) std::reverse(bytes, bytes + size);
    std::memcpy(p, bytes, size);
    return {};
  }
  std::memcpy(bytes, p, size);
  if (!isLittle) std::reverse(bytes, bytes + size);
  return readElement(vm, T, bytes);
}

void setupView(VM& v) {
  Object* p = makeIntrinsic(v, Intrinsic::DataViewPrototype);
  defineConstructor(v, "DataView", constructView, 1, Intrinsic::DataViewPrototype);
  defineGetter(v, p, "buffer", [](VM& vm, Args& args) -> Value {
    TRY(const auto* d, thisAs<DataView>(vm, args, "a DataView"));
    return d->buffer;
  });
  defineGetter(v, p, "byteLength", [](VM& vm, Args& args) -> Value {
    TRY(const auto* d, thisAs<DataView>(vm, args, "a DataView"));
    return Value::number(d->isOutOfBounds() ? size_t{0} : d->length());
  });
  defineGetter(v, p, "byteOffset", [](VM& vm, Args& args) -> Value {
    TRY(const auto* d, thisAs<DataView>(vm, args, "a DataView"));
    return Value::number(d->isOutOfBounds() ? size_t{0} : d->byteOffset);
  });
  defineFunctions(v, p, {
#define X(type) {"get" #type, access<ElementType::type, false>, 1}, {"set" #type, access<ElementType::type, true>, 2},
      X(Int8) X(Uint8) X(Int16) X(Uint16) X(Int32) X(Uint32) X(BigInt64) X(BigUint64) X(Float16) X(Float32) X(Float64)
#undef X
  });
  defineTag(v, p, "DataView");
}

void setupBytes(VM& v, Object* c, Object* p) {
  defineFunctions(v, c, {
      {"fromBase64", [](VM& vm, Args& args) -> Value {
         if (!args[0].isString()) return vm.throwTypeError(describe(args[0]) + " is not a string");
         Base64Options options;
         TRY_VOID(base64Options(vm, args[1], true, options));
         return bytesFrom(vm, fromBase64(args[0].asString()->chars(), options, SIZE_MAX));
       }, 1},
      {"fromHex", [](VM& vm, Args& args) -> Value {
         if (!args[0].isString()) return vm.throwTypeError(describe(args[0]) + " is not a string");
         return bytesFrom(vm, fromHex(args[0].asString()->chars(), SIZE_MAX));
       }, 1},
  });
  defineFunctions(v, p, {
      {"setFromBase64", [](VM& vm, Args& args) -> Value {
         TRY(TypedArray* a, thisBytes(vm, args));
         if (!args[0].isString()) return vm.throwTypeError(describe(args[0]) + " is not a string");
         Base64Options options;
         TRY_VOID(base64Options(vm, args[1], true, options));
         if (a->isOutOfBounds()) return vm.throwTypeError("the typed array is detached or out of bounds");
         return bytesInto(vm, a, fromBase64(args[0].asString()->chars(), options, a->length()));
       }, 1},
      {"setFromHex", [](VM& vm, Args& args) -> Value {
         TRY(TypedArray* a, thisBytes(vm, args));
         if (!args[0].isString()) return vm.throwTypeError(describe(args[0]) + " is not a string");
         if (a->isOutOfBounds()) return vm.throwTypeError("the typed array is detached or out of bounds");
         return bytesInto(vm, a, fromHex(args[0].asString()->chars(), a->length()));
       }, 1},
      {"toBase64", toBase64, 0},
      {"toHex", [](VM& vm, Args& args) -> Value {
         TRY(const TypedArray* a, thisBytes(vm, args));
         if (a->isOutOfBounds()) return vm.throwTypeError("the typed array is detached or out of bounds");
         std::string out;
         for (size_t i = 0; i < a->length(); ++i) {
           for (const int shift : {4, 0}) out += "0123456789abcdef"[a->data()[i] >> shift & 15];
         }
         return vm.string(Chars(std::string_view(out)));
       }, 0},
  });
}

template <size_t... I>
void setupTypes(VM& v, Object* parent, Object* parentPrototype, std::index_sequence<I...>) {
  constexpr NativeCode kConstructors[] = {constructTyped<static_cast<ElementType>(I)>...};
  for (size_t i = 0; i < kElementTypes; ++i) {
    const TypeInfo& info = kTypes[i];
    Object* p = makeIntrinsic(v, info.prototype, parentPrototype);
    NativeFunction* c = defineConstructor(v, info.name, kConstructors[i], 3, info.prototype, parent);
    v.realm()->set(info.constructor, c);
    const Value size = Value::number(elementSize(static_cast<ElementType>(i)));
    c->setDirect(v, v.key("BYTES_PER_ELEMENT"), size, kNone);
    p->setDirect(v, v.key("BYTES_PER_ELEMENT"), size, kNone);
    if (static_cast<ElementType>(i) == ElementType::Uint8) setupBytes(v, c, p);
  }
}

}  // namespace

bool bytesOf(Value v, std::span<uint8_t>& out) {
  if (const auto* b = as<ArrayBuffer>(v)) {
    out = {b->data, b->size};
  } else if (const auto* t = as<TypedArray>(v)) {
    out = {t->isOutOfBounds() ? nullptr : t->data(), t->length() * elementSize(t->type)};
  } else if (const auto* d = as<DataView>(v)) {
    out = d->isOutOfBounds() ? std::span<uint8_t>() : std::span(d->buffer->data + d->byteOffset, d->length());
  } else {
    return false;
  }
  return true;
}

void setupBuffers(VM& v) {
  Realm* const realm = v.realm();
  Object* p = makeIntrinsic(v, Intrinsic::ArrayBufferPrototype);
  NativeFunction* c = defineConstructor(v, "ArrayBuffer", constructBuffer, 1, Intrinsic::ArrayBufferPrototype);
  realm->set(Intrinsic::ArrayBuffer, c);
  defineSpecies(v, c);
  defineFunctions(v, c, {{"isView", [](VM&, Args& args) -> Value { return is<TypedArray>(args[0]) || is<DataView>(args[0]); }, 1}});
  defineGetter(v, p, "byteLength", [](VM& vm, Args& args) -> Value {
    TRY(const ArrayBuffer* b, thisBuffer(vm, args));
    return Value::number(b->size);
  });
  defineGetter(v, p, "detached", [](VM& vm, Args& args) -> Value {
    TRY(const ArrayBuffer* b, thisBuffer(vm, args));
    return b->isDetached;
  });
  defineGetter(v, p, "maxByteLength", [](VM& vm, Args& args) -> Value {
    TRY(const ArrayBuffer* b, thisBuffer(vm, args));
    return Value::number(b->maxSize);
  });
  defineGetter(v, p, "resizable", [](VM& vm, Args& args) -> Value {
    TRY(const ArrayBuffer* b, thisBuffer(vm, args));
    return b->isResizable;
  });
  defineFunctions(v, p, {
      {"resize", [](VM& vm, Args& args) -> Value {
         TRY(ArrayBuffer* b, thisBuffer(vm, args));
         if (!b->isResizable) return vm.throwTypeError("the buffer has a fixed size");
         TRY(const double size, toIndex(vm, args[0]));
         if (b->isDetached) return detachedError(vm);
         if (size > static_cast<double>(b->maxSize)) return vm.throwRangeError("the size is above the maximum");
         const auto n = static_cast<size_t>(size);
         if (n < b->size) std::memset(b->data + n, 0, b->size - n);
         b->size = n;
         return {};
       }, 1},
      {"slice", sliceBuffer, 2},
      {"transfer", transfer<true>, 0},
      {"transferToFixedLength", transfer<false>, 0},
  });
  defineTag(v, p, "ArrayBuffer");

  Object* typed = makeIntrinsic(v, Intrinsic::TypedArrayPrototype);
  NativeFunction* parent = makeNative(v, [](VM& vm, Args&) -> Value { return vm.throwTypeError("TypedArray is only for subclasses"); },
                                      v.key("TypedArray"), 0, true);
  parent->setDirect(v, v.names.prototype, typed, kNone);
  typed->setDirect(v, v.names.constructor, parent, kHidden);
  realm->set(Intrinsic::TypedArray, parent);
  defineSpecies(v, parent);
  defineFunctions(v, parent, {
      {"from", typedFrom, 1},
      {"of", [](VM& vm, Args& args) -> Value {
         if (!isConstructor(args.thisValue)) return vm.throwTypeError("'this' is not a constructor");
         const Value length = Value::number(args.count);
         TRY(TypedArray* a, createFrom(vm, args.thisValue, &length, 1));
         for (uint32_t i = 0; i < args.count; ++i) {
           TRY_VOID(a->put(vm, PropertyKey(i), args[i]));
         }
         return a;
       }, 0},
  });
  defineGetter(v, typed, "buffer", [](VM& vm, Args& args) -> Value {
    TRY(const auto* a, thisAs<TypedArray>(vm, args, "a typed array"));
    return a->buffer;
  });
  defineGetter(v, typed, "byteLength", [](VM& vm, Args& args) -> Value {
    TRY(const auto* a, thisAs<TypedArray>(vm, args, "a typed array"));
    return Value::number(a->length() * elementSize(a->type));
  });
  defineGetter(v, typed, "byteOffset", [](VM& vm, Args& args) -> Value {
    TRY(const auto* a, thisAs<TypedArray>(vm, args, "a typed array"));
    return Value::number(a->isOutOfBounds() ? size_t{0} : a->byteOffset);
  });
  defineGetter(v, typed, "length", [](VM& vm, Args& args) -> Value {
    TRY(const auto* a, thisAs<TypedArray>(vm, args, "a typed array"));
    return Value::number(a->length());
  });
  defineGetter(v, typed, "@@toStringTag", [](VM& vm, Args& args) -> Value {
    const auto* a = as<TypedArray>(args.thisValue);
    return a ? Value(vm.key(infoOf(a->type).name).string()) : Value();
  });
  defineFunctions(v, typed, {
      {"at", [](VM& vm, Args& args) -> Value {
         TRY(const TypedArray* a, self(vm, args));
         const auto n = static_cast<double>(a->length());
         TRY(double i, toIntegerOrInfinity(vm, args[0]));
         if (i < 0) i += n;
         return i < 0 || i >= n ? Value() : elementAt(vm, a, static_cast<size_t>(i));
       }, 1},
      {"copyWithin", [](VM& vm, Args& args) -> Value {
         TRY(TypedArray* a, self(vm, args));
         const auto n = static_cast<double>(a->length());
         TRY(const double to, toRelativeIndex(vm, args[0], n, 0));
         TRY(const double from, toRelativeIndex(vm, args[1], n, 0));
         TRY(const double end, toRelativeIndex(vm, args[2], n, n));
         double count = std::min(end - from, n - to);
         if (count <= 0) return a;
         if (a->isOutOfBounds()) return vm.throwTypeError("the typed array is detached or out of bounds");
         const auto left = static_cast<double>(a->length());
         count = std::min({count, left - from, left - to});
         if (count > 0) copyElements(vm, a, static_cast<size_t>(from), a, static_cast<size_t>(to), static_cast<size_t>(count));
         return a;
       }, 2},
      {"entries", iterator<ArrayIterator::Entries>, 0},
      {"every", loop<Loop::Every>, 1},
      {"fill", [](VM& vm, Args& args) -> Value {
         TRY(TypedArray* a, self(vm, args));
         const auto n = static_cast<double>(a->length());
         TRY(const Value converted, a->convert(vm, args[0]));
         TRY(const double from, toRelativeIndex(vm, args[1], n, 0));
         TRY(double to, toRelativeIndex(vm, args[2], n, n));
         if (a->isOutOfBounds()) return vm.throwTypeError("the typed array is detached or out of bounds");
         to = std::min(to, static_cast<double>(a->length()));
         for (double k = from; k < to; ++k) a->write(static_cast<size_t>(k), converted);
         return a;
       }, 1},
      {"filter", loop<Loop::Filter>, 1},
      {"find", find<false, false>, 1},
      {"findIndex", find<false, true>, 1},
      {"findLast", find<true, false>, 1},
      {"findLastIndex", find<true, true>, 1},
      {"forEach", loop<Loop::ForEach>, 1},
      {"includes", searchFor<Search::Includes>, 1},
      {"indexOf", searchFor<Search::IndexOf>, 1},
      {"join", join<false>, 1},
      {"keys", iterator<ArrayIterator::Keys>, 0},
      {"lastIndexOf", searchFor<Search::LastIndexOf>, 1},
      {"map", loop<Loop::Map>, 1},
      {"reduce", reduce<false>, 1},
      {"reduceRight", reduce<true>, 1},
      {"reverse", [](VM& vm, Args& args) -> Value {
         TRY(TypedArray* a, self(vm, args));
         const size_t n = a->length(), size = elementSize(a->type);
         for (size_t i = 0; i < n / 2; ++i) std::swap_ranges(a->data() + i * size, a->data() + (i + 1) * size, a->data() + (n - 1 - i) * size);
         return a;
       }, 0},
      {"set", set, 1},
      {"slice", slice, 2},
      {"some", loop<Loop::Some>, 1},
      {"sort", [](VM& vm, Args& args) -> Value {
         TRY_VOID(checkComparator(vm, args[0]));
         TRY(TypedArray* a, self(vm, args));
         ValueList list(vm);
         TRY_VOID(sortElements(vm, a, list, args[0]));
         const size_t n = std::min(list.size(), a->length());
         for (size_t i = 0; i < n; ++i) a->write(i, list[i]);
         return a;
       }, 1},
      {"subarray", subarray, 2},
      {"toLocaleString", join<true>, 0},
      {"toReversed", [](VM& vm, Args& args) -> Value {
         TRY(const TypedArray* a, self(vm, args));
         const size_t n = a->length();
         TRY(TypedArray* out, newTyped(vm, a->type, static_cast<double>(n)));
         for (size_t i = 0; i < n; ++i) out->write(i, a->read(vm, n - 1 - i));
         return out;
       }, 0},
      {"toSorted", [](VM& vm, Args& args) -> Value {
         TRY_VOID(checkComparator(vm, args[0]));
         TRY(TypedArray* a, self(vm, args));
         TRY(TypedArray* out, newTyped(vm, a->type, static_cast<double>(a->length())));
         ValueList list(vm);
         TRY_VOID(sortElements(vm, a, list, args[0]));
         for (size_t i = 0; i < list.size(); ++i) out->write(i, list[i]);
         return out;
       }, 1},
      {"values", iterator<ArrayIterator::Values>, 0},
      {"with", [](VM& vm, Args& args) -> Value {
         TRY(const TypedArray* a, self(vm, args));
         const size_t n = a->length();
         TRY(double i, toIntegerOrInfinity(vm, args[0]));
         if (i < 0) i += static_cast<double>(n);
         TRY(const Value converted, a->convert(vm, args[1]));
         if (i < 0 || i >= static_cast<double>(a->length())) return vm.throwRangeError("the index is out of range");
         TRY(TypedArray* out, newTyped(vm, a->type, static_cast<double>(n)));
         for (size_t k = 0; k < n; ++k) {
           // Elements may be gone by now.
           TRY(const Value e, k == static_cast<size_t>(i) ? converted : a->convert(vm, elementAt(vm, a, k)));
           out->write(k, e);
         }
         return out;
       }, 2},
  });
  typed->setDirect(v, v.names.toString, v.intrinsic(Intrinsic::ArrayToString), kHidden);
  typed->setDirect(v, v.symbols.iterator, typed->get(v, v.key("values")), kHidden);
  setupTypes(v, parent, typed, std::make_index_sequence<kElementTypes>());
  setupView(v);
}

}  // namespace twb::js
