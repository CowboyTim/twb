#pragma once

#include <deque>

#include "js/bytecode.h"
#include "js/function.h"
#include "js/vm.h"

namespace twb::js {

class Generator;
class PromiseObject;

// A call that is running.
struct Frame {
  CodeBlock* code;
  Value* registers;
  const uint32_t* pc;
  ScriptFunction* function;  // null for the top of a script
  Environment* environment;
  Value thisValue, newTarget;
  Value* arguments;
  uint32_t argumentCount;
  uint32_t resultRegister;  // of the caller
  Generator* generator;
  Realm* previousRealm;
  bool isEntry;       // run() returns when it ends
  bool isConstruct;
  bool isResumed;     // an async function whose caller already has the promise

  Value* end() const { return registers + code->registers; }
  void trace(Tracer& t) const;
};

// A generator, or an async function that waits.
class Generator final : public Object {
 public:
  enum class State : uint8_t { Start, Yielded, Awaiting, Running, Returning, Completed };
  struct Request {  // of an async generator
    ResumeMode mode;
    Value value;
    PromiseObject* promise;
  };
  Generator(Shape* shape, ObjectClass c) : Object(shape, c), frame{} {}
  void trace(Tracer& t) override;

  Frame frame;
  ValueArray registers;
  State state = State::Start;
  uint32_t valueRegister = 0, modeRegister = 0;
  bool hasModeRegister = false;
  bool passesThrows = false;  // see Op::Yield
  PromiseObject* promise = nullptr;  // of an async function
  std::deque<Request> queue;
};

inline void Frame::trace(Tracer& t) const {
  t.visit(code);
  t.visit(function);
  t.visit(environment);
  t.visit(thisValue);
  t.visit(newTarget);
  t.visit(generator);
  t.visit(previousRealm);
}

class Interpreter {
 public:
  // Runs the frame on top until it ends or gives up control. An exception that
  // is pending is thrown there first.
  static Value run(VM& vm);
  // Returns false after throwing. The arguments may lie right where the new
  // registers go, or be copied to there.
  static bool push(VM& vm, ScriptFunction* f, Value* arguments, uint32_t count, Value thisValue, Value newTarget,
                   Value* base, bool copiesArguments = false);
  static Value* top(VM& vm);
};

ScriptFunction* makeFunction(VM& vm, CodeBlock* code, Environment* env);

// ---- Variables that are looked up by name ----

struct Binding {
  enum Kind : uint8_t { None, Slot, Object, Global } kind = None;
  Environment* environment = nullptr;
  ScopeInfo::Entry entry{};
  js::Object* object = nullptr;  // of a `with`, or of variables from an eval
  bool isWith = false;
};
bool findBinding(VM& vm, Environment* env, String* name, Binding& out);

}  // namespace twb::js
