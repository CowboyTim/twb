#pragma once

#include <atomic>
#include <deque>
#include <functional>
#include <optional>
#include <memory>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <cstdlib>
#include <vector>

#include "js/heap.h"
#include "js/object.h"
#include "js/string.h"

// Evaluates the expression and returns from the function if it has thrown; what
// is returned then does not matter, as callers check too. Used as
// TRY(Value v, object->get(vm, key)) or TRY_VOID(object->put(...)).
#define TRY(target, ...)                      \
  target = __VA_ARGS__;                       \
  if (vm.hasException()) [[unlikely]] return {}
#define TRY_VOID(...)                         \
  static_cast<void>(__VA_ARGS__);             \
  if (vm.hasException()) [[unlikely]] return {}

namespace twb::js {

class CodeBlock;
class Environment;
class Generator;
class Module;
class PromiseObject;
class ScriptFunction;
class Shape;

#define TWB_JS_NAMES(X)                                                                                        \
  X(length) X(prototype) X(constructor) X(name) X(message) X(cause) X(errors) X(stack) X(value) X(done)        \
  X(next) X(get) X(set) X(writable) X(enumerable) X(configurable) X(toString) X(valueOf) X(toJSON) X(index)    \
  X(input) X(indices) X(groups) X(lastIndex) X(flags) X(source) X(exec) X(global) X(ignoreCase) X(multiline)   \
  X(dotAll) X(unicode) X(unicodeSets) X(sticky) X(hasIndices) X(raw) X(callee) X(caller) X(arguments)          \
  X(resolve) X(reject) X(promise) X(then) X(status) X(reason) X(add) X(has) X(keys) X(size) X(join) X(eval)    \
  X(proxy) X(revoke) X(apply) X(construct) X(defineProperty) X(deleteProperty) X(getOwnPropertyDescriptor)     \
  X(getPrototypeOf) X(isExtensible) X(ownKeys) X(preventExtensions) X(setPrototypeOf) X(globalThis) \
  X(maxByteLength) X(undefined) X(async) X(of) X(let) X(yield) X(await) X(target) X(meta) X(from) X(as)        \
  X(anonymous) X(__proto__) X(Infinity) X(NaN) X(alphabet) X(lastChunkHandling) X(omitPadding) X(read)         \
  X(written) X(mode) X(padding) X(rawJSON) X(with) X(type) X(accessor)

// Names that are something else in C++.
#define TWB_JS_KEYWORDS(X)                                                                                     \
  X(return_, "return") X(throw_, "throw") X(default_, "default") X(null_, "null") X(true_, "true")             \
  X(false_, "false") X(empty, "") X(star, "*") X(starDefault, "*default*") X(this_, "this")                    \
  X(newTarget, "new.target") X(delete_, "delete") X(static_, "static") X(use_strict, "use strict")

#define TWB_JS_SYMBOLS(X)                                                                                       \
  X(asyncIterator) X(hasInstance) X(isConcatSpreadable) X(iterator) X(match) X(matchAll) X(replace) X(search)  \
  X(species) X(split) X(toPrimitive) X(toStringTag) X(unscopables)

#define TWB_JS_ERRORS(X) X(EvalError) X(RangeError) X(ReferenceError) X(SyntaxError) X(TypeError) X(URIError)

// The objects that every global object comes with.
#define TWB_JS_INTRINSICS(X)                                                                                   \
  X(ObjectPrototype) X(FunctionPrototype) X(ArrayPrototype) X(StringPrototype) X(NumberPrototype)              \
  X(BooleanPrototype) X(SymbolPrototype) X(BigIntPrototype) X(ErrorPrototype) X(EvalErrorPrototype)            \
  X(RangeErrorPrototype) X(ReferenceErrorPrototype) X(SyntaxErrorPrototype) X(TypeErrorPrototype)              \
  X(URIErrorPrototype) X(AggregateErrorPrototype) X(IteratorPrototype) X(AsyncIteratorPrototype)               \
  X(ArrayIteratorPrototype) X(MapIteratorPrototype) X(SetIteratorPrototype) X(StringIteratorPrototype)         \
  X(RegExpStringIteratorPrototype) X(IteratorHelperPrototype) X(WrapForValidIteratorPrototype)                 \
  X(AsyncFromSyncIteratorPrototype) X(GeneratorPrototype) X(AsyncGeneratorPrototype)                           \
  X(GeneratorFunctionPrototype) X(AsyncGeneratorFunctionPrototype) X(AsyncFunctionPrototype)                   \
  X(IntlLocalePrototype) X(IntlCollatorPrototype) X(IntlNumberFormatPrototype) X(IntlDateTimeFormatPrototype)  \
  X(IntlPluralRulesPrototype) X(IntlRelativeTimeFormatPrototype) X(IntlListFormatPrototype)                   \
  X(IntlDurationFormatPrototype)                                                                              \
  X(IntlDisplayNamesPrototype) X(IntlSegmenterPrototype) X(IntlSegmentsPrototype)                             \
  X(IntlSegmentIteratorPrototype) X(IntlLegacy)                                                                \
  X(DatePrototype) X(RegExpPrototype) X(MapPrototype) X(SetPrototype) X(WeakMapPrototype) X(WeakSetPrototype)  \
  X(WeakRefPrototype) X(FinalizationRegistryPrototype) X(PromisePrototype) X(ArrayBufferPrototype)             \
  X(DataViewPrototype) X(TypedArrayPrototype) X(Int8ArrayPrototype) X(Uint8ArrayPrototype)                     \
  X(Uint8ClampedArrayPrototype) X(Int16ArrayPrototype) X(Uint16ArrayPrototype) X(Int32ArrayPrototype)          \
  X(Uint32ArrayPrototype) X(BigInt64ArrayPrototype) X(BigUint64ArrayPrototype) X(Float16ArrayPrototype)        \
  X(Float32ArrayPrototype) X(Float64ArrayPrototype) X(Object) X(Function) X(Array) X(Promise) X(RegExp)        \
  X(Symbol) X(ArrayBuffer) X(TypedArray) X(Map) X(Set) X(Iterator) X(GeneratorFunction)                        \
  X(AsyncGeneratorFunction) X(AsyncFunction) X(Eval) X(ThrowTypeError) X(ArrayValues) X(ObjectToString)        \
  X(PromiseThen) X(PromiseResolve) X(RegExpExec) X(ArrayIteratorNext) X(ArrayToString) X(Int8Array)            \
  X(Uint8Array) X(Uint8ClampedArray) X(Int16Array) X(Uint16Array) X(Int32Array) X(Uint32Array)                 \
  X(BigInt64Array) X(BigUint64Array) X(Float16Array) X(Float32Array) X(Float64Array)

enum class Intrinsic : uint8_t {
#define X(name) name,
  TWB_JS_INTRINSICS(X)
#undef X
      kCount
};

enum class ErrorType : uint8_t {
  Error,
#define X(name) name,
  TWB_JS_ERRORS(X)
#undef X
      AggregateError
};

using NativeCode = Value (*)(VM& vm, Args& args);

// A variable of a script at the top level that is no property of the global object.
class GlobalBinding final : public Cell {
 public:
  explicit GlobalBinding(bool isConst) : Cell(CellKind::Other), isConstant(isConst) {}
  void trace(Tracer& t) override { t.visit(value); }
  Value value = Value::empty();
  const bool isConstant;
};

// A global object with all that belongs to it.
class Realm final : public Cell {
 public:
  explicit Realm() : Cell(CellKind::Other) {}
  void trace(Tracer& t) override;

