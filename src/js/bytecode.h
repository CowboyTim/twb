#pragma once

#include <memory>
#include <string>
#include <unordered_map>
#include <vector>

#include "js/ast.h"
#include "js/function.h"
#include "js/heap.h"
#include "js/object.h"

namespace twb::js {

// Instructions are 32-bit words. The first has the number of the instruction in
// its lowest byte and the operand `a` in the rest; the others are b, c, d, e.
// Operands are registers unless the name says otherwise. X(name, words)
#define TWB_JS_OPS(X)                                                                                               \
  X(Move, 2)               /* a = b */                                                                             \
  X(Constant, 2)           /* a = constants[b] */                                                                  \
  X(Int, 2)                /* a = b */                                                                             \
  X(LoadThis, 1) X(LoadCallee, 1) X(LoadNewTarget, 1) X(LoadHome, 1) X(LoadGlobalThis, 1)                          \
  X(Arguments, 3)          /* a = arguments; mapped to env b (-1: not) */                                          \
  X(Rest, 2)               /* a = [arguments from b on] */                                                         \
  X(NewEnv, 4)             /* a = environment with parent b, c slots, info constant d or -1 */                     \
  X(CopyEnv, 1)            /* a = copy of a */                                                                     \
  X(GetEnv, 4)             /* a = slot d of the environment c above b */                                           \
  X(GetEnvChecked, 5)      /* likewise; e: name, if it has no value yet */                                         \
  X(PutEnv, 4) X(PutEnvChecked, 5)                                                                                 \
  X(GetImport, 5)                                                                                                  \
  X(CheckTdz, 2)           /* throws if a is empty; b: name */                                                     \
  X(ThrowConst, 2)         /* b: name */                                                                           \
  X(GetGlobal, 3)          /* a = global b; cache c */                                                             \
  X(TypeofGlobal, 2) X(PutGlobal, 3) X(InitGlobal, 2) X(DeleteGlobal, 2)                                           \
  X(HasGlobal, 2)          /* a = whether global b can be resolved */                                              \
  X(CheckedPutGlobal, 3)   /* global b = a, if c says that it was there */                                         \
  X(DeclareGlobals, 2)     /* b: index of the declarations */                                                      \
  X(DeclareGlobalFunction, 2) X(DeclareEval, 2) X(DeclareEvalFunction, 2)                                          \
  X(DynGet, 3)             /* a = variable c, looked up by name from environment b */                              \
  X(DynTypeof, 3) X(DynGetThis, 3) /* a = its value, a + 1 = `this` for a call */                                  \
  X(DynResolve, 3) X(DynPut, 3) /* what b was resolved to, c: name = a */                                          \
  X(DynGetFrom, 3)         /* a = value of c at what b was resolved to; or, without the highest bit of c, */       \
                           /* from environment b, whether or not it has a value yet */                              \
  X(DynDelete, 3) X(DynInit, 3)                                                                                    \
  X(With, 3)               /* a = environment for object b, parent c */                                            \
  X(GetProperty, 4)        /* a = b.(name c); cache d */                                                           \
  X(PutProperty, 4)        /* a.(name b) = c; cache d */                                                           \
  X(GetIndex, 3) X(PutIndex, 3) X(DeleteIndex, 3)                                                                  \
  X(GetSuper, 4)           /* a = super(home b)[c], this d */                                                      \
  X(PutSuper, 4)           /* super(home a)[b] = c, this d */                                                      \
  X(DeleteSuper, 1)                                                                                                \
  X(NewPrivateName, 2) X(GetPrivate, 3) X(PutPrivate, 3) X(HasPrivate, 3) X(DefinePrivate, 3)                      \
  X(DefinePrivateMethod, 4) /* a[b] = c; d: attributes, or 16 getter, 32 setter */                                 \
  X(InitProperty, 4)       /* of literals: a.(name b) = c; cache d */                                              \
  X(InitIndex, 3) X(InitMethod, 4) /* a[b] = c; d: 1 getter, 2 setter, 4 enumerable */                             \
  X(InitSpread, 2) X(InitProto, 2)                                                                                 \
  X(ObjectRest, 4)         /* a = b without the c keys from d on */                                                \
  X(ArrayPush, 2) X(ArrayHole, 1) X(ArraySpread, 2)                                                                \
  X(ToPropertyKey, 2) X(ToKeyOf, 3) X(SuperBase, 2) X(SetFunctionName, 2) X(SetHome, 2)                                                          \
  X(NewObject, 1) X(NewArray, 2) X(NewRegExp, 3) X(Closure, 3) /* a = function b in environment c */               \
  X(Class, 4)              /* a, a + 1 = constructor, prototype; b: parent or -1; function c; environment d */     \
  X(SetFields, 2) X(InitFields, 2) /* runs those of constructor a for the new object b */                          \
  X(Template, 2)                                                                                                   \
  X(Add, 3) X(Sub, 3) X(Mul, 3) X(Div, 3) X(Mod, 3) X(Exp, 3) X(BitAnd, 3) X(BitOr, 3) X(BitXor, 3) X(Shl, 3)      \
  X(Shr, 3) X(UShr, 3)                                                                                             \
  X(Equal, 3) X(NotEqual, 3) X(StrictEqual, 3) X(StrictNotEqual, 3) X(Less, 3) X(LessEqual, 3) X(Greater, 3)       \
  X(GreaterEqual, 3) X(In, 3) X(InstanceOf, 3)                                                                     \
  X(Negate, 2) X(ToNumber, 2) X(Not, 2) X(BitNot, 2) X(Typeof, 2) X(ToNumeric, 2) X(Increment, 2) X(Decrement, 2)  \
  X(ToString, 2)                                                                                                   \
  X(Jump, 2)               /* to b, here and below as a position in the code */                                    \
  X(Loop, 2)               /* the same, backwards */                                                               \
  X(JumpTrue, 2) X(JumpFalse, 2) X(JumpNullish, 2) X(JumpNotNullish, 2) X(JumpUndefined, 2) X(JumpNotUndefined, 2) \
  X(JumpEmpty, 2) X(JumpIfInt, 3) /* if a is the integer c */                                                      \
  X(JumpNotLess, 3) X(JumpNotLessEqual, 3) X(JumpNotGreater, 3) X(JumpNotGreaterEqual, 3) /* a, c */               \
  X(Call, 3)               /* a = b(this b + 1, c arguments from b + 2 on) */                                      \
  X(CallSpread, 2)         /* arguments in the array b + 2 */                                                      \
  X(New, 3)                /* a = new b, for new.target b + 1 */                                                   \
  X(NewSpread, 2) X(DirectEval, 4) X(DirectEvalSpread, 4) X(SuperConstructor, 2) X(ForwardConstruct, 2)            \
  X(BindThis, 2)           /* throws unless a is empty, then a = b */                                              \
  X(CheckThis, 1)          /* throws if a is empty */                                                              \
  X(Import, 3) X(ImportMeta, 1)                                                                                    \
  X(Return, 1) X(CheckDerived, 2) /* a = what the constructor returns, with `this` in b */                         \
  X(Throw, 1) X(Catch, 1) X(ThrowType, 2) X(ThrowReference, 2)                                                     \
  X(CheckCoercible, 1) X(CheckObject, 1)                                                                           \
  X(GetIterator, 2)        /* a, a + 1, a + 2 = object, next, whether it is done */                                \
  X(GetAsyncIterator, 2)                                                                                           \
  X(IteratorStep, 3)       /* a = next of b, or jumps to c */                                                      \
  X(IteratorValue, 2)      /* a = next of b, or undefined */                                                       \
  X(IteratorRest, 2) X(IteratorNext, 2) /* a = the result object */                                                \
  X(IteratorUnwrap, 4)     /* a = value of result b, or jumps to d; iterator c */                                  \
  X(IteratorClose, 1) X(IteratorCloseQuiet, 1)                                                                     \
  X(IteratorReturn, 2)     /* a = result of return(), or empty if there is none */                                 \
  X(Delegate, 4)           /* a = result object; iterator b; value c, how it came d. Empty: done */                \
  X(IteratorDone, 3)       /* a = value of result b; jumps to c if it is not done */                               \
  X(ForIn, 2) X(ForInNext, 3)                                                                                      \
  X(StartGenerator, 1) X(StartAsync, 1)                                                                            \
  X(Yield, 3)              /* yields a; then a = what came, b = how: see ResumeMode; c: a is a result object, and throws are passed on too */   \
  X(Await, 1)

enum class Op : uint8_t {
#define X(name, words) name,
  TWB_JS_OPS(X)
#undef X
};

enum class ResumeMode : uint8_t { Next, Throw, Return };

// The text of a script, for functions that turn themselves into text and for
// positions in stack traces.
class Source final : public Cell {
 public:
  Source(std::u16string t, std::string n) : Source(std::move(t), n, n) {}
  Source(std::u16string t, std::string n, std::string b) : Cell(CellKind::Other), text(std::move(t)), name(std::move(n)), base(std::move(b)) {
    Heap::addExternal(static_cast<std::ptrdiff_t>(text.size() * 2));
  }
  ~Source() override { Heap::addExternal(-static_cast<std::ptrdiff_t>(text.size() * 2)); }
  std::pair<uint32_t, uint32_t> lineAndColumn(uint32_t pos);

