#include "js/builtins/builtins.h"

namespace twb::js {

PromiseObject* newPromise(VM& vm) {
  return vm.heap().make<PromiseObject>(vm.rootShape(vm.intrinsic(Intrinsic::PromisePrototype)));
}

namespace {

void react(VM& vm, PromiseObject::Reaction* r, PromiseObject::State state, Value argument) {
  const bool isFulfilled = state == PromiseObject::State::Fulfilled;
  const Value handler = isFulfilled ? r->onFulfilled : r->onRejected;
  // The realm of the handler; that of a revoked proxy does not matter.
  Realm* realm = vm.realm();
  if (r->generator && r->generator->frame.function) realm = r->generator->frame.function->realm;
  if (handler.isObject()) {
    Realm* own = functionRealm(vm, handler.asObject());
    if (vm.hasException()) {
      vm.takeException();
    } else {
      realm = own;
    }
  }
  vm.enqueue({VM::JobKind::Reaction, realm, Value::cell(r), argument, isFulfilled, Value()});
}

void settle(VM& vm, PromiseObject* p, PromiseObject::State state, Value v) {
  if (p->state != PromiseObject::State::Pending) return;
  p->state = state;
  p->result = v;
  std::vector<PromiseObject::Reaction*> reactions;
  std::swap(reactions, p->reactions);
  if (state == PromiseObject::State::Rejected && !p->isHandled) vm.host().onRejection(p, false);
  // The list is in memory that the collector does not see.
  ValueList alive(vm);
  for (auto* r : reactions) alive.push(Value::cell(r));
  for (auto* r : reactions) react(vm, r, state, v);
}

// The two functions for the outside, of which only the first call counts.
struct Resolvers {
  Value resolve, reject;
};

// Shared by both of them.
class Once final : public Cell {
 public:
  Once() : Cell(CellKind::Other) {}
  bool isDone = false;
};

Resolvers makeResolvers(VM& vm, PromiseObject* p) {
  const Value once = Value::cell(vm.heap().make<Once>());
  const NativeCode resolve = [](VM& v, Args& args) -> Value {
    auto* o = static_cast<Once*>(captured(args, 1).asCell());
    if (!std::exchange(o->isDone, true)) resolvePromise(v, static_cast<PromiseObject*>(captured(args, 0).asObject()), args[0]);
    return {};
  };
  const NativeCode reject = [](VM& v, Args& args) -> Value {
    auto* o = static_cast<Once*>(captured(args, 1).asCell());
    if (!std::exchange(o->isDone, true)) rejectPromise(v, static_cast<PromiseObject*>(captured(args, 0).asObject()), args[0]);
    return {};
  };
  return {makeClosure(vm, resolve, 1, {p, once}), makeClosure(vm, reject, 1, {p, once})};
}

// What came of a handler, passed on.
void finish(VM& vm, const PromiseObject::Reaction* r, Value v) {
  const bool hasThrown = vm.hasException();
  if (hasThrown) {
    if (vm.isTerminating()) return;
    v = vm.takeException();
  }
  if (r->promise.isUndefined()) return;
  if (r->resolve.isUndefined()) {
    auto* p = static_cast<PromiseObject*>(r->promise.asObject());
    hasThrown ? rejectPromise(vm, p, v) : resolvePromise(vm, p, v);
    return;
  }
  call(vm, hasThrown ? r->reject : r->resolve, Value(), {v});
  if (vm.hasException() && !vm.isTerminating()) vm.takeException();
}

void afterResume(VM& vm, Generator* g, Value result) {
  if (g->objectClass() == ObjectClass::AsyncGenerator) asyncGeneratorStopped(vm, g, result);
}

}  // namespace

void fulfillPromise(VM& vm, PromiseObject* p, Value v) { settle(vm, p, PromiseObject::State::Fulfilled, v); }
void rejectPromise(VM& vm, PromiseObject* p, Value reason) { settle(vm, p, PromiseObject::State::Rejected, reason); }

void resolvePromise(VM& vm, PromiseObject* p, Value v) {
  if (!v.isObject()) return fulfillPromise(vm, p, v);
  if (v == Value(p)) return rejectPromise(vm, p, vm.makeError(ErrorType::TypeError, "a promise cannot wait for itself"));
  const Value then = v.asObject()->get(vm, vm.names.then);
  if (vm.hasException()) {
    if (!vm.isTerminating()) rejectPromise(vm, p, vm.takeException());
    return;
  }
  if (!isCallable(then)) return fulfillPromise(vm, p, v);
  Realm* realm = functionRealm(vm, then.asObject());
  if (vm.hasException()) {
    vm.takeException();
    realm = vm.realm();
  }
  vm.enqueue({VM::JobKind::ResolveThenable, realm, p, v, then, Value()});
}

void addReaction(VM& vm, PromiseObject* p, PromiseObject::Reaction* r) {
  if (p->state == PromiseObject::State::Pending) {
    p->reactions.push_back(r);
  } else {
    if (p->state == PromiseObject::State::Rejected && !p->isHandled) vm.host().onRejection(p, true);
    react(vm, r, p->state, p->result);
  }
  p->isHandled = true;
}

void thenNative(VM& vm, PromiseObject* p, NativeCode onFulfilled, NativeCode onRejected, std::initializer_list<Value> data) {
  auto* r = vm.heap().make<PromiseObject::Reaction>();
  r->onFulfilled = makeClosure(vm, onFulfilled, 1, data);
  r->onRejected = makeClosure(vm, onRejected, 1, data);
  addReaction(vm, p, r);
}

Object* promiseResolve(VM& vm, Value constructor, Value v) {
  if (is<PromiseObject>(v)) {
    TRY(const Value c, v.asObject()->get(vm, vm.names.constructor));
    if (sameValue(c, constructor)) return v.asObject();
  }
  if (constructor == Value(vm.intrinsic(Intrinsic::Promise))) {
    PromiseObject* p = newPromise(vm);
    resolvePromise(vm, p, v);
    return p;
  }
  Capability c;
  TRY_VOID(newCapability(vm, constructor, c));
  TRY_VOID(call(vm, c.resolve, Value(), {v}));
  return c.promise.asObject();
}

bool awaitValue(VM& vm, Generator* g, Value v) {
  TRY(Object* p, promiseResolve(vm, vm.intrinsic(Intrinsic::Promise), v));
  auto* r = vm.heap().make<PromiseObject::Reaction>();
  r->generator = g;
  addReaction(vm, static_cast<PromiseObject*>(p), r);
  return true;
}

bool newCapability(VM& vm, Value constructor, Capability& out) {
  if (!isConstructor(constructor)) return vm.throwTypeError(describe(constructor) + " is not a constructor");
  if (constructor == Value(vm.intrinsic(Intrinsic::Promise))) {
    PromiseObject* p = newPromise(vm);
    const Resolvers r = makeResolvers(vm, p);
    out = {p, r.resolve, r.reject};
    return true;
  }
  NativeFunction* executor = makeClosure(vm, [](VM& v, Args& args) -> Value {
    auto* self = static_cast<NativeFunction*>(args.callee);
    if (!self->data[0].isUndefined() || !self->data[1].isUndefined()) return v.throwTypeError("the promise has its functions already");
    self->data[0] = args[0];
    self->data[1] = args[1];
    return {};
  }, 2, {});
  TRY(const Value p, construct(vm, constructor, {executor}));
  if (!isCallable(executor->data[0]) || !isCallable(executor->data[1])) return vm.throwTypeError("the promise has not got functions to settle it");
  out = {p, executor->data[0], executor->data[1]};
  return true;
}

void runJob(VM& vm, VM::Job& job) {
  RealmScope scope(vm, job.realm);
  switch (job.kind) {
    case VM::JobKind::Reaction: {
      auto* r = static_cast<PromiseObject::Reaction*>(job.a.asCell());
      const bool isFulfilled = job.c.asBool();
      if (r->generator) {
        const Value result = vm.resume(r->generator, job.b, static_cast<uint8_t>(isFulfilled ? ResumeMode::Next : ResumeMode::Throw));
        if (!vm.isTerminating()) afterResume(vm, r->generator, result);
        return;
      }
      const Value handler = isFulfilled ? r->onFulfilled : r->onRejected;
      Value v = job.b;
      if (!handler.isUndefined()) {
        v = call(vm, handler, Value(), {v});
      } else if (!isFulfilled) {
        vm.throwValue(v);
      }
      finish(vm, r, v);
      return;
    }
    case VM::JobKind::ResolveThenable: {
      const Resolvers r = makeResolvers(vm, static_cast<PromiseObject*>(job.a.asObject()));
      call(vm, job.c, job.b, {r.resolve, r.reject});
      if (vm.hasException() && !vm.isTerminating()) call(vm, r.reject, Value(), {vm.takeException()});
      return;
    }
    case VM::JobKind::Cleanup:
    case VM::JobKind::Native: {
      Value values[] = {job.a, job.b, job.c};
      Args args{Value(), values, 3, Value(), nullptr};
      job.code(vm, args);
      return;
    }
  }
}

namespace {

Value then(VM& vm, Args& args) {
  TRY(auto* p, thisAs<PromiseObject>(vm, args, "a promise"));
  TRY(const Value c, speciesConstructor(vm, p, vm.intrinsic(Intrinsic::Promise)));
  auto* r = vm.heap().make<PromiseObject::Reaction>();
  Value out;
  if (c == Value(vm.intrinsic(Intrinsic::Promise))) {
    out = r->promise = newPromise(vm);
  } else {
    Capability made;
    TRY_VOID(newCapability(vm, c, made));
    out = r->promise = made.promise;
    r->resolve = made.resolve;
    r->reject = made.reject;
  }
  if (isCallable(args[0])) r->onFulfilled = args[0];
  if (isCallable(args[1])) r->onRejected = args[1];
  addReaction(vm, p, r);
  return out;
}

// finally(): runs the function, waits, and passes on what there was before.
template <bool Throws>
Value afterFinally(VM& vm, Args& args) {
  TRY(const Value result, call(vm, captured(args, 0), Value(), {}));
  TRY(Object* p, promiseResolve(vm, captured(args, 1), result));
  Object* pass = makeClosure(vm, [](VM& v, Args& inner) -> Value {
    if (Throws) return v.throwValue(captured(inner, 0));
    return captured(inner, 0);
  }, 0, {args[0]});
  return callMethod(vm, p, vm.names.then, {pass});
}

enum class Combine : uint8_t { All, AllSettled, Any };

// What the functions of all(), allSettled() and any() share.
class Gathering final : public Cell {
 public:
  explicit Gathering(Combine k) : Cell(CellKind::Other), kind(k) {}
  void trace(Tracer& t) override {
    t.visit(settle);
    t.visit(values);
  }
  // Returns the result of the last call.
  Value finishOne(VM& vm) {
    if (--remaining > 0) return {};
    Value v = values;
    if (kind == Combine::Any) {
      Object* e = vm.makeError(ErrorType::AggregateError, "all promises were rejected");
      e->setDirect(vm, vm.names.errors, values, kHidden);
      v = e;
    }
    return call(vm, settle, Value(), {v});
  }
  const Combine kind;
  uint32_t remaining = 1;
  Value settle;  // of the promise for all of them
  Array* values = nullptr;
};

// One of them is there. `Status` is for allSettled(): 1 or 2 if it was that one.
template <int Status>
Value gather(VM& vm, Args& args) {
  auto* self = static_cast<NativeFunction*>(args.callee);
  auto* g = static_cast<Gathering*>(self->data[0].asCell());
  Object* slot = self->data[1].asObject();  // {index}, or without it if done
  Value index;
  uint8_t attributes = 0;
  slot->getDirect(vm.names.index, index, attributes);
  if (index.isUndefined()) return {};
  slot->setDirect(vm, vm.names.index, Value());
  Value v = args[0];
  if (Status != 0) {
    Object* o = vm.object();
    o->setDirect(vm, vm.names.status, vm.string(Chars(Status == 1 ? "fulfilled" : "rejected")));
    o->setDirect(vm, Status == 1 ? vm.names.value : vm.names.reason, v);
    v = o;
  }
  g->values->elements()[static_cast<size_t>(index.asInt())] = v;
  return g->finishOne(vm);
}

bool combineAll(VM& vm, Value constructor, Iterator& it, Value resolve, const Capability& c, Combine kind) {
  auto* g = vm.heap().make<Gathering>(kind);
  g->values = vm.array();
  g->settle = kind == Combine::Any ? c.reject : c.resolve;
  Value v;
  while (iteratorStep(vm, it, v)) {
    const uint32_t index = g->values->length();
    g->values->push(Value());
    TRY(const Value next, call(vm, resolve, constructor, {v}));
    Object* slot = vm.object();
    slot->setDirect(vm, vm.names.index, Value::number(index));
    const Value data[] = {Value::cell(g), slot};
    const auto make = [&](NativeCode code) -> Value { return makeClosure(vm, code, 1, {data[0], data[1]}); };
    Value onFulfilled = c.resolve, onRejected = c.reject;
    if (kind == Combine::All) onFulfilled = make(gather<0>);
    if (kind == Combine::Any) onRejected = make(gather<0>);
    if (kind == Combine::AllSettled) {
      onFulfilled = make(gather<1>);
      onRejected = make(gather<2>);
    }
    ++g->remaining;
    TRY_VOID(callMethod(vm, next, vm.names.then, {onFulfilled, onRejected}));
  }
  if (vm.hasException()) return false;
  TRY_VOID(g->finishOne(vm));
  return true;
}

// The frame that all(), any() and so on have in common.
template <typename F>
Value combine(VM& vm, Args& args, F body) {
  const Value constructor = args.thisValue;
  Capability c;
  TRY_VOID(newCapability(vm, constructor, c));
  Iterator it;
  const Value resolve = constructor.asObject()->get(vm, vm.names.resolve);
  if (!vm.hasException() && !isCallable(resolve)) vm.throwTypeError("'resolve' is not a function");
  if (!vm.hasException()) it = getIterator(vm, args[0]);
  if (!vm.hasException()) {
    body(it, resolve, c);
    if (vm.hasException() && !it.isDone) iteratorClose(vm, it);
  }
  if (vm.hasException()) {
    if (vm.isTerminating()) return {};
    TRY_VOID(call(vm, c.reject, Value(), {vm.takeException()}));
  }
  return c.promise;
}

template <Combine K>
Value combined(VM& vm, Args& args) {
  return combine(vm, args, [&](Iterator& it, Value resolve, const Capability& c) {
    combineAll(vm, args.thisValue, it, resolve, c, K);
  });
}

}  // namespace

void setupPromise(VM& v) {
  Realm* const realm = v.realm();
  Object* p = makeIntrinsic(v, Intrinsic::PromisePrototype);
  NativeFunction* c = defineConstructor(v, "Promise", [](VM& vm, Args& args) -> Value {
    if (!args.isConstruct()) return vm.throwTypeError("Promise needs 'new'");
    if (!isCallable(args[0])) return vm.throwTypeError(describe(args[0]) + " is not a function");
    TRY(Shape* shape, shapeForNew(vm, args, Intrinsic::PromisePrototype));
    auto* made = vm.heap().make<PromiseObject>(shape);
    const Resolvers r = makeResolvers(vm, made);
    call(vm, args[0], Value(), {r.resolve, r.reject});
    if (vm.hasException()) {
      if (vm.isTerminating()) return {};
      TRY_VOID(call(vm, r.reject, Value(), {vm.takeException()}));
    }
    return made;
  }, 1, Intrinsic::PromisePrototype);
  realm->set(Intrinsic::Promise, c);
  defineSpecies(v, c);
  defineFunctions(v, c, {
      {"all", combined<Combine::All>, 1},
      {"allSettled", combined<Combine::AllSettled>, 1},
      {"any", combined<Combine::Any>, 1},
      {"race", [](VM& vm, Args& args) -> Value {
         return combine(vm, args, [&](Iterator& it, Value resolve, const Capability& made) {
           Value item;
           while (iteratorStep(vm, it, item)) {
             const Value next = call(vm, resolve, args.thisValue, {item});
             if (!vm.hasException()) callMethod(vm, next, vm.names.then, {made.resolve, made.reject});
             if (vm.hasException()) return;
           }
         });
       }, 1},
      {"reject", [](VM& vm, Args& args) -> Value {
         Capability made;
         TRY_VOID(newCapability(vm, args.thisValue, made));
         TRY_VOID(call(vm, made.reject, Value(), {args[0]}));
         return made.promise;
       }, 1},
      {"resolve", [](VM& vm, Args& args) -> Value {
         if (!args.thisValue.isObject()) return vm.throwTypeError("'this' is not an object");
         TRY(Object* made, promiseResolve(vm, args.thisValue, args[0]));
         return made;
       }, 1},
      {"try", [](VM& vm, Args& args) -> Value {
         if (!args.thisValue.isObject()) return vm.throwTypeError("'this' is not an object");
         const Value result = call(vm, args[0], Value(), args.values + 1, args.count > 0 ? args.count - 1 : 0);
         if (vm.isTerminating()) return {};
         if (!vm.hasException()) return promiseResolve(vm, args.thisValue, result);
         const Value error = vm.takeException();
         Capability made;
         TRY_VOID(newCapability(vm, args.thisValue, made));
         TRY_VOID(call(vm, made.reject, Value(), {error}));
         return made.promise;
       }, 1},
      {"withResolvers", [](VM& vm, Args& args) -> Value {
         Capability made;
         TRY_VOID(newCapability(vm, args.thisValue, made));
         Object* o = vm.object();
         o->setDirect(vm, vm.names.promise, made.promise);
         o->setDirect(vm, vm.names.resolve, made.resolve);
         o->setDirect(vm, vm.names.reject, made.reject);
         return o;
       }, 0},
  });
  realm->set(Intrinsic::PromiseResolve, c->get(v, v.names.resolve).asObject());
  defineFunctions(v, p, {
      {"catch", [](VM& vm, Args& args) -> Value { return callMethod(vm, args.thisValue, vm.names.then, {Value(), args[0]}); }, 1},
      {"finally", [](VM& vm, Args& args) -> Value {
         if (!args.thisValue.isObject()) return vm.throwTypeError("'this' is not an object");
         TRY(const Value constructor, speciesConstructor(vm, args.thisValue.asObject(), vm.intrinsic(Intrinsic::Promise)));
         Value onFulfilled = args[0], onRejected = args[0];
         if (isCallable(args[0])) {
           onFulfilled = makeClosure(vm, afterFinally<false>, 1, {args[0], constructor});
           onRejected = makeClosure(vm, afterFinally<true>, 1, {args[0], constructor});
         }
         return callMethod(vm, args.thisValue, vm.names.then, {onFulfilled, onRejected});
       }, 1},
      {"then", then, 2},
  });
  realm->set(Intrinsic::PromiseThen, p->get(v, v.names.then).asObject());
  defineTag(v, p, "Promise");
}

}  // namespace twb::js
