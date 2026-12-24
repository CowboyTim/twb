#pragma once

#include "js/object.h"
#include "js/vm.h"

namespace twb::js {

// A function written in C++.
class NativeFunction final : public Object {
 public:
  static constexpr ObjectClass kClass = ObjectClass::NativeFunction;
  NativeFunction(Shape* shape, NativeCode c, Realm* r, bool constructor) : Object(shape, kClass), code(c), realm(r) {
    flags_ |= kCallable | (constructor ? kConstructor : 0);
  }
  void trace(Tracer& t) override {
    Object::trace(t);
    t.visit(realm);
    for (const Value v : data) t.visit(v);
  }
  Value invoke(VM& vm, Args& args) override;

  const NativeCode code;
  Realm* const realm;
  Value data[3];  // whatever the code needs, found through Args::callee
};

class BoundFunction final : public Object {
 public:
  static constexpr ObjectClass kClass = ObjectClass::BoundFunction;
  BoundFunction(Shape* shape, Object* t) : Object(shape, kClass), target(t) {
    flags_ |= kCallable | (t->isConstructor() ? kConstructor : 0);
  }
  void trace(Tracer& t) override {
    Object::trace(t);
    t.visit(target);
    t.visit(thisValue);
    t.visitAll(values);
  }
  Value invoke(VM& vm, Args& args) override;

  Object* const target;
  Value thisValue;
  ValueArray values;
};

// Variables of a scope that closures use, or that are looked up by name.
class Environment final : public Cell {
 public:
  Environment(Environment* p, Cell* i, uint32_t n) : Cell(CellKind::Environment), parent(p), info(i), count(n) {
    for (uint32_t k = 0; k < n; ++k) new (&slots()[k]) Value(Value::empty());
  }
  static Environment* make(VM& vm, Environment* parent, Cell* info, uint32_t count) {
    return vm.heap().makeSized<Environment>(count * sizeof(Value), parent, info, count);
  }
  void trace(Tracer& t) override {
    t.visit(parent);
    t.visit(info);
    for (uint32_t i = 0; i < count; ++i) t.visit(slots()[i]);
  }
  Value* slots() { return reinterpret_cast<Value*>(this + 1); }

  Environment* const parent;
  Cell* const info;  // a ScopeInfo, or null if nobody looks for names
  const uint32_t count;
};

class CodeBlock;

class ScriptFunction final : public Object {
 public:
  static constexpr ObjectClass kClass = ObjectClass::ScriptFunction;
  ScriptFunction(Shape* shape, CodeBlock* c, Environment* e, Realm* r);
  void trace(Tracer& t) override;
  Value invoke(VM& vm, Args& args) override;

  CodeBlock* const code;
  Environment* const environment;
  Realm* const realm;
  Object* homeObject = nullptr;    // where `super` starts
  ScriptFunction* fields = nullptr;  // for constructors: what sets up a new instance
};

// Sets the name property, with a prefix as in "get x".
void setFunctionName(VM& vm, Object* f, PropertyKey name, const char* prefix = nullptr);

struct NativeSpec {
  const char* name;  // "@@iterator" for symbols
  NativeCode code;
  int length;
};
void defineFunctions(VM& vm, Object* o, std::initializer_list<NativeSpec> specs);
void defineGetter(VM& vm, Object* o, const char* name, NativeCode code);
// A constructor that is a property of the global object, with its prototype.
NativeFunction* defineConstructor(VM& vm, const char* name, NativeCode code, int length, Intrinsic prototype,
                                  Object* parent = nullptr);
NativeFunction* makeNative(VM& vm, NativeCode code, PropertyKey name, int length, bool constructor = false,
                           Object* prototype = nullptr, const char* prefix = nullptr);
// "name" or "@@symbol".
PropertyKey specKey(VM& vm, const char* name);

}  // namespace twb::js