  const std::u16string text;
  const std::string name;
  const std::string base;  // what import() is relative to; for eval() the script with it
  // Of a script that the host does not let the page see the errors of, as one of another origin loaded without CORS. Code
  // that eval() or Function() makes from it is muted too.
  bool isMuted = false;

 private:
  std::vector<uint32_t> lines_;
};

// The names in an Environment, for code that looks for them at run time.
class ScopeInfo final : public Cell {
 public:
  struct Entry {
    VarKind kind;
    uint32_t slot;
    bool isStatic;
  };
  ScopeInfo() : Cell(CellKind::Other) {}
  void trace(Tracer& t) override {
    for (const auto& [name, e] : names) t.visit(name);
  }
  std::unordered_map<String*, Entry> names;
  ScopeKind kind = ScopeKind::Block;
  FunctionKind functionKind = FunctionKind::Normal;  // of the function whose scope it is
  bool isFunction = false;                           // and that has its own `this`
  bool isParameters = false;                         // and has another scope for its variables
  bool hasVars = false, isStrict = false;
  int evalVarsSlot = -1;  // of an object with what eval has declared
};

// What an access to a property has found the last time.
struct Cache {
  enum Kind : uint8_t { None, Own, Prototype, Add, Binding } kind = None;
  uint32_t slot = 0;
  uint32_t epoch = 0;
  Shape* shape = nullptr;
  union {
    Object* holder;
    Shape* next;
    GlobalBinding* binding;
  };
  Cache() : holder(nullptr) {}
};

struct Handler {
  uint32_t from, to, target;
};

// The names that a script or an eval declares outside of itself.
struct Declarations {
  std::vector<String*> lexical, vars, functions;
  std::vector<bool> isConst;
};

class CodeBlock final : public Cell {
 public:
  CodeBlock() : Cell(CellKind::Other) {}
  void trace(Tracer& t) override;