  Object* get(Intrinsic i) const { return intrinsics_[static_cast<size_t>(i)]; }
  void set(Intrinsic i, Object* o) { intrinsics_[static_cast<size_t>(i)] = o; }

  Object* global = nullptr;
  std::unordered_map<uint64_t, GlobalBinding*> bindings;  // by the bits of the key
  uint32_t bindingsVersion = 0;
  void* host = nullptr;      // whatever the host wants to find again
  Cell* hostCell = nullptr;  // and what it keeps for as long as this exists
  std::unordered_set<String*> varNames;  // declared by scripts, not just set
  // Whether elements can be added to an array without looking further.
  bool arePrototypesPlain(const Array* a) const;
  // Shapes of common objects.
  Shape *objectShape = nullptr, *arrayShape = nullptr, *functionShape = nullptr, *iterResultShape = nullptr;

 private:
  Object* intrinsics_[static_cast<size_t>(Intrinsic::kCount)] = {};
};

// Stands for whatever a function returns after it has thrown.
struct Thrown {
  template <typename T> operator T() const { return T{}; }
};

// What the program that uses the engine has to provide.
class Host {
 public:
  virtual ~Host() = default;
  // A promise was rejected and nobody listens, or somebody does after all.
  virtual void onRejection(PromiseObject*, bool /*isHandled*/) {}
  // Called by import(), and for the imports of a module. Must call
  // vm.finishImport() with the token, now or later. `from` is the name of the code that asks;
  // there is no module for it if that is an ordinary script.
  virtual void loadModule(VM& vm, Module* referrer, const std::string& from, String* specifier, const std::string& type, uint32_t token);
  virtual void fillImportMeta(VM&, Module*, Object* /*meta*/) {}
  // The code that an object stands for. Null: it is only an object.
  virtual String* codeOf(VM&, Value) { return nullptr; }
  // Whether eval() or a constructor of functions may run this. Returns false after
  // an exception. `isTrusted`: all of it comes from objects such as above.
  struct TextCode {
    const std::u16string& text;
    bool isFunction = false, isTrusted = false;
  };
  virtual bool allowsCode(VM&, const TextCode&) { return true; }
};

struct Frame;

// One thread's worth of JavaScript: a heap, any number of realms, and the jobs
// that are waiting.
class VM {
 public:
  explicit VM(Host* host = nullptr);
  ~VM();
  VM(const VM&) = delete;
  VM& operator=(const VM&) = delete;

