#include "js/builtins/builtins.h"
#include "js/bytecode.h"

namespace twb::js {
namespace {

using State = Generator::State;

template <ResumeMode Mode>
Value resumeGenerator(VM& vm, Args& args) {
  if (!args.thisValue.isObject() || args.thisValue.asObject()->objectClass() != ObjectClass::Generator) {
    return vm.throwTypeError("'this' is not a generator");
  }
  auto* g = static_cast<Generator*>(args.thisValue.asObject());
  if (g->state == State::Running) return vm.throwTypeError("the generator is already running");
  if (g->state == State::Start && Mode != ResumeMode::Next) {
    g->state = State::Completed;
    g->registers.clear();
  }
  if (g->state == State::Completed) {
    if (Mode == ResumeMode::Throw) return vm.throwValue(args[0]);
    return vm.iterResult(Mode == ResumeMode::Return ? args[0] : Value(), true);
  }
  TRY(const Value v, vm.resume(g, args[0], static_cast<uint8_t>(Mode)));
  return g->state == State::Completed ? Value(vm.iterResult(v, true)) : v;
}

// ---- Async generators ----

void drain(VM& vm, Generator* g);

// Answers the first request.
void answer(VM& vm, Generator* g, bool isThrow, Value v, bool done) {
  PromiseObject* p = g->queue.front().promise;
  g->queue.pop_front();
  if (isThrow) {
    rejectPromise(vm, p, v);
    return;
  }
  // The object belongs to the realm of the generator.
  RealmScope scope(vm, g->frame.function->realm);
  resolvePromise(vm, p, vm.iterResult(v, done));
}

void go(VM& vm, Generator* g, Value v, ResumeMode mode) {
  const Value result = vm.resume(g, v, static_cast<uint8_t>(mode));
  if (!vm.isTerminating()) asyncGeneratorStopped(vm, g, result);
}

template <bool IsThrow>
Value returned(VM& vm, Args& args) {
  auto* g = static_cast<Generator*>(captured(args, 0).asObject());
  g->state = State::Completed;
  answer(vm, g, IsThrow, args[0], true);
  drain(vm, g);
  return {};
}

// A return() when it has ended waits for its value before it is answered.
void awaitReturn(VM& vm, Generator* g) {
  g->state = State::Returning;
  Object* p = promiseResolve(vm, vm.intrinsic(Intrinsic::Promise), g->queue.front().value);
  if (vm.hasException()) {
    if (vm.isTerminating()) return;
    g->state = State::Completed;
    answer(vm, g, true, vm.takeException(), true);
    drain(vm, g);
    return;
  }
  thenNative(vm, static_cast<PromiseObject*>(p), returned<false>, returned<true>, {g});
}

// Once it has completed: answers those that are waiting.
void drain(VM& vm, Generator* g) {
  while (!g->queue.empty() && g->state == State::Completed && !vm.isTerminating()) {
    const Generator::Request& r = g->queue.front();
    if (r.mode == ResumeMode::Return) return awaitReturn(vm, g);
    answer(vm, g, r.mode == ResumeMode::Throw, r.mode == ResumeMode::Throw ? r.value : Value(), true);
  }
}

template <ResumeMode Mode>
Value enqueue(VM& vm, Args& args) {
  PromiseObject* p = newPromise(vm);
  if (!args.thisValue.isObject() || args.thisValue.asObject()->objectClass() != ObjectClass::AsyncGenerator) {
    rejectPromise(vm, p, vm.makeError(ErrorType::TypeError, "'this' is not an async generator"));
    return p;
  }
  auto* g = static_cast<Generator*>(args.thisValue.asObject());
  g->queue.push_back({Mode, args[0], p});
  if (g->state == State::Start && Mode != ResumeMode::Next) {
    g->state = State::Completed;
    g->registers.clear();
  }
  if (g->state == State::Completed) {
    if (g->queue.size() == 1) drain(vm, g);
  } else if (g->state == State::Start || g->state == State::Yielded) {
    go(vm, g, args[0], Mode);
  }
  return vm.isTerminating() ? Value() : Value(p);
}

template <bool IsAsync, bool IsGenerator>
Value fromText(VM& vm, Args& args) { return functionFromText(vm, args, IsAsync, IsGenerator); }

}  // namespace

void asyncGeneratorStopped(VM& vm, Generator* g, Value result) {
  if (g->state == State::Awaiting) return;
  if (vm.hasException()) {
    if (vm.isTerminating()) return;
    g->state = State::Completed;
    answer(vm, g, true, vm.takeException(), true);
    return drain(vm, g);
  }
  if (g->state == State::Completed) {
    answer(vm, g, false, result, true);
    return drain(vm, g);
  }
  // It has yielded. From `yield*` comes the result object of the other iterator.
  if (g->passesThrows) {
    const Value v = result.asObject()->get(vm, vm.names.value);
    if (vm.hasException()) {
      if (vm.isTerminating()) return;
      g->passesThrows = false;
      return go(vm, g, vm.takeException(), ResumeMode::Throw);
    }
    result = v;
  }
  answer(vm, g, false, result, false);
  if (!g->queue.empty() && g->state == State::Yielded) {
    const Generator::Request r = g->queue.front();
    go(vm, g, r.value, r.mode);
  }
}

void setupGenerators(VM& v) {
  Realm* const realm = v.realm();
  Object* functionPrototype = v.intrinsic(Intrinsic::FunctionPrototype);
  Object* function = v.intrinsic(Intrinsic::Function);
  // The constructors are not global.
  const auto constructor = [&](const char* name, NativeCode code, Intrinsic which, Intrinsic prototype) {
    Object* p = makeIntrinsic(v, prototype, functionPrototype);
    NativeFunction* c = makeNative(v, code, v.key(name), 1, true, function);
    c->setDirect(v, v.names.prototype, p, kNone);
    p->setDirect(v, v.names.constructor, c, kConfigurable);
    defineTag(v, p, name);
    realm->set(which, c);
    return p;
  };
  constructor("AsyncFunction", fromText<true, false>, Intrinsic::AsyncFunction, Intrinsic::AsyncFunctionPrototype);

  Object* generatorFunction = constructor("GeneratorFunction", fromText<false, true>, Intrinsic::GeneratorFunction, Intrinsic::GeneratorFunctionPrototype);
  Object* p = makeIntrinsic(v, Intrinsic::GeneratorPrototype, v.intrinsic(Intrinsic::IteratorPrototype));
  generatorFunction->setDirect(v, v.names.prototype, p, kConfigurable);
  p->setDirect(v, v.names.constructor, generatorFunction, kConfigurable);
  defineFunctions(v, p, {
      {"next", resumeGenerator<ResumeMode::Next>, 1},
      {"return", resumeGenerator<ResumeMode::Return>, 1},
      {"throw", resumeGenerator<ResumeMode::Throw>, 1},
  });
  defineTag(v, p, "Generator");

  Object* asyncFunction = constructor("AsyncGeneratorFunction", fromText<true, true>, Intrinsic::AsyncGeneratorFunction, Intrinsic::AsyncGeneratorFunctionPrototype);
  p = makeIntrinsic(v, Intrinsic::AsyncGeneratorPrototype, v.intrinsic(Intrinsic::AsyncIteratorPrototype));
  asyncFunction->setDirect(v, v.names.prototype, p, kConfigurable);
  p->setDirect(v, v.names.constructor, asyncFunction, kConfigurable);
  defineFunctions(v, p, {
      {"next", enqueue<ResumeMode::Next>, 1},
      {"return", enqueue<ResumeMode::Return>, 1},
      {"throw", enqueue<ResumeMode::Throw>, 1},
  });
  defineTag(v, p, "AsyncGenerator");
}

}  // namespace twb::js