  std::vector<uint32_t> code;
  ValueArray constants;
  std::vector<CodeBlock*> functions;
  std::vector<Cache> caches;
  std::vector<Handler> handlers;
  std::vector<std::pair<uint32_t, uint32_t>> positions;  // in the code and in the source
  std::vector<Declarations> declarations;
  std::vector<int32_t> mappedSlots;  // of the parameters, for Arguments

  String* name = nullptr;  // null for those without one
  Source* source = nullptr;
  Module* module = nullptr;
  uint32_t start = 0, end = 0;  // in the source
  uint32_t registers = 0, parameters = 0, length = 0;
  FunctionKind kind = FunctionKind::Normal;
  bool isAsync = false, isGenerator = false, isStrict = false;
  bool needsArguments = false;  // more of them than there are parameters

  bool isClassConstructor() const { return kind == FunctionKind::Constructor || kind == FunctionKind::DerivedConstructor; }
  bool canConstruct() const { return isClassConstructor() || (kind == FunctionKind::Normal && !isAsync && !isGenerator); }
  uint32_t positionAt(uint32_t pc) const;
};

// Compiles all functions of a program. For modules, `setup` gets the code that
// creates the functions at the top, which happens earlier than the rest.
CodeBlock* compile(VM& vm, Program& program, Source* source, Module* module, CodeBlock** setup, ScopeInfo** info);

}  // namespace twb::js
