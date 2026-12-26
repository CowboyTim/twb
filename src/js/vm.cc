#include "js/vm.h"


#include <algorithm>
#include <cstdlib>

#include "base/log.h"
#include "js/builtins/builtins.h"
#include "js/function.h"
#include "js/interpreter.h"
#include "js/module.h"
#include "js/numbers.h"
#include "js/operations.h"

namespace twb::js {
namespace {

constexpr size_t kStackValues = size_t{1} << 20;
constexpr size_t kMaxFrames = 20000;
// Native stack for the C++ code between two calls of checkStack().
constexpr size_t kStackReserve = 192 * 1024;
constexpr size_t kStackUse = 6u << 20;

uintptr_t stackPointer() { return reinterpret_cast<uintptr_t>(__builtin_frame_address(0)); }

}  // namespace

void GlobalObject::trace(Tracer& t) {
  Object::trace(t);
  t.visit(realm);
}

void Realm::trace(Tracer& t) {
  t.visit(global);
  t.visit(hostCell);
  for (const auto& [key, b] : bindings) {
    t.visit(b);
    if (!(key & 1)) t.visit(reinterpret_cast<const Cell*>(key));
  }
  for (const String* s : varNames) t.visit(s);
  t.visit(objectShape);
  t.visit(arrayShape);
  t.visit(functionShape);
  t.visit(iterResultShape);
  for (const Object* o : intrinsics_) t.visit(o);
}

bool Realm::arePrototypesPlain(const Array* a) const {
  const Object *p = get(Intrinsic::ArrayPrototype), *o = get(Intrinsic::ObjectPrototype);
  return a->prototype() == p && p->hasNoElements() && p->prototype() == o && o->hasNoElements() && !o->prototype();
}

void Host::loadModule(VM& vm, Module*, const std::string&, String* specifier, const std::string&, uint32_t token) {
  vm.throwTypeError("cannot load the module '" + specifier->toUtf8() + "'");
  vm.finishImport(token, nullptr);
}

VM::VM(Host* host) : host_(host ? host : &defaultHost_), heap_(*this) {
  const size_t size = stackPointer() - Heap::stack().low;
  // Leaves some to whoever has called us.
  const size_t use = std::min(kStackUse, size > 2 * kStackReserve ? size - 2 * kStackReserve : size / 2);
  stackLimit_ = stackPointer() - use;

  // Untouched memory costs nothing, and zeros are values (0.0).
  stack_.reset(static_cast<Value*>(std::calloc(kStackValues, sizeof(Value))));
  frames_ = static_cast<Frame*>(std::calloc(kMaxFrames, sizeof(Frame)));
  frameStorage_.reset(frames_);
  TWB_CHECK(stack_ && frames_) << "out of memory";
  stackUsed_ = stack_.get();
  stackEnd_ = stackUsed_ + kStackValues;
  maxFrames_ = kMaxFrames;

  empty_ = intern(Chars(""));
#define X(name) names.name = key(#name);
  TWB_JS_NAMES(X)
#undef X
#define X(name, text) names.name = key(text);
  TWB_JS_KEYWORDS(X)
#undef X
#define X(name) symbols.name = symbol(string(std::string("Symbol." #name)));
  TWB_JS_SYMBOLS(X)
#undef X
  realm_ = createRealm();
}

VM::~VM() = default;

// ---- Limits ----

bool VM::checkStack() {
  if (stackPointer() > stackLimit_) [[likely]] return true;
  if (!hasException_) throwRangeError("too much recursion");
  return false;
}

bool VM::checkLimits() {
  // This calls terminate() if it does not help.
  if (heap_.isOverLimit()) heap_.collect();
  if (interrupt_.exchange(false)) isTerminating_ = true;
  if (!isTerminating_) return true;
  throwValue(string(std::string("the script has been ended")));
  return false;
}

void VM::resetTermination() {
  isTerminating_ = false;
  interrupt_ = false;
  if (isOver_) interrupt_ = true;
  if (hasException_) takeException();
}

// ---- Errors ----

Object* VM::makeError(ErrorType type, const std::string& message) {
  constexpr Intrinsic kPrototypes[] = {
      Intrinsic::ErrorPrototype,
#define X(name) Intrinsic::name##Prototype,
      TWB_JS_ERRORS(X)
#undef X
          Intrinsic::AggregateErrorPrototype};
  Object* e = heap_.make<Object>(rootShape(intrinsic(kPrototypes[static_cast<size_t>(type)])), ObjectClass::Error);
  e->setDirect(*this, names.message, string(message), kHidden);
  attachStack(e);
  return e;
}

void VM::attachStack(Object* error) { error->setDirect(*this, names.stack, string(stackTrace()), kHidden); }

Thrown VM::throwError(ErrorType type, const std::string& message) {
  // One that ends the script stays.
  if (hasException_ && isTerminating_) return {};
  return throwValue(makeError(type, message));
}

// ---- Strings ----

String* VM::string(const Chars& c) {
  if (c.size == 0) return empty_;
  if (c.size == 1) return character(c[0]);
  bool wide = c.isWide;
  if (wide) {
    char16_t all = 0;
    for (uint32_t i = 0; i < c.size; ++i) all |= c.wide()[i];
    wide = all > 0xFF;
  }
  if (c.size > String::kMaxLength) return throwRangeError("invalid string length");
  String* s = heap_.makeSized<String>(size_t{c.size} << wide, c.size, wide);
  if (wide || !c.isWide) {
    std::copy_n(static_cast<const char*>(c.data), size_t{c.size} << wide, static_cast<char*>(s->storage()));
  } else {
    std::copy_n(c.wide(), c.size, static_cast<uint8_t*>(s->storage()));
  }
  return s;
}

String* VM::string(const std::string& utf8) {
  if (std::all_of(utf8.begin(), utf8.end(), [](char c) { return static_cast<unsigned char>(c) < 128; })) {
    return string(Chars(std::string_view(utf8)));
  }
  return string(Chars(std::u16string_view(fromUtf8(utf8))));
}

String* VM::character(char16_t c) {
  if (c < 256 && characters_[c]) return characters_[c];
  String* s = heap_.makeSized<String>(size_t{1} << (c > 255), 1u, c > 255);
  if (c > 255) {
    *static_cast<char16_t*>(s->storage()) = c;
    return s;
  }
  *static_cast<uint8_t*>(s->storage()) = static_cast<uint8_t>(c);
  return characters_[c] = intern(s);
}

String* VM::codePoint(char32_t c) {
  if (c < 0x10000) return character(static_cast<char16_t>(c));
  const char16_t pair[] = {static_cast<char16_t>(0xD7C0 + (c >> 10)), static_cast<char16_t>(0xDC00 + (c & 0x3FF))};
  return string(Chars(std::u16string_view(pair, 2)));
}

String* VM::concat(String* a, String* b) {
  if (a->empty()) return b;
  if (b->empty()) return a;
  const size_t length = size_t{a->length()} + b->length();
  if (length > String::kMaxLength) return throwRangeError("invalid string length");
  if (length > 24) return heap_.make<String>(a, b);
  const Chars x = a->chars(), y = b->chars();
  const bool wide = x.isWide || y.isWide;
  String* s = heap_.makeSized<String>(length << wide, static_cast<uint32_t>(length), wide);
  if (wide) {
    auto* out = static_cast<char16_t*>(s->storage());
    for (uint32_t i = 0; i < x.size; ++i) *out++ = x[i];
    for (uint32_t i = 0; i < y.size; ++i) *out++ = y[i];
  } else {
    auto* out = static_cast<uint8_t*>(s->storage());
    std::copy_n(x.narrow(), x.size, out);
    std::copy_n(y.narrow(), y.size, out + x.size);
  }
  return s;
}

String* VM::substring(String* s, uint32_t from, uint32_t to) {
  if (from >= to) return empty_;
  if (from == 0 && to == s->length()) return s;
  const Chars part = s->chars().sub(from, to - from);
  // Short ones are not worth keeping the whole.
  if (part.size < 64) return string(part);
  while (s->left_) s = s->left_;
  return heap_.make<String>(s, part);
}

String* VM::intern(const Chars& c) {
  const uint32_t hash = c.hash();
  const auto [from, to] = interned_.equal_range(hash);
  for (auto it = from; it != to; ++it) {
    if (it->second->chars() == c) return it->second;
  }
  if (c.size == 0 && !empty_) {
    empty_ = heap_.makeSized<String>(0, 0u, false);
    return intern(empty_);
  }
  return intern(string(c));
}

String* VM::intern(String* s) {
  if (s->isInterned()) return s;
  const uint32_t hash = s->hash();
  const auto [from, to] = interned_.equal_range(hash);
  for (auto it = from; it != to; ++it) {
    if (it->second->chars() == s->chars()) return it->second;
  }
  s->flags_ |= String::kInterned;
  interned_.emplace(hash, s);
  return s;
}

PropertyKey VM::key(String* s) {
  if (s->isInterned() && s->keyIsName_) return PropertyKey::fromInterned(s);
  const Chars c = s->chars();
  if (c.size > 0 && c.size <= 10 && c[0] >= '0' && c[0] <= '9' && (c[0] != '0' || c.size == 1)) {
    uint64_t index = 0;
    uint32_t i = 0;
    for (; i < c.size && c[i] >= '0' && c[i] <= '9'; ++i) index = index * 10 + (c[i] - u'0');
    if (i == c.size && index <= PropertyKey::kMaxIndex) return PropertyKey(static_cast<uint32_t>(index));
  }
  s = intern(s);
  s->keyIsName_ = true;
  return PropertyKey::fromInterned(s);
}

Symbol* VM::registeredSymbol(String* key) {
  key = intern(key);
  Symbol*& s = registry_[key];
  if (!s) s = heap_.make<Symbol>(key, Symbol::kRegistered);
  return s;
}

// ---- Objects ----

Shape* VM::rootShape(Object* prototype) {
  if (!prototype) {
    if (!nullShape_) nullShape_ = heap_.make<Shape>(nullptr, false);
    return nullShape_;
  }
  const auto it = rootShapes_.find(prototype);
  if (it != rootShapes_.end()) return it->second;
  prototype->flags_ |= Object::kIsPrototype;
  Shape* s = heap_.make<Shape>(prototype, false);
  rootShapes_.emplace(prototype, s);
  return s;
}

Array* VM::array(uint32_t length) {
  auto* a = heap_.make<Array>(realm_->arrayShape);
  a->setLengthDirect(length);
  return a;
}

Array* VM::arrayFrom(const Value* values, size_t count) {
  Array* a = array();
  a->elements().reserve(static_cast<uint32_t>(count));
  for (size_t i = 0; i < count; ++i) a->push(values[i]);
  return a;
}

Object* VM::iterResult(Value value, bool done) {
  Object* o = heap_.make<Object>(realm_->iterResultShape);
  o->slots_.reserve(2);
  o->slots_.push(value);
  o->slots_.push(done);
  return o;
}

Object* VM::function(NativeCode code, const char* name, int length, Object* prototype) {
  return makeNative(*this, code, specKey(*this, name), length, false, prototype);
}

// ---- Jobs ----

void VM::runJobs() {
  // Not from within a job, or from a script.
  if (isRunningJobs_) return;
  isRunningJobs_ = true;
  // The script before was a job, too.
  kept_.clear();
  while (!jobs_.empty() && !isTerminating_) {
    // Jobs can go on for ever by adding more, without a loop in any of them.
    if (shouldCheck() && !checkLimits()) break;
    // Stays on the native stack, where the collector finds it.
    volatile Job job = {};
    const_cast<Job&>(job) = jobs_.front();
    jobs_.pop_front();
    runJob(*this, const_cast<Job&>(job));
    // Only native code of the embedder can leave one.
    if (hasException_ && !isTerminating_) takeException();
    kept_.clear();
  }
  // Those that are left belong to what has been ended.
  if (isTerminating_) jobs_.clear();
  isRunningJobs_ = false;
}

// ---- Garbage collection ----

void VM::traceRoots(Tracer& t) {
  t.visit(realm_);
  t.visit(exception_);
#define X(name) t.visit(names.name.cell());
  TWB_JS_NAMES(X)
#undef X
#define X(name, text) t.visit(names.name.cell());
  TWB_JS_KEYWORDS(X)
#undef X
#define X(name) t.visit(symbols.name);
  TWB_JS_SYMBOLS(X)
#undef X
  t.visit(empty_);
  t.visit(nullShape_);
  for (const String* s : characters_) t.visit(s);
  for (const auto& [name, symbol] : registry_) {
    t.visit(name);
    t.visit(symbol);
  }
  for (const Job& j : jobs_) {
    t.visit(j.realm);
    for (const Value v : {j.a, j.b, j.c, j.d}) t.visit(v);
  }
  t.visitAll(kept_);
  traceImports(t);

  // Above the top there may be values that are long gone. They must not be
  // taken for real ones when a later frame covers them.
  Value* top = stack_.get();
  for (size_t i = 0; i < frameCount_; ++i) {
    frames_[i].trace(t);
    top = std::max(top, frames_[i].end());
  }
  for (Value* v = stack_.get(); v < top; ++v) t.visit(*v);
  std::fill(top, std::max(stackUsed_, top), Value());
  stackUsed_ = top;
}

void VM::afterMarking() {
  std::erase_if(interned_, [&](const auto& e) { return !heap_.isMarked(e.second); });
  std::erase_if(rootShapes_, [&](const auto& e) { return !heap_.isMarked(e.first) || !heap_.isMarked(e.second); });
}

}  // namespace twb::js