  Heap& heap() { return heap_; }
  Host& host() { return *host_; }
  Realm* realm() const { return realm_; }
  void enterRealm(Realm* r) { realm_ = r; }
  Realm* createRealm();
  Object* intrinsic(Intrinsic i) const { return realm_->get(i); }

  // ---- Running code ----

  // Runs a script in the current realm. After an exception, returns undefined.
  Value runScript(std::u16string source, const std::string& name, bool isMuted = false);
  // The same in two steps. The first returns null if it is no script.
  Cell* compileScript(std::u16string source, const std::string& name, bool isMuted = false);
  Value runCompiled(Cell* script);
  // Its stack begins where the error is.
  Thrown throwSyntaxErrorAt(const std::string& message, const std::string& name, uint32_t line, uint32_t column);
  Value runScriptUtf8(std::string_view source, const std::string& name);
  // Runs jobs, such as reactions to promises, until there are none.
  void runJobs();
  bool hasJobs() const { return !jobs_.empty(); }

  // Ends whatever is running as soon as possible. May be called from another
  // thread. No script can catch it.
  void terminate() { interrupt_.store(true, std::memory_order_relaxed); }
  bool isTerminating() const { return isTerminating_; }
  // The same, but nothing can run after that, ever.
  void terminateForGood() {
    isOver_ = true;
    interrupt_ = true;
  }
  // Allows scripts to run again after terminate().
  void resetTermination();
  // For loops in native code and jumps backwards: throws if the script has to end.
  bool checkLimits();
  bool shouldCheck() const { return interrupt_.load(std::memory_order_relaxed); }
  // Whether there is enough native stack left; throws a RangeError if not.
  bool checkStack();

  // ---- Exceptions ----

  bool hasException() const { return hasException_; }
  Value exception() const { return exception_; }
  Thrown throwValue(Value v) {
    exception_ = v;
    hasException_ = true;
    throwSite_.reset();
    return {};
  }
  // Where an exception that is no Error was thrown, as far as the script that threw it: set while it leaves its frames,
  // by the first frame that does not catch it. Null when unknown (for instance, thrown by native code).
  struct ThrowSite {
    std::string file;
    uint32_t line = 0, column = 0;
    bool isMuted = false;  // the script is one whose errors the page does not see; see Source::isMuted
  };
  const ThrowSite* throwSite() const { return throwSite_ ? &*throwSite_ : nullptr; }
  void clearThrowSite() { throwSite_.reset(); }
  void noteThrowSite(CodeBlock* code, uint32_t at);
  std::optional<ThrowSite> throwSite_;
  Value takeException() {
    hasException_ = false;
    return std::exchange(exception_, Value());
  }
  Thrown throwError(ErrorType type, const std::string& message);
  Thrown throwTypeError(const std::string& message) { return throwError(ErrorType::TypeError, message); }
  Thrown throwRangeError(const std::string& message) { return throwError(ErrorType::RangeError, message); }
  Thrown throwReferenceError(const std::string& message) { return throwError(ErrorType::ReferenceError, message); }
  Thrown throwSyntaxError(const std::string& message) { return throwError(ErrorType::SyntaxError, message); }
  Object* makeError(ErrorType type, const std::string& message);
  void attachStack(Object* error);
  std::string stackTrace() const;

  // ---- Strings, symbols and names ----

  String* emptyString() const { return empty_; }
  String* string(const Chars& c);
  String* string(const std::string& utf8);
  String* character(char16_t c);
  String* codePoint(char32_t c);
  // Throws a RangeError if it would be too long.
  String* concat(String* a, String* b);
  String* substring(String* s, uint32_t from, uint32_t to);
  String* intern(String* s);
  String* intern(const Chars& c);
  Symbol* symbol(String* description) { return heap_.make<Symbol>(description, uint8_t{0}); }
  Symbol* privateName(String* description) { return heap_.make<Symbol>(description, Symbol::kPrivate); }
  Symbol* registeredSymbol(String* key);
  PropertyKey key(String* s);
  PropertyKey key(const char* name) { return key(intern(Chars(name))); }

