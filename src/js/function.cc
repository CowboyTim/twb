#include "js/function.h"

#include "js/builtins/builtins.h"
#include "js/bytecode.h"
#include "js/operations.h"

namespace twb::js {

Value NativeFunction::invoke(VM& vm, Args& args) {
  args.callee = this;
  if (realm == vm.realm()) return code(vm, args);
  RealmScope scope(vm, realm);
  return code(vm, args);
}

Value BoundFunction::invoke(VM& vm, Args& args) {
  if (!vm.checkStack()) return {};
  ValueList all(vm);
  for (const Value v : values) all.push(v);
  for (uint32_t i = 0; i < args.count; ++i) all.push(args[i]);
  Args next{thisValue, all.data(), static_cast<uint32_t>(all.size()), args.newTarget, target};
  if (args.isConstruct() && args.newTarget == Value(this)) next.newTarget = target;
  return target->invoke(vm, next);
}

ScriptFunction::ScriptFunction(Shape* shape, CodeBlock* c, Environment* e, Realm* r)
    : Object(shape, kClass), code(c), environment(e), realm(r) {
  flags_ |= kCallable | (c->canConstruct() ? kConstructor : 0);
}

void ScriptFunction::trace(Tracer& t) {
  Object::trace(t);
  t.visit(code);
  t.visit(environment);
  t.visit(realm);
  t.visit(homeObject);
  t.visit(fields);
}

Value ScriptFunction::invoke(VM& vm, Args& args) { return vm.callFunction(this, args); }

void setFunctionName(VM& vm, Object* f, PropertyKey name, const char* prefix) {
  String* text = vm.emptyString();
  if (name.isSymbol()) {
    if (name.symbol()->isPrivate()) {
      text = name.symbol()->description();
    } else if (name.symbol()->description()) {
      StringBuilder b;
      b.add(u'[');
      b.add(name.symbol()->description());
      b.add(u']');
      text = b.finish(vm);
    }
  } else {
    text = name.toValue(vm).asString();
  }
  if (prefix) {
    StringBuilder b;
    b.add(Chars(prefix));
    b.add(u' ');
    b.add(text);
    text = b.finish(vm);
  }
  f->setDirect(vm, vm.names.name, text, kConfigurable);
}

ScriptFunction* makeFunction(VM& vm, CodeBlock* code, Environment* env) {
  Realm* r = vm.realm();
  Shape* shape = r->functionShape;
  if (code->isAsync || code->isGenerator) {
    shape = vm.rootShape(r->get(!code->isGenerator ? Intrinsic::AsyncFunctionPrototype
                                : code->isAsync    ? Intrinsic::AsyncGeneratorFunctionPrototype
                                                   : Intrinsic::GeneratorFunctionPrototype));
  }
  auto* f = vm.heap().make<ScriptFunction>(shape, code, env, r);
  f->setDirect(vm, vm.names.length, Value::number(code->length), kConfigurable);
  const bool isGetter = code->kind == FunctionKind::Getter, isSetter = code->kind == FunctionKind::Setter;
  if (isGetter || isSetter) {
    setFunctionName(vm, f, code->name ? vm.key(code->name) : vm.names.empty, isGetter ? "get" : "set");
  } else {
    f->setDirect(vm, vm.names.name, code->name ? code->name : vm.emptyString(), kConfigurable);
  }
  if (code->isGenerator) {
    Object* prototype = vm.objectWith(r->get(code->isAsync ? Intrinsic::AsyncGeneratorPrototype : Intrinsic::GeneratorPrototype));
    f->setDirect(vm, vm.names.prototype, prototype, kWritable);
  } else if (code->canConstruct() && !code->isClassConstructor()) {
    Object* prototype = vm.object();
    prototype->setDirect(vm, vm.names.constructor, f, kHidden);
    f->setDirect(vm, vm.names.prototype, prototype, kWritable);
  }
  return f;
}

// ---- Native functions ----

PropertyKey specKey(VM& vm, const char* name) {
  if (name[0] != '@' || name[1] != '@') return vm.key(name);
  const std::string_view s(name + 2);
#define X(symbol) \
  if (s == #symbol) return vm.symbols.symbol;
  TWB_JS_SYMBOLS(X)
#undef X
  return vm.key(name);
}

NativeFunction* makeNative(VM& vm, NativeCode code, PropertyKey name, int length, bool constructor, Object* prototype,
                           const char* prefix) {
  Shape* shape = prototype ? vm.rootShape(prototype) : vm.realm()->functionShape;
  auto* f = vm.heap().make<NativeFunction>(shape, code, vm.realm(), constructor);
  f->setDirect(vm, vm.names.length, length, kConfigurable);
  setFunctionName(vm, f, name, prefix);
  return f;
}

void defineFunctions(VM& vm, Object* o, std::initializer_list<NativeSpec> specs) {
  for (const NativeSpec& s : specs) {
    const PropertyKey key = specKey(vm, s.name);
    o->setDirect(vm, key, makeNative(vm, s.code, key, s.length), kHidden);
  }
}

void defineGetter(VM& vm, Object* o, const char* name, NativeCode code) {
  const PropertyKey key = specKey(vm, name);
  Object* f = makeNative(vm, code, key, 0, false, nullptr, "get");
  o->setDirect(vm, key, Value::cell(vm.heap().make<Accessor>(f, Value())), kConfigurable | kAccessor);
}

NativeFunction* defineConstructor(VM& vm, const char* name, NativeCode code, int length, Intrinsic prototype,
                                  Object* parent) {
  NativeFunction* f = makeNative(vm, code, vm.key(name), length, true, parent);
  Object* p = vm.intrinsic(prototype);
  f->setDirect(vm, vm.names.prototype, p, kNone);
  p->setDirect(vm, vm.names.constructor, f, kHidden);
  vm.realm()->global->setDirect(vm, vm.key(name), f, kHidden);
  return f;
}

NativeFunction* makeClosure(VM& vm, NativeCode code, int length, std::initializer_list<Value> data) {
  NativeFunction* f = makeNative(vm, code, vm.names.empty, length);
  std::copy(data.begin(), data.end(), f->data);
  return f;
}

void defineTag(VM& vm, Object* o, const char* tag) {
  o->setDirect(vm, vm.symbols.toStringTag, vm.key(tag).string(), kConfigurable);
}

void defineSpecies(VM& vm, Object* constructor) {
  defineGetter(vm, constructor, "@@species", [](VM&, Args& args) -> Value { return args.thisValue; });
}

Object* makeIntrinsic(VM& vm, Intrinsic i, Object* prototype) {
  Object* o = prototype ? vm.objectWith(prototype) : vm.object();
  vm.realm()->set(i, o);
  return o;
}

Shape* shapeForNew(VM& vm, Args& args, Intrinsic prototype) {
  TRY(Object* p, prototypeFromConstructor(vm, args.newTarget, prototype));
  return vm.rootShape(p);
}

}  // namespace twb::js
