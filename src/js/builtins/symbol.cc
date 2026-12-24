#include "js/builtins/builtins.h"

namespace twb::js {
namespace {

Symbol* thisSymbol(VM& vm, const Args& args) {
  if (args.thisValue.isSymbol()) return args.thisValue.asSymbol();
  if (args.thisValue.isObject() && args.thisValue.asObject()->objectClass() == ObjectClass::Symbol) {
    return static_cast<PrimitiveObject*>(args.thisValue.asObject())->value.asSymbol();
  }
  return vm.throwTypeError("'this' is not a symbol");
}

Value symbolValue(VM& vm, Args& args) {
  TRY(const Symbol* s, thisSymbol(vm, args));
  return s;
}

}  // namespace

void setupSymbol(VM& v) {
  Object* p = makeIntrinsic(v, Intrinsic::SymbolPrototype);
  NativeFunction* c = defineConstructor(v, "Symbol", [](VM& vm, Args& args) -> Value {
    if (args.isConstruct()) return vm.throwTypeError("Symbol is not a constructor");
    if (args[0].isUndefined()) return vm.symbol(nullptr);
    TRY(String* s, toString(vm, args[0]));
    return vm.symbol(s);
  }, 0, Intrinsic::SymbolPrototype);
  v.realm()->set(Intrinsic::Symbol, c);
  defineFunctions(v, c, {
      {"for", [](VM& vm, Args& args) -> Value {
         TRY(String* s, toString(vm, args[0]));
         return vm.registeredSymbol(s);
       }, 1},
      {"keyFor", [](VM& vm, Args& args) -> Value {
         if (!args[0].isSymbol()) return vm.throwTypeError(describe(args[0]) + " is not a symbol");
         return args[0].asSymbol()->isRegistered() ? Value(args[0].asSymbol()->description()) : Value();
       }, 1},
  });
#define X(name) c->setDirect(v, v.key(#name), v.symbols.name, kNone);
  TWB_JS_SYMBOLS(X)
#undef X
  defineFunctions(v, p, {
      {"toString", [](VM& vm, Args& args) -> Value {
         TRY(const Symbol* s, thisSymbol(vm, args));
         StringBuilder b;
         b.add(Chars("Symbol("));
         if (s->description()) b.add(s->description());
         b.add(u')');
         return b.finish(vm);
       }, 0},
      {"valueOf", symbolValue, 0},
  });
  defineGetter(v, p, "description", [](VM& vm, Args& args) -> Value {
    TRY(const Symbol* s, thisSymbol(vm, args));
    return s->description() ? Value(s->description()) : Value();
  });
  p->setDirect(v, v.symbols.toPrimitive, makeNative(v, symbolValue, v.symbols.toPrimitive, 1), kConfigurable);
  defineTag(v, p, "Symbol");
}

}  // namespace twb::js
