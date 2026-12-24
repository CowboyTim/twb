#include <cmath>

#include "js/builtins/builtins.h"
#include "js/bytecode.h"

namespace twb::js {

void setupFunction(VM& v) {
  Realm* const realm = v.realm();
  Object* p = v.intrinsic(Intrinsic::FunctionPrototype);
  // What the arguments of strict functions and Function.prototype.caller share.
  NativeFunction* thrower = makeNative(v, [](VM& vm, Args& args) -> Value {
    // Old scripts ask functions for these. There is nothing to tell.
    const auto* f = as<ScriptFunction>(args.thisValue);
    if (f && f->code->kind == FunctionKind::Normal && !f->code->isStrict && !f->code->isAsync && !f->code->isGenerator) return {};
    return vm.throwTypeError("'caller', 'callee' and 'arguments' are not available here");
  }, v.names.empty, 0);
  thrower->setDirect(v, v.names.length, 0, kNone);
  thrower->setDirect(v, v.names.name, v.emptyString(), kNone);
  thrower->preventExtensions(v);
  realm->set(Intrinsic::ThrowTypeError, thrower);
  for (const PropertyKey key : {v.names.caller, v.names.arguments}) {
    p->setDirect(v, key, Value::cell(v.heap().make<Accessor>(thrower, thrower)), kConfigurable | kAccessor);
  }

  NativeFunction* c = defineConstructor(v, "Function", [](VM& vm, Args& args) -> Value {
    return functionFromText(vm, args, false, false);
  }, 1, Intrinsic::FunctionPrototype);
  realm->set(Intrinsic::Function, c);

  defineFunctions(v, p, {
      {"apply", [](VM& vm, Args& args) -> Value {
         if (!isCallable(args.thisValue)) return vm.throwTypeError(describe(args.thisValue) + " is not a function");
         ValueList list(vm);
         if (!args[1].isNullish()) {
           TRY_VOID(listFromArrayLike(vm, args[1], list));
         }
         return call(vm, args.thisValue, args[0], list.data(), list.size());
       }, 2},
      {"bind", [](VM& vm, Args& args) -> Value {
         if (!isCallable(args.thisValue)) return vm.throwTypeError(describe(args.thisValue) + " is not a function");
         Object* target = args.thisValue.asObject();
         TRY(Object* prototype, target->getPrototype(vm));
         auto* f = vm.heap().make<BoundFunction>(vm.rootShape(prototype), target);
         f->thisValue = args[0];
         for (uint32_t i = 1; i < args.count; ++i) f->values.push(args[i]);
         double length = 0;
         TRY(const bool hasLength, target->hasOwn(vm, vm.names.length));
         if (hasLength) {
           TRY(const Value n, target->get(vm, vm.names.length));
           if (n.isNumber()) {
             TRY(length, toIntegerOrInfinity(vm, n));
             length = std::max(length - f->values.size(), 0.0);
           }
         }
         f->setDirect(vm, vm.names.length, Value::number(length), kConfigurable);
         TRY(const Value name, target->get(vm, vm.names.name));
         TRY(const String* full, vm.concat(vm.string(Chars("bound ")), name.isString() ? name.asString() : vm.emptyString()));
         f->setDirect(vm, vm.names.name, full, kConfigurable);
         return f;
       }, 1},
      {"call", [](VM& vm, Args& args) -> Value {
         if (!isCallable(args.thisValue)) return vm.throwTypeError(describe(args.thisValue) + " is not a function");
         return call(vm, args.thisValue, args[0], args.values + 1, args.count > 0 ? args.count - 1 : 0);
       }, 1},
      {"toString", [](VM& vm, Args& args) -> Value {
         if (const auto* f = as<ScriptFunction>(args.thisValue); f && f->code->source) {
           const std::u16string_view text = f->code->source->text;
           return vm.string(Chars(text.substr(f->code->start, f->code->end - f->code->start)));
         }
         if (!isCallable(args.thisValue)) return vm.throwTypeError("'this' is not a function");
         StringBuilder b;
         b.add(Chars("function "));
         Value name;
         uint8_t attributes = 0;
         if (is<NativeFunction>(args.thisValue) && args.thisValue.asObject()->getDirect(vm.names.name, name, attributes) && name.isString()) {
           b.add(name.asString());
         }
         b.add(Chars("() { [native code] }"));
         return b.finish(vm);
       }, 0},
  });
  p->setDirect(v, v.symbols.hasInstance, makeNative(v, [](VM& vm, Args& args) -> Value {
    return ordinaryHasInstance(vm, args.thisValue, args[0]);
  }, v.symbols.hasInstance, 1), kNone);
}

}  // namespace twb::js