  struct Names {
#define X(name) PropertyKey name;
    TWB_JS_NAMES(X)
#undef X
#define X(name, text) PropertyKey name;
    TWB_JS_KEYWORDS(X)
#undef X
  } names;
  struct Symbols {
#define X(name) Symbol* name = nullptr;
    TWB_JS_SYMBOLS(X)
#undef X
  } symbols;

  // ---- Objects ----

  Shape* rootShape(Object* prototype);
  Object* object() { return heap_.make<Object>(realm_->objectShape); }
  Object* objectWith(Object* prototype) { return heap_.make<Object>(rootShape(prototype)); }
  Array* array(uint32_t length = 0);  // full of holes
  Array* arrayFrom(const Value* values, size_t count);
  Array* arrayFrom(const ValueList& values) { return arrayFrom(values.begin().base(), values.size()); }
  Array* arrayFrom(std::initializer_list<Value> values) { return arrayFrom(values.begin(), values.size()); }
  Object* iterResult(Value value, bool done);
  Object* function(NativeCode code, const char* name, int length, Object* prototype = nullptr);

  // Any prototype has changed, so what is remembered about those is void.
  uint32_t prototypeEpoch() const { return prototypeEpoch_; }
  void prototypeChanged() { ++prototypeEpoch_; }

  // ---- Jobs ----

  enum class JobKind : uint8_t { Reaction, ResolveThenable, Cleanup, Native };
  struct Job {
    JobKind kind;
    Realm* realm;
    Value a, b, c, d;
    NativeCode code = nullptr;  // for Native: called with a, b, c as arguments
  };
  void enqueue(Job job) { jobs_.push_back(job); }
  // Keeps the target of a WeakRef until the current job has ended.
  void keepDuringJob(Value v) { kept_.push_back(v); }

  // ---- Modules ----

  // The result of Host::loadModule(): a module, or null with an exception.
  void finishImport(uint32_t token, Module* module);
  struct PendingImport;
  std::unordered_map<uint32_t, std::unique_ptr<PendingImport>> imports;
  uint32_t nextImport = 1;

  // ---- For the interpreter ----

  Value callFunction(ScriptFunction* f, Args& args);
  Value runCode(CodeBlock* code, Environment* env, Value thisValue, ScriptFunction* function = nullptr);
  // Continues it with the value. `mode` is a ResumeMode.
  Value resume(Generator* g, Value value, uint8_t mode);
  Frame* topFrame() const { return frameCount_ > 0 ? &currentFrame() : nullptr; }
  Frame& currentFrame() const;
  size_t frameCount() const { return frameCount_; }

  void traceRoots(Tracer& t);
  void afterMarking();

 private:
  friend class Interpreter;
  void traceImports(Tracer& t);

  Host defaultHost_;
  Host* const host_;
  Heap heap_;
  Realm* realm_ = nullptr;
  Value exception_;
  bool hasException_ = false;
  bool isTerminating_ = false;
  std::atomic<bool> interrupt_ = false, isOver_ = false;
  uint32_t prototypeEpoch_ = 1;
  uintptr_t stackLimit_ = 0;

  // All interned strings, by hash; weak.
  std::unordered_multimap<uint32_t, String*> interned_;
  std::unordered_map<String*, Symbol*> registry_;
  std::unordered_map<Object*, Shape*> rootShapes_;  // weak
  Shape* nullShape_ = nullptr;
  String* empty_ = nullptr;
  String* characters_[256] = {};

  std::deque<Job> jobs_;
  std::vector<Value> kept_;

  bool isRunningJobs_ = false;
  uint32_t loops_ = 0;

  struct Free {
    void operator()(void* p) const { std::free(p); }
  };
  std::unique_ptr<Value, Free> stack_;
  Value* stackUsed_ = nullptr;  // never written beyond this since the last collection
  Value* stackEnd_ = nullptr;
  std::unique_ptr<void, Free> frameStorage_;
  Frame* frames_ = nullptr;
  size_t frameCount_ = 0, maxFrames_ = 0;
};

// Swaps the realm for as long as it lives.
class RealmScope {
 public:
  RealmScope(VM& vm, Realm* r) : vm_(vm), before_(vm.realm()) { vm.enterRealm(r); }
  ~RealmScope() { vm_.enterRealm(before_); }

 private:
  VM& vm_;
  Realm* const before_;
};

}  // namespace twb::js
