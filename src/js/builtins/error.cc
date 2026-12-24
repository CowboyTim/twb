#include "js/builtins/builtins.h"

namespace twb::js {
namespace {

// The `cause` from the options.
bool addCause(VM& vm, Object* error, Value options) {
  if (!options.isObject()) return true;
  TRY(const bool found, options.asObject()->hasProperty(vm, vm.names.cause));
  if (!found) return true;
  TRY(const Value cause, options.asObject()->get(vm, vm.names.cause));
  error->setDirect(vm, vm.names.cause, cause, kHidden);
  return true;
}

Object* newError(VM& vm, Args& args, Intrinsic prototype, Value message, Value options) {
  if (!args.isConstruct()) args.newTarget = args.callee;
  TRY(Shape* shape, shapeForNew(vm, args, prototype));
  auto* e = vm.heap().make<Object>(shape, ObjectClass::Error);
  if (!message.isUndefined()) {
    TRY(const String* s, toString(vm, message));
    e->setDirect(vm, vm.names.message, s, kHidden);
  }
  TRY_VOID(addCause(vm, e, options));
  vm.attachStack(e);
  return e;
}

template <Intrinsic P>
Value constructError(VM& vm, Args& args) { return newError(vm, args, P, args[0], args[1]); }

void setupPrototype(VM& vm, Object* p, const char* name) {
  p->setDirect(vm, vm.names.name, vm.key(name).string(), kHidden);
  p->setDirect(vm, vm.names.message, vm.emptyString(), kHidden);
}

}  // namespace

void setupError(VM& v) {
  Object* p = makeIntrinsic(v, Intrinsic::ErrorPrototype);
  NativeFunction* error = defineConstructor(v, "Error", constructError<Intrinsic::ErrorPrototype>, 1, Intrinsic::ErrorPrototype);
  defineFunctions(v, error, {{"isError", [](VM&, Args& args) -> Value {
    return args[0].isObject() && args[0].asObject()->objectClass() == ObjectClass::Error;
  }, 1}});
  setupPrototype(v, p, "Error");
  defineFunctions(v, p, {{"toString", [](VM& vm, Args& args) -> Value {
    if (!args.thisValue.isObject()) return vm.throwTypeError("'this' is not an object");
    Object* o = args.thisValue.asObject();
    const auto part = [&](PropertyKey key, String* other) -> String* {
      TRY(const Value value, o->get(vm, key));
      return value.isUndefined() ? other : toString(vm, value);
    };
    TRY(String* name, part(vm.names.name, vm.key("Error").string()));
    TRY(String* message, part(vm.names.message, vm.emptyString()));
    if (name->empty()) return message;
    if (message->empty()) return name;
    StringBuilder b;
    b.add(name);
    b.add(Chars(": "));
    b.add(message);
    return b.finish(vm);
  }, 0}});
#define X(type)                                                                                    \
  setupPrototype(v, makeIntrinsic(v, Intrinsic::type##Prototype, p), #type);                       \
  defineConstructor(v, #type, constructError<Intrinsic::type##Prototype>, 1, Intrinsic::type##Prototype, error);
  TWB_JS_ERRORS(X)
#undef X
  setupPrototype(v, makeIntrinsic(v, Intrinsic::AggregateErrorPrototype, p), "AggregateError");
  defineConstructor(v, "AggregateError", [](VM& vm, Args& args) -> Value {
    TRY(Object* e, newError(vm, args, Intrinsic::AggregateErrorPrototype, args[1], args[2]));
    ValueList errors(vm);
    TRY_VOID(iterate(vm, args[0], [&](Value item) {
      errors.push(item);
      return true;
    }));
    e->setDirect(vm, vm.names.errors, vm.arrayFrom(errors), kHidden);
    return e;
  }, 2, Intrinsic::AggregateErrorPrototype, error);
}

}  // namespace twb::js
