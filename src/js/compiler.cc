#include <algorithm>
#include <functional>

#include "base/log.h"
#include "js/bigint.h"
#include "js/bytecode.h"
#include "js/operations.h"

namespace twb::js {
namespace {

constexpr int kAny = -1;       // let the compiler choose the register
constexpr int kFrameEnv = -1;  // the environment that the function was created in

// Functions that are still to be compiled, and what they share.
struct Shared {
  VM& vm;
  Program& program;
  Source* source;
  Module* module;
  std::vector<std::pair<FunctionNode*, CodeBlock*>> queue;
};

class Compiler {
 public:
  Compiler(Shared& shared, FunctionNode* fn, CodeBlock* out)
      : s_(shared), vm_(shared.vm), n_(shared.vm.names), fn_(fn), out_(*out), isStrict_(fn->isStrict) {}

  void function();
  void program(CodeBlock* setup, ScopeInfo** info);

 private:
  using Label = std::vector<uint32_t>;  // words that wait for a position

  // Something that a jump out of it has to take care of.
  struct Control {
    enum Kind : uint8_t { Loop, Switch, Labelled, Finally, Iterator, AsyncIterator } kind;
    std::vector<String*> labels;
    Label breaks, continues;
    int iterator = -1;
    bool ownsIterator = false;  // a loop whose iterator is the control right above
    // Of a finally: how it was entered, and with what.
    int type = -1, value = -1;
    Label entries;
    struct Exit {
      enum Kind : uint8_t { Return, Break, Continue } kind;
      size_t target;
    };
    std::vector<Exit> exits;
    // The part of the code whose exceptions it handles.
    bool hasRegion = false;
    uint32_t regionStart = 0;
    std::vector<size_t> regions;  // in `handlers`, to get their target
  };
  // Frees the registers that were taken since.
  struct Temps {
    explicit Temps(Compiler& c) : compiler(c), before(c.top_) {}
    ~Temps() { compiler.top_ = before; }
    Compiler& compiler;
    const int before;
  };

  // ---- Code ----

  static uint32_t u(int i) { return static_cast<uint32_t>(i); }
  uint32_t here() const { return static_cast<uint32_t>(out_.code.size()); }
  template <typename... Words>
  void emit(Op op, int a, Words... words) {
    out_.code.push_back(static_cast<uint32_t>(op) | u(a) << 8);
    (out_.code.push_back(static_cast<uint32_t>(words)), ...);
  }
  // The position to jump to is the last word.
  template <typename... Words>
  void jump(Op op, Label& to, int a = 0, Words... words) {
    emit(op, a, words..., 0);
    to.push_back(here() - 1);
  }
  void land(Label& l) {
    for (const uint32_t at : l) out_.code[at] = here();
    l.clear();
  }
  void loopTo(uint32_t target) { emit(Op::Loop, 0, target); }
  void mark(uint32_t pos) {
    auto& p = out_.positions;
    if (!p.empty() && p.back().first == here()) p.pop_back();
    if (p.empty() || p.back().second != pos) p.emplace_back(here(), pos);
  }
  int temp() {
    const int r = top_++;
    if (top_ > 1 << 23) fail();
    out_.registers = std::max(out_.registers, u(top_));
    return r;
  }
  int temps(int count) {
    const int r = top_;
    top_ += count - 1;
    temp();
    return r;
  }
  int target(int dst) { return dst == kAny ? temp() : dst; }
  void fail() {
    if (!vm_.hasException()) vm_.throwRangeError("the function is too large");
  }

  int constant(Value v) {
    const auto [it, isNew] = constantIndex_.emplace(v.bits(), static_cast<int>(out_.constants.size()));
    if (isNew) out_.constants.push(v);
    return it->second;
  }
  int name(String* s) { return constant(s); }
  int cache() {
    out_.caches.emplace_back();
    return static_cast<int>(out_.caches.size()) - 1;
  }
  int load(Value v, int dst) {
    dst = target(dst);
    if (v.isInt()) {
      emit(Op::Int, dst, v.asInt());
    } else {
      emit(Op::Constant, dst, constant(v));
    }
    return dst;
  }
  void move(int dst, int src) {
    if (dst != src) emit(Op::Move, dst, src);
  }

  // ---- Scopes ----

  static bool needsEnvironment(const Scope* s) {
    if (s->kind == ScopeKind::Script) return false;
    if (s->kind == ScopeKind::Module || s->hasSloppyEval) return true;
    return std::any_of(s->vars.begin(), s->vars.end(), [](const Variable& v) { return v.isCaptured; });
  }
  // Sloppy code of an eval declares its variables further out.
  static bool isTransparent(const Scope* s) { return s->kind == ScopeKind::Eval && !s->function->isStrict; }
  void enterScope(Scope* s);
  void leaveScope(Scope* s) { scope_ = s->parent; }
  ScopeInfo* infoFor(Scope* s);
  int currentEnv() const {
    for (const Scope* s = scope_; s; s = s->parent) {
      if (s->envReg != kFrameEnv && s->function == fn_) return s->envReg;
      if (s->function != fn_) break;
    }
    return kFrameEnv;
  }

  struct Access {
    enum Kind : uint8_t { Register, Slot, Global, Dynamic } kind = Global;
    Variable* variable = nullptr;
    int env = kFrameEnv, hops = 0;
    bool check = false;  // whether it may not have a value yet
  };
  Access find(String* name, uint32_t pos, Scope* from = nullptr);
  int read(const Access& a, String* name, int dst, bool isTypeof = false);
  // `isInit`: the declaration itself gives it the value.
  void write(const Access& a, String* name, int value, bool isInit);
  void initialise(String* name, int value) { write(find(name, UINT32_MAX - 1), name, value, true); }
  int readHidden(const char* text, int dst) {
    String* s = vm_.key(text).string();
    return read(find(s, 0), s, dst);
  }
  int readThis(uint32_t, int dst);

  // ---- Functions ----

  CodeBlock* child(FunctionNode* fn);
  int closure(FunctionNode* fn, int dst);
  void declareFunctions(Node* const* list, uint32_t count);
  void parameters();
  void variablesOf(Scope* s);
  void bodyOf(Node* body);

  // ---- Statements ----

  void statement(Node* n);
  void statements(Node* const* list, uint32_t count) {
    for (uint32_t i = 0; i < count && !vm_.hasException(); ++i) statement(list[i]);
  }
  void blockIn(Scope* s, Node* const* list, uint32_t count);
  void ifStatement(Node* n);
  void loop(Node* n);
  void forIn(Node* n);
  void forOf(Node* n);
  void tryStatement(Node* n);
  void switchStatement(Node* n);
  void declaration(Node* n);
  void labelled(Node* n);
  void noResult() {
    if (result_ >= 0) emit(Op::Constant, result_, constant(Value()));
  }

  // ---- Leaving ----

  Control& push(Control::Kind kind) {
    controls_.emplace_back().kind = kind;
    if (kind == Control::Loop) std::swap(controls_.back().labels, pendingLabels_);
    pendingLabels_.clear();
    return controls_.back();
  }
  void openRegion(Control& c) {
    c.hasRegion = true;
    c.regionStart = here();
  }
  void closeRegion(Control& c) {
    if (!c.hasRegion || c.regionStart == here()) return;
    c.regions.push_back(out_.handlers.size());
    out_.handlers.push_back({c.regionStart, here(), 0});
  }
  // From here on exceptions come to what is emitted next.
  void landRegions(const std::vector<size_t>& regions) {
    for (const size_t i : regions) out_.handlers[i].target = here();
  }
  void leaveTo(size_t target, Control::Exit exit, int value);
  void returnValue(int value);
  void breakTo(const Node* n);
  void closeAsyncIterator(int iterator, bool isQuiet);

  // ---- Expressions ----

  // The register that has the value; that of a variable if `dst` is kAny.
  int expression(Node* n, int dst = kAny);
  int expressionTo(Node* n, int dst) {
    const int r = expression(n, dst);
    move(dst, r);
    return dst;
  }
  // Keeps its value even if `later` changes a variable.
  int stable(Node* n, const Node* later);
  static bool isLeaf(const Node* n) {
    switch (n->kind) {
      case NodeKind::Number: case NodeKind::String: case NodeKind::Null: case NodeKind::True: case NodeKind::False:
      case NodeKind::Identifier: case NodeKind::This: case NodeKind::Function: return true;
      case NodeKind::Member: return isLeaf(n->a);
      case NodeKind::Index: return isLeaf(n->a) && isLeaf(n->b);
      default: return false;
    }
  }
  int binaryOperation(Node* n, int dst);
  int logical(Node* n, int dst);
  int assignment(Node* n, int dst);
  int update(Node* n, int dst);
  int call(Node* n, int dst);
  int newObject(Node* n, int dst);
  int superCall(Node* n, int dst);
  int array(Node* n, int dst);
  int object(Node* n, int dst);
  int classLiteral(Node* n, int dst, String* givenName, int nameReg = -1);
  int templateLiteral(Node* n, int dst);
  int taggedTemplate(Node* n, int dst);
  int yield(Node* n, int dst);
  int yieldDelegate(Node* n, int dst);
  int member(Node* n, int dst, int thisReg = -1);
  int deleteOf(Node* n, int dst);
  int classFunction(Node* n, int env);
  void condition(Node* n, Label& to, bool when);
  void arguments(Node* n, int first);
  void arrayFrom(Node* const* list, uint32_t count, int dst);
  bool hasSpread(const Node* n) const {
    return std::any_of(n->list, n->list + n->count, [](const Node* a) { return a->kind == NodeKind::Spread; });
  }
  int named(Node* n, String* name, int dst);         // functions without a name get this one
  int namedBy(Node* n, int nameReg, int dst);        // or the one in the register
  static bool isAnonymous(const Node* n) {
    return (n->kind == NodeKind::Function && !n->fn->name) || (n->kind == NodeKind::Class && !n->atom);
  }
  int propertyKey(Node* property, int dst);
  // What comes back from a yield may be a request to return.
  void afterYield(int value, int mode, bool isAwaited);
  void await(int r) { emit(Op::Await, r); }

  // ---- Assigning ----

  // What an assignment goes to, looked at before the value is known.
  struct Target {
    enum Kind : uint8_t { None, Variable, Property, Index, Private, Super, Pattern } kind = None;
    Access access;
    String* name = nullptr;
    Node* node = nullptr;
    int object = -1, key = -1, self = -1;
    int reference = -1;  // what a name was resolved to
  };
  Target prepare(Node* n, const Node* later = nullptr);
  void keyOnce(Target& t);
  int load(const Target& t, int dst);
  void store(const Target& t, int value);
  enum class Mode : uint8_t { Assign, Init, Var };
  void assignPattern(Node* n, int value, Mode mode);
  void assignElement(Node* n, int value, Mode mode);
  void arrayPattern(Node* n, int value, Mode mode);
  void objectPattern(Node* n, int value, Mode mode);

  Shared& s_;
  VM& vm_;
  const VM::Names& n_;
  FunctionNode* const fn_;
  CodeBlock& out_;
  const bool isStrict_;
  Scope* scope_ = nullptr;
  int top_ = 0;
  int result_ = -1;  // for scripts: the value of the last statement
  std::vector<Control> controls_;
  std::vector<String*> pendingLabels_;
  std::vector<Label*> chains_;
  std::unordered_map<uint64_t, int> constantIndex_;
};

// ---- Scopes ----

ScopeInfo* Compiler::infoFor(Scope* s) {
  auto* info = vm_.heap().make<ScopeInfo>();
  info->kind = s->kind;
  info->hasVars = s->hasVars() && !isTransparent(s);
  info->isStrict = s->isStrict || s->function->isStrict;
  info->isFunction = s->kind == ScopeKind::Function && !s->function->isArrow();
  info->functionKind = s->function->kind;
  info->isParameters = s->kind == ScopeKind::Function && s->function->bodyScope;
  info->evalVarsSlot = s->evalVarsSlot;
  for (const Variable& v : s->vars) {
    if (v.slot >= 0) info->names[v.name] = {v.kind, u(v.slot), v.isStaticPrivate};
  }
  return info;
}

void Compiler::enterScope(Scope* s) {
  scope_ = s;
  s->envReg = kFrameEnv;
  if (needsEnvironment(s)) {
    const bool isWhole = s->isDynamic || s->kind == ScopeKind::Module;
    for (Variable& v : s->vars) {
      if (v.isCaptured) v.slot = static_cast<int>(s->slotCount++);
    }
    if (s->hasSloppyEval && !isTransparent(s)) s->evalVarsSlot = static_cast<int>(s->slotCount++);
    const int parent = [&] {
      scope_ = s->parent;
      const int e = scope_ && scope_->function == fn_ ? currentEnv() : kFrameEnv;
      scope_ = s;
      return e;
    }();
    if (s->kind != ScopeKind::Module) {
      s->envReg = temp();
      emit(Op::NewEnv, s->envReg, parent, s->slotCount, isWhole ? constant(Value::cell(infoFor(s))) : -1);
    }
  }
  for (Variable& v : s->vars) {
    if (v.isCaptured || v.kind == VarKind::Parameter || s->kind == ScopeKind::Script) continue;
    v.reg = temp();
    if (v.hasTdz) emit(Op::Constant, v.reg, constant(Value::empty()));
  }
}

Compiler::Access Compiler::find(String* name, uint32_t pos, Scope* from) {
  Access a;
  bool isOwn = true;  // still within this function
  int env = kFrameEnv, hops = 0;
  const bool isPrivate = !name->empty() && (*name)[0] == '#';
  bool skipsClass = false;
  for (Scope* s = from ? from : scope_; s; s = s->parent) {
    if (s->function != fn_ && isOwn) {
      isOwn = false;
      env = kFrameEnv;
    }
    const bool hasEnv = s->kind == ScopeKind::With || needsEnvironment(s);
    if (hasEnv && isOwn) env = s->envReg;
    Variable* v = isPrivate && s->kind == ScopeKind::Class && skipsClass ? nullptr : s->find(name);
    if (s->kind == ScopeKind::Class) skipsClass = false;
    skipsClass |= s->isHeritage;
    const bool isOutside = s->kind == ScopeKind::Script ||
                           (isTransparent(s) && v && (v->kind == VarKind::Var || v->kind == VarKind::Function));
    if (v && !isOutside) {
      a.variable = v;
      a.kind = v->isCaptured ? Access::Slot : Access::Register;
      a.env = env;
      a.hops = hops;
      a.check = v->hasTdz && (!isOwn || pos < v->initPos || s->isSwitch);
      return a;
    }
    if (s->kind == ScopeKind::With || (s->hasSloppyEval && s->kind != ScopeKind::Script)) {
      a.kind = Access::Dynamic;
      a.env = env;
      return a;
    }
    if (hasEnv && !isOwn) ++hops;
  }
  const bool isEval = s_.program.kind == ProgramKind::Eval && s_.program.context.isDirect;
  a.kind = isEval ? Access::Dynamic : Access::Global;
  return a;
}

int Compiler::read(const Access& a, String* s, int dst, bool isTypeof) {
  switch (a.kind) {
    case Access::Register:
      if (a.check) emit(Op::CheckTdz, a.variable->reg, name(s));
      if (dst == kAny) return a.variable->reg;
      move(dst, a.variable->reg);
      return dst;
    case Access::Slot:
      dst = target(dst);
      if (a.variable->kind == VarKind::Import) {
        emit(Op::GetImport, dst, a.env, a.hops, a.variable->slot, name(s));
      } else if (a.check) {
        emit(Op::GetEnvChecked, dst, a.env, a.hops, a.variable->slot, name(s));
      } else {
        emit(Op::GetEnv, dst, a.env, a.hops, a.variable->slot);
      }
      return dst;
    case Access::Global:
      dst = target(dst);
      if (isTypeof) {
        emit(Op::TypeofGlobal, dst, name(s));
      } else {
        emit(Op::GetGlobal, dst, name(s), cache());
      }
      return dst;
    case Access::Dynamic:
      dst = target(dst);
      emit(isTypeof ? Op::DynTypeof : Op::DynGet, dst, a.env, name(s));
      return dst;
  }
  return dst;
}

void Compiler::write(const Access& a, String* s, int value, bool isInit) {
  const Variable* v = a.variable;
  if (v && !isInit) {
    if (v->kind == VarKind::FunctionName && !isStrict_) return;
    if (v->kind == VarKind::Const || v->kind == VarKind::Import || v->kind == VarKind::FunctionName ||
        (v->kind == VarKind::Class && v->scope->kind == ScopeKind::Class)) {
      if (v->kind != VarKind::Import && a.check) read(a, s, kAny);
      emit(Op::ThrowConst, 0, name(s));
      return;
    }
  }
  switch (a.kind) {
    case Access::Register:
      if (!isInit && a.check) emit(Op::CheckTdz, v->reg, name(s));
      move(v->reg, value);
      return;
    case Access::Slot:
      if (!isInit && a.check) {
        emit(Op::PutEnvChecked, value, a.env, a.hops, v->slot, name(s));
      } else {
        emit(Op::PutEnv, value, a.env, a.hops, v->slot);
      }
      return;
    case Access::Global:
      if (isInit) {
        emit(Op::InitGlobal, value, name(s));
      } else {
        emit(Op::PutGlobal, value, name(s), cache());
      }
      return;
    case Access::Dynamic: {
      Temps t(*this);
      const int r = temp();
      emit(Op::DynResolve, r, a.env, name(s));
      emit(Op::DynPut, value, r, name(s));
      return;
    }
  }
}

int Compiler::readThis(uint32_t, int dst) {
  String* s = n_.this_.string();
  const Access a = find(s, 0);
  if (a.kind == Access::Global) {
    dst = target(dst);
    if (s_.program.kind == ProgramKind::Module) return load(Value(), dst);
    emit(Op::LoadGlobalThis, dst);
    return dst;
  }
  if (a.kind == Access::Dynamic) {
    dst = target(dst);
    emit(Op::DynGet, dst, a.env, name(s));
    return dst;
  }
  Access plain = a;
  plain.check = false;
  const int r = read(plain, s, dst);
  if (a.variable->hasTdz) emit(Op::CheckThis, r);
  return r;
}

// ---- Functions ----

CodeBlock* Compiler::child(FunctionNode* fn) {
  auto* code = vm_.heap().make<CodeBlock>();
  code->name = fn->name;
  code->source = s_.source;
  code->module = s_.module;
  code->start = fn->pos;
  code->end = fn->end;
  code->length = fn->length;
  code->kind = fn->kind;
  code->isAsync = fn->isAsync;
  code->isGenerator = fn->isGenerator;
  code->isStrict = fn->isStrict;
  out_.functions.push_back(code);
  s_.queue.emplace_back(fn, code);
  return code;
}

int Compiler::closure(FunctionNode* fn, int dst) {
  child(fn);
  dst = target(dst);
  emit(Op::Closure, dst, out_.functions.size() - 1, currentEnv());
  return dst;
}

// Those at the top of a block or function are there from the start.
void Compiler::declareFunctions(Node* const* list, uint32_t count) {
  for (uint32_t i = 0; i < count; ++i) {
    const Node* n = list[i];
    while (n->kind == NodeKind::Labelled) n = n->a;
    if (n->kind != NodeKind::FunctionDeclaration) continue;
    Temps t(*this);
    initialise(n->atom, closure(n->fn, kAny));
  }
}

void Compiler::variablesOf(Scope* s) {
  int undefined = -1;
  for (const Variable& v : s->vars) {
    if (v.kind != VarKind::Var && v.kind != VarKind::Function) continue;
    const Variable* parameter = s->kind == ScopeKind::Body ? s->parent->find(v.name) : nullptr;
    if (v.kind == VarKind::Var && v.name == n_.arguments.string() && s->kind == ScopeKind::Function && !fn_->isArrow()) continue;
    Temps t(*this);
    if (parameter && parameter->kind != VarKind::FunctionName) {
      Access outer = find(v.name, UINT32_MAX - 1, s->parent);
      initialise(v.name, read(outer, v.name, kAny));
      continue;
    }
    if (!v.isCaptured) {
      load(Value(), v.reg);
      continue;
    }
    undefined = load(Value(), kAny);
    initialise(v.name, undefined);
  }
}

void Compiler::parameters() {
  Scope* s = fn_->scope;
  const bool hasTdz = fn_->hasParamExpressions;
  const auto count = static_cast<int>(fn_->paramCount);
  if (Variable* a = s->find(n_.arguments.string()); a && a->kind == VarKind::Var && !fn_->isArrow()) {
    // Not if it is just a variable of that name.
    out_.needsArguments = true;
    const bool isMapped = !isStrict_ && fn_->hasSimpleParams;
    if (isMapped) {
      for (int i = 0; i < count; ++i) {
        Node* p = fn_->params[i];
        bool isLast = true;
        for (int k = i + 1; k < count; ++k) isLast &= fn_->params[k]->atom != p->atom;
        const Variable* v = s->find(p->atom);
        out_.mappedSlots.push_back(isLast && v->isCaptured ? v->slot : -1);
      }
    }
    Temps t(*this);
    const int r = temp();
    emit(Op::Arguments, r, isMapped ? currentEnv() : kFrameEnv, isMapped);
    initialise(a->name, r);
  }
  for (Variable& v : s->vars) {
    if (v.kind != VarKind::Parameter) continue;
    v.hasTdz = hasTdz;
    if (v.isCaptured) continue;
    if (!hasTdz) continue;
    v.reg = temp();
    emit(Op::Constant, v.reg, constant(Value::empty()));
  }
  for (int i = 0; i < count; ++i) {
    Node* p = fn_->params[i];
    if (!hasTdz && p->kind == NodeKind::Identifier) {
      Variable* v = s->find(p->atom);
      if (v->isCaptured) {
        initialise(p->atom, i);
      } else {
        v->reg = i;  // the last one of that name counts
      }
      continue;
    }
    Temps t(*this);
    if (p->kind == NodeKind::Spread) {
      out_.needsArguments = true;
      const int r = temp();
      emit(Op::Rest, r, i);
      if (!hasTdz && !s->find(p->a->atom)->isCaptured) {
        s->find(p->a->atom)->reg = i;
        out_.registers = std::max(out_.registers, u(i + 1));
        move(i, r);
      } else {
        assignPattern(p->a, r, Mode::Init);
      }
      continue;
    }
    assignElement(p, i, Mode::Init);
  }
}

void Compiler::function() {
  Scope* s = fn_->scope;
  // Rest parameters are not among those that arguments are copied for.
  out_.parameters = fn_->paramCount;
  if (fn_->paramCount > 0 && fn_->params[fn_->paramCount - 1]->kind == NodeKind::Spread) --out_.parameters;
  temps(std::max(static_cast<int>(fn_->paramCount), 1));
  mark(fn_->pos);
  if (fn_->isAsync && !fn_->isGenerator) emit(Op::StartAsync, 0);
  enterScope(s);
  for (const Variable& v : s->vars) {
    Temps t(*this);
    const Chars text = v.name->chars();
    if (v.kind == VarKind::This && !v.hasTdz) {
      const int r = temp();
      emit(Op::LoadThis, r);
      initialise(v.name, r);
    } else if (v.kind == VarKind::Hidden) {
      const int r = temp();
      emit(text == Chars("%home") ? Op::LoadHome : text == Chars("%func") ? Op::LoadCallee : Op::LoadNewTarget, r);
      initialise(v.name, r);
    } else if (v.kind == VarKind::FunctionName) {
      const int r = temp();
      emit(Op::LoadCallee, r);
      initialise(v.name, r);
    }
  }
  if (fn_->kind == FunctionKind::Constructor) {
    Temps t(*this);
    const int f = temp(), self = temp();
    emit(Op::LoadCallee, f);
    emit(Op::LoadThis, self);
    emit(Op::InitFields, f, self);
  }
  parameters();
  if (fn_->bodyScope) {
    enterScope(fn_->bodyScope);
    variablesOf(fn_->bodyScope);
  } else {
    variablesOf(s);
  }
  Node* body = fn_->body;
  if (!fn_->isExpressionBody && fn_->kind != FunctionKind::FieldInit) declareFunctions(body->list, body->count);
  if (fn_->isGenerator) emit(Op::StartGenerator, 0);
  bodyOf(body);
  const int r = load(Value(), kAny);
  if (fn_->kind == FunctionKind::DerivedConstructor) {
    returnValue(r);
  } else {
    emit(Op::Return, r);
  }
}

void Compiler::bodyOf(Node* body) {
  if (fn_->isExpressionBody) {
    const int r = expression(body);
    emit(Op::Return, r);
    return;
  }
  if (fn_->kind != FunctionKind::FieldInit) return statements(body->list, body->count);
  // The fields of a class, in order. `this` is the new object, or the class.
  for (uint32_t i = 0; i < body->count && !vm_.hasException(); ++i) {
    Node* f = body->list[i];
    Temps t(*this);
    if (f->kind == NodeKind::StaticBlock) {
      enterScope(f->scope);
      variablesOf(f->scope);
      declareFunctions(f->list, f->count);
      statements(f->list, f->count);
      leaveScope(f->scope);
      continue;
    }
    mark(f->pos);
    int self = temp();
    emit(Op::LoadThis, self);
    if (f->kind == NodeKind::Property) {
      const int key = read(find(f->atom, UINT32_MAX - 1), f->atom, temp());
      const int method = read(find(f->atom2, UINT32_MAX - 1), f->atom2, temp());
      emit(Op::DefinePrivateMethod, self, key, method, f->has(kGetter) ? 16 : f->has(kSetter) ? 32 : 0);
      continue;
    }
    const int key = temp(), value = temp();
    if (f->has(kPrivate)) {
      read(find(f->atom, UINT32_MAX - 1), f->atom, key);
    } else if (f->has(kComputed)) {
      read(find(f->atom2, UINT32_MAX - 1), f->atom2, key);
    } else {
      load(vm_.key(f->a->atom).toValue(vm_), key);
    }
    if (!f->b) {
      load(Value(), value);
    } else if (f->has(kComputed)) {
      namedBy(f->b, key, value);
    } else {
      named(f->b, f->a->atom, value);
    }
    if (f->has(kPrivate)) {
      emit(Op::DefinePrivate, self, key, value);
    } else {
      emit(Op::InitIndex, self, key, value);
    }
  }
}

void Compiler::program(CodeBlock* setup, ScopeInfo** info) {
  Scope* s = fn_->scope;
  Node* body = fn_->body;
  const bool isModule = s->kind == ScopeKind::Module;
  temp();
  if (fn_->isAsync) emit(Op::StartAsync, 0);
  if (!isModule) {
    result_ = temp();
    noResult();
  }
  if (setup) {
    enterScope(s);
    *info = infoFor(s);
    // Everything lives in the environment, so another piece of code can do it.
    Compiler c(s_, fn_, setup);
    c.temp();
    c.scope_ = s;
    c.variablesOf(s);
    c.declareFunctions(body->list, body->count);
    c.emit(Op::Return, c.load(Value(), kAny));
  } else {
    // Whatever is declared outside of the code.
    const bool isLocal = s->kind == ScopeKind::Eval && isStrict_;
    if (!isLocal) {
      Declarations d;
      for (const Variable& v : s->vars) {
        if (v.kind == VarKind::Function) d.functions.push_back(v.name);
        if (v.kind == VarKind::Var) d.vars.push_back(v.name);
        if (s->kind == ScopeKind::Script && (v.kind == VarKind::Let || v.kind == VarKind::Const || v.kind == VarKind::Class)) {
          d.lexical.push_back(v.name);
          d.isConst.push_back(v.kind == VarKind::Const);
        }
      }
      if (!d.functions.empty() || !d.vars.empty() || !d.lexical.empty()) {
        out_.declarations.push_back(std::move(d));
        emit(s_.program.kind == ProgramKind::Eval ? Op::DeclareEval : Op::DeclareGlobals, 0, 0);
      }
    }
    if (!isLocal && s->kind == ScopeKind::Eval) {
      // Nobody may find them in here.
      for (Variable& v : s->vars) {
        if (v.kind == VarKind::Var || v.kind == VarKind::Function) v.isCaptured = false;
      }
    }
    enterScope(s);
    if (isLocal) {
      variablesOf(s);
      declareFunctions(body->list, body->count);
    } else {
      // The last function of a name wins, and is the only one that is seen.
      for (uint32_t i = 0; i < body->count; ++i) {
        const Node* n = body->list[i];
        while (n->kind == NodeKind::Labelled) n = n->a;
        if (n->kind != NodeKind::FunctionDeclaration) continue;
        Temps t(*this);
        const int f = closure(n->fn, kAny);
        emit(s_.program.kind == ProgramKind::Eval ? Op::DeclareEvalFunction : Op::DeclareGlobalFunction, f, name(n->atom));
      }
    }
  }
  statements(body->list, body->count);
  emit(Op::Return, isModule ? load(Value(), kAny) : result_);
}

// ---- Leaving ----

// Jumps out of everything above controls_[target], cleaning up on the way.
void Compiler::leaveTo(size_t target, Control::Exit exit, int value) {
  const size_t count = controls_.size();
  size_t reopen = count;
  // The next round of for...of goes on with the same iterator.
  if (exit.kind == Control::Exit::Continue && controls_[target].ownsIterator) ++target;
  for (size_t i = count; i-- > target;) {
    if (i == target && exit.kind != Control::Exit::Return) break;
    // What happens from here on is no longer within it.
    closeRegion(controls_[i]);
    reopen = i;
    if (controls_[i].kind == Control::Iterator) {
      emit(Op::IteratorClose, controls_[i].iterator);
    } else if (controls_[i].kind == Control::AsyncIterator) {
      closeAsyncIterator(controls_[i].iterator, false);
    } else if (controls_[i].kind == Control::Finally) {
      Control& f = controls_[i];
      auto it = std::find_if(f.exits.begin(), f.exits.end(), [&](const auto& e) { return e.kind == exit.kind && e.target == exit.target; });
      const auto id = static_cast<int>(it - f.exits.begin());
      if (it == f.exits.end()) f.exits.push_back(exit);
      if (value >= 0) move(f.value, value);
      emit(Op::Int, f.type, id + 2);
      jump(Op::Jump, f.entries);
      for (size_t k = reopen; k < count; ++k) {
        if (controls_[k].hasRegion) controls_[k].regionStart = here();
      }
      return;
    }
  }
  if (exit.kind == Control::Exit::Return) {
    if (fn_->kind == FunctionKind::DerivedConstructor) {
      Temps t(*this);
      const int r = temp();
      move(r, value);
      Access a = find(n_.this_.string(), 0);
      int self = -1;
      if (a.kind == Access::Register) {
        self = a.variable->reg;
      } else if (a.variable) {
        a.check = false;
        self = read(a, n_.this_.string(), temp());
      } else {
        self = load(Value::empty(), temp());
      }
      emit(Op::CheckDerived, r, self);
      emit(Op::Return, r);
    } else {
      emit(Op::Return, value);
    }
  } else {
    Control& c = controls_[exit.target];
    jump(Op::Jump, exit.kind == Control::Exit::Break ? c.breaks : c.continues);
  }
  for (size_t k = reopen; k < count; ++k) {
    if (controls_[k].hasRegion) controls_[k].regionStart = here();
  }
}

void Compiler::returnValue(int value) { leaveTo(0, {Control::Exit::Return, 0}, value); }

void Compiler::breakTo(const Node* n) {
  const bool isBreak = n->kind == NodeKind::Break;
  for (size_t i = controls_.size(); i-- > 0;) {
    const Control& c = controls_[i];
    const bool hasLabel = n->atom && std::find(c.labels.begin(), c.labels.end(), n->atom) != c.labels.end();
    const bool isTarget = n->atom ? hasLabel && (isBreak || c.kind == Control::Loop)
                                  : c.kind == Control::Loop || (isBreak && c.kind == Control::Switch);
    if (isTarget) return leaveTo(i, {isBreak ? Control::Exit::Break : Control::Exit::Continue, i}, -1);
  }
}

void Compiler::closeAsyncIterator(int iterator, bool isQuiet) {
  Temps t(*this);
  const int r = temp();
  Label done;
  const uint32_t start = here();
  emit(Op::IteratorReturn, r, iterator);
  jump(Op::JumpEmpty, done, r);
  await(r);
  if (!isQuiet) emit(Op::CheckObject, r);
  if (isQuiet) {
    const uint32_t end = here();
    jump(Op::Jump, done);
    out_.handlers.push_back({start, end, here()});
    emit(Op::Catch, r);
  }
  land(done);
}

// ---- Statements ----

void Compiler::blockIn(Scope* s, Node* const* list, uint32_t count) {
  Temps t(*this);
  if (s) enterScope(s);
  declareFunctions(list, count);
  statements(list, count);
  if (s) leaveScope(s);
}

void Compiler::statement(Node* n) {
  if (!vm_.checkStack()) return;
  Temps t(*this);
  mark(n->pos);
  // Labels belong to the statement right behind them.
  if (n->kind != NodeKind::Labelled && n->kind != NodeKind::For && n->kind != NodeKind::ForIn && n->kind != NodeKind::ForOf &&
      n->kind != NodeKind::While && n->kind != NodeKind::DoWhile) {
    pendingLabels_.clear();
  }
  switch (n->kind) {
    case NodeKind::Expression:
      if (result_ >= 0) {
        expressionTo(n->a, result_);
      } else {
        expression(n->a);
      }
      return;
    case NodeKind::Var: return declaration(n);
    case NodeKind::Block: return blockIn(n->scope, n->list, n->count);
    case NodeKind::If: return ifStatement(n);
    case NodeKind::For:
    case NodeKind::While:
    case NodeKind::DoWhile: return loop(n);
    case NodeKind::ForIn: return forIn(n);
    case NodeKind::ForOf: return forOf(n);
    case NodeKind::Return: {
      int r = n->a ? expression(n->a, kAny) : load(Value(), kAny);
      if (fn_->isAsync && fn_->isGenerator && n->a) {
        const int own = temp();
        move(own, r);
        r = own;
        await(r);
      }
      return returnValue(r);
    }
    case NodeKind::Break:
    case NodeKind::Continue: return breakTo(n);
    case NodeKind::Throw: {
      const int r = expression(n->a);
      mark(n->pos);
      emit(Op::Throw, r);
      return;
    }
    case NodeKind::Try: return tryStatement(n);
    case NodeKind::Switch: return switchStatement(n);
    case NodeKind::Labelled: return labelled(n);
    case NodeKind::With: {
      const int object = expression(n->a);
      noResult();
      const int env = temp();
      emit(Op::With, env, object, currentEnv());
      n->scope->envReg = env;
      scope_ = n->scope;
      statement(n->d);
      leaveScope(n->scope);
      return;
    }
    case NodeKind::FunctionDeclaration: {
      if (!n->has(kHoisted)) return;
      // The function that was set up at the start of the block becomes visible.
      const int f = read(find(n->atom, UINT32_MAX - 1), n->atom, kAny);
      Scope* s = scope_;
      while (!s->hasVars()) s = s->parent;
      Access outer = find(n->atom, UINT32_MAX - 1, s);
      write(outer, n->atom, f, outer.kind == Access::Register || outer.kind == Access::Slot);
      return;
    }
    case NodeKind::ClassDeclaration: {
      const bool isDefault = n->atom == n_.starDefault.string();
      const int c = classLiteral(n->a, kAny, isDefault ? n_.default_.string() : n->atom);
      return initialise(n->atom, c);
    }
    default: return;
  }
}

void Compiler::declaration(Node* n) {
  const auto kind = static_cast<VarKind>(n->op);
  for (uint32_t i = 0; i < n->count; ++i) {
    Temps t(*this);
    const Node* d = n->list[i];
    mark(d->pos);
    if (d->a->kind != NodeKind::Identifier) {
      const int v = expression(d->b, temp());
      assignPattern(d->a, v, kind == VarKind::Var ? Mode::Var : Mode::Init);
      continue;
    }
    String* const s = d->a->atom;
    if (!d->b && kind == VarKind::Var) continue;
    String* const functionName = s == n_.starDefault.string() ? n_.default_.string() : s;
    // Straight into the variable, unless the value looks at it.
    Access a = find(s, kind == VarKind::Var ? d->pos : UINT32_MAX - 1);
    int v = -1;
    if (a.kind == Access::Register && d->b && !a.variable->hasTdz && kind == VarKind::Var && isLeaf(d->b)) {
      named(d->b, functionName, a.variable->reg);
      continue;
    }
    if (kind == VarKind::Var && a.kind == Access::Dynamic) {
      const int r = temp();
      emit(Op::DynResolve, r, a.env, name(s));
      v = named(d->b, functionName, kAny);
      emit(Op::DynPut, v, r, name(s));
      continue;
    }
    v = d->b ? named(d->b, functionName, kAny) : load(Value(), kAny);
    write(a, s, v, kind != VarKind::Var);
  }
}

void Compiler::labelled(Node* n) {
  std::vector<String*> labels = std::move(pendingLabels_);
  labels.push_back(n->atom);
  Node* body = n->a;
  const bool isLoop = body->kind == NodeKind::For || body->kind == NodeKind::ForIn || body->kind == NodeKind::ForOf ||
                      body->kind == NodeKind::While || body->kind == NodeKind::DoWhile;
  if (isLoop || body->kind == NodeKind::Labelled) {
    pendingLabels_ = std::move(labels);
    statement(body);
    pendingLabels_.clear();
    return;
  }
  push(Control::Labelled).labels = std::move(labels);
  statement(body);
  Label breaks = std::move(controls_.back().breaks);
  controls_.pop_back();
  land(breaks);
}

void Compiler::condition(Node* n, Label& to, bool when) {
  Temps t(*this);
  if (n->kind == NodeKind::Unary && n->op == static_cast<uint8_t>(UnaryOp::Not)) return condition(n->a, to, !when);
  if (n->kind == NodeKind::Logical && n->op != static_cast<uint8_t>(LogicalOp::Coalesce)) {
    const bool isAnd = n->op == static_cast<uint8_t>(LogicalOp::And);
    if (isAnd != when) {
      condition(n->a, to, when);
      condition(n->b, to, when);
    } else {
      Label skip;
      condition(n->a, skip, !when);
      condition(n->b, to, when);
      land(skip);
    }
    return;
  }
  if (n->kind == NodeKind::Compare && !when) {
    const auto op = static_cast<CompareOp>(n->op);
    if (op >= CompareOp::Less && op <= CompareOp::GreaterEqual) {
      const int a = stable(n->a, n->b), b = expression(n->b);
      mark(n->pos);
      const Op ops[] = {Op::JumpNotLess, Op::JumpNotLessEqual, Op::JumpNotGreater, Op::JumpNotGreaterEqual};
      return jump(ops[static_cast<int>(op) - static_cast<int>(CompareOp::Less)], to, a, b);
    }
  }
  const int r = expression(n);
  jump(when ? Op::JumpTrue : Op::JumpFalse, to, r);
}

void Compiler::ifStatement(Node* n) {
  Label otherwise, end;
  condition(n->a, otherwise, false);
  noResult();
  statement(n->b);
  if (n->c || result_ >= 0) {
    jump(Op::Jump, end);
    land(otherwise);
    noResult();
    if (n->c) statement(n->c);
    land(end);
  } else {
    land(otherwise);
  }
}

// for, while and do
void Compiler::loop(Node* n) {
  if (n->scope) enterScope(n->scope);
  Label end;
  if (n->kind == NodeKind::For && n->a) {
    std::vector<String*> labels = std::move(pendingLabels_);
    pendingLabels_.clear();
    if (n->a->kind == NodeKind::Var) {
      declaration(n->a);
    } else {
      Temps t(*this);
      expression(n->a);
    }
    pendingLabels_ = std::move(labels);
  }
  noResult();
  push(Control::Loop);
  const bool copies = n->scope && n->scope->envReg != kFrameEnv;
  if (copies) emit(Op::CopyEnv, n->scope->envReg);
  Node* const test = n->kind == NodeKind::For ? n->b : n->a;
  // The test comes at the end as well, which saves a jump each time.
  if (test && n->kind != NodeKind::DoWhile) condition(test, end, false);
  const uint32_t start = here();
  statement(n->d);
  land(controls_.back().continues);
  if (copies) emit(Op::CopyEnv, n->scope->envReg);
  if (n->kind == NodeKind::For && n->c) {
    Temps t(*this);
    mark(n->c->pos);
    expression(n->c);
  }
  if (test) {
    mark(test->pos);
    condition(test, end, false);
  }
  loopTo(start);
  land(end);
  Label breaks = std::move(controls_.back().breaks);
  controls_.pop_back();
  land(breaks);
  if (n->scope) leaveScope(n->scope);
}

void Compiler::forIn(Node* n) {
  Scope* const s = n->scope;
  const bool isDeclaration = n->a->kind == NodeKind::Var;
  const Node* d = isDeclaration ? n->a->list[0] : nullptr;
  std::vector<String*> labels = std::move(pendingLabels_);
  pendingLabels_.clear();
  if (d && d->b) declaration(n->a);  // for (var a = 1 in ...)
  const int iterator = temp();
  {
    Temps t(*this);
    enterScope(s);
    const int object = expression(n->b);
    emit(Op::ForIn, iterator, object);
    leaveScope(s);
    s->slotCount = 0;
  }
  noResult();
  pendingLabels_ = std::move(labels);
  push(Control::Loop);
  const uint32_t start = here();
  const int value = temp();
  Label end;
  jump(Op::ForInNext, end, value, iterator);
  {
    Temps t(*this);
    enterScope(s);
    if (isDeclaration) {
      assignPattern(d->a, value, n->a->op == static_cast<uint8_t>(VarKind::Var) ? Mode::Var : Mode::Init);
    } else {
      assignPattern(n->a, value, Mode::Assign);
    }
    statement(n->d);
    leaveScope(s);
  }
  land(controls_.back().continues);
  loopTo(start);
  land(end);
  Label breaks = std::move(controls_.back().breaks);
  controls_.pop_back();
  land(breaks);
}

void Compiler::forOf(Node* n) {
  Scope* const s = n->scope;
  const bool isAsync = n->has(kAwait);
  const bool isDeclaration = n->a->kind == NodeKind::Var;
  std::vector<String*> labels = std::move(pendingLabels_);
  pendingLabels_.clear();
  const int iterator = temps(3);
  {
    Temps t(*this);
    enterScope(s);
    const int object = expression(n->b);
    mark(n->b->pos);
    emit(isAsync ? Op::GetAsyncIterator : Op::GetIterator, iterator, object);
    leaveScope(s);
    s->slotCount = 0;
  }
  noResult();
  pendingLabels_ = std::move(labels);
  push(Control::Loop).ownsIterator = true;
  const uint32_t start = here();
  const int value = temp();
  Label end;
  mark(n->pos);
  if (isAsync) {
    emit(Op::IteratorNext, value, iterator);
    await(value);
    jump(Op::IteratorUnwrap, end, value, value, iterator);
  } else {
    jump(Op::IteratorStep, end, value, iterator);
  }
  Control& c = push(isAsync ? Control::AsyncIterator : Control::Iterator);
  c.iterator = iterator;
  openRegion(c);
  {
    Temps t(*this);
    enterScope(s);
    if (isDeclaration) {
      assignPattern(n->a->list[0]->a, value, n->a->op == static_cast<uint8_t>(VarKind::Var) ? Mode::Var : Mode::Init);
    } else {
      assignPattern(n->a, value, Mode::Assign);
    }
    statement(n->d);
    leaveScope(s);
  }
  closeRegion(controls_.back());
  const std::vector<size_t> regions = std::move(controls_.back().regions);
  controls_.pop_back();
  land(controls_.back().continues);
  loopTo(start);
  if (!regions.empty()) {
    landRegions(regions);
    const int error = temp();
    emit(Op::Catch, error);
    if (isAsync) {
      closeAsyncIterator(iterator, true);
    } else {
      emit(Op::IteratorCloseQuiet, iterator);
    }
    emit(Op::Throw, error);
  }
  land(end);
  Label breaks = std::move(controls_.back().breaks);
  controls_.pop_back();
  land(breaks);
}

void Compiler::tryStatement(Node* n) {
  noResult();
  Label end;
  const bool hasFinally = n->d != nullptr;
  int type = -1, value = -1, savedResult = -1;
  if (hasFinally) {
    type = temp();
    value = temp();
    if (result_ >= 0) savedResult = temp();
    Control& f = push(Control::Finally);
    f.type = type;
    f.value = value;
    openRegion(f);
  }
  const auto catchPart = [&] {
    Temps t(*this);
    const int error = temp();
    emit(Op::Catch, error);
    noResult();
    enterScope(n->scope);
    if (n->b) assignPattern(n->b, error, Mode::Init);
    blockIn(n->c->scope, n->c->list, n->c->count);
    leaveScope(n->scope);
  };
  if (n->c) {
    // An exit from the block is not covered either: its cleaning up is not in it.
    Control& c = push(Control::Labelled);
    openRegion(c);
    statement(n->a);
    closeRegion(controls_.back());
    const std::vector<size_t> regions = std::move(controls_.back().regions);
    controls_.pop_back();
    if (!regions.empty()) {
      jump(Op::Jump, end);
      landRegions(regions);
      catchPart();
    }
    land(end);
  } else {
    statement(n->a);
  }
  if (!hasFinally) return;
  closeRegion(controls_.back());
  Control f = std::move(controls_.back());
  controls_.pop_back();
  // Fallen through to here: nothing special.
  emit(Op::Int, type, 0);
  jump(Op::Jump, f.entries);
  if (!f.regions.empty()) {
    landRegions(f.regions);
    emit(Op::Catch, value);
    emit(Op::Int, type, 1);
  }
  land(f.entries);
  if (result_ >= 0) {
    move(savedResult, result_);
    noResult();
  }
  statement(n->d);
  if (result_ >= 0) move(result_, savedResult);
  Label normal;
  jump(Op::JumpIfInt, normal, type, 0);
  for (size_t i = 0; i < f.exits.size(); ++i) {
    Label next, go;
    jump(Op::JumpIfInt, go, type, static_cast<int>(i) + 2);
    jump(Op::Jump, next);
    land(go);
    leaveTo(f.exits[i].kind == Control::Exit::Return ? 0 : f.exits[i].target, f.exits[i],
            f.exits[i].kind == Control::Exit::Return ? value : -1);
    land(next);
  }
  if (!f.regions.empty()) emit(Op::Throw, value);
  land(normal);
}

void Compiler::switchStatement(Node* n) {
  const int value = expressionTo(n->a, temp());
  noResult();
  push(Control::Switch);
  enterScope(n->scope);
  for (uint32_t i = 0; i < n->count; ++i) declareFunctions(n->list[i]->list, n->list[i]->count);
  std::vector<Label> starts(n->count);
  int defaultCase = -1;
  for (uint32_t i = 0; i < n->count; ++i) {
    const Node* c = n->list[i];
    if (!c->a) {
      defaultCase = static_cast<int>(i);
      continue;
    }
    Temps t(*this);
    const int test = expression(c->a), r = temp();
    emit(Op::StrictEqual, r, value, test);
    jump(Op::JumpTrue, starts[i], r);
  }
  jump(Op::Jump, defaultCase >= 0 ? starts[static_cast<size_t>(defaultCase)] : controls_.back().breaks);
  for (uint32_t i = 0; i < n->count; ++i) {
    land(starts[i]);
    statements(n->list[i]->list, n->list[i]->count);
  }
  leaveScope(n->scope);
  Label breaks = std::move(controls_.back().breaks);
  controls_.pop_back();
  land(breaks);
}

// ---- Expressions ----

int Compiler::stable(Node* n, const Node* later) {
  const int before = top_;
  const int r = expression(n);
  // A variable that something later on might change.
  if (r < before && later && !isLeaf(later)) {
    const int copy = temp();
    move(copy, r);
    return copy;
  }
  return r;
}

int Compiler::named(Node* n, String* s, int dst) {
  if (!isAnonymous(n)) return expression(n, dst);
  if (n->kind == NodeKind::Class) return classLiteral(n, dst, s);
  n->fn->name = s;
  return closure(n->fn, dst);
}

int Compiler::namedBy(Node* n, int nameReg, int dst) {
  if (!isAnonymous(n)) return expression(n, dst);
  if (n->kind == NodeKind::Class) return classLiteral(n, dst, nullptr, nameReg);
  dst = closure(n->fn, dst);
  emit(Op::SetFunctionName, dst, nameReg);
  return dst;
}

int Compiler::expression(Node* n, int dst) {
  if (!vm_.checkStack()) return 0;
  switch (n->kind) {
    case NodeKind::Number: return load(Value::number(n->number), dst);
    case NodeKind::String: return load(n->atom, dst);
    case NodeKind::BigInt: {
      const BigInt* b = BigInt::fromString(vm_, n->atom->chars());
      return b ? load(b, dst) : target(dst);
    }
    case NodeKind::Null: return load(Value::null(), dst);
    case NodeKind::True: return load(true, dst);
    case NodeKind::False: return load(false, dst);
    case NodeKind::RegExp:
      dst = target(dst);
      emit(Op::NewRegExp, dst, name(n->atom), name(n->atom2));
      return dst;
    case NodeKind::Template: return templateLiteral(n, dst);
    case NodeKind::TaggedTemplate: return taggedTemplate(n, dst);
    case NodeKind::Identifier: {
      const Access a = find(n->atom, n->pos);
      if (a.kind != Access::Register || a.check) mark(n->pos);
      return read(a, n->atom, dst);
    }
    case NodeKind::This: return readThis(n->pos, dst);
    case NodeKind::NewTarget: {
      String* s = n_.newTarget.string();
      const Access a = find(s, 0);
      if (a.kind == Access::Global) return load(Value(), dst);
      return read(a, s, dst);
    }
    case NodeKind::ImportMeta:
      dst = target(dst);
      emit(Op::ImportMeta, dst);
      return dst;
    case NodeKind::ImportCall: {
      dst = target(dst);
      Temps t(*this);
      const int specifier = expressionTo(n->a, temp()), options = temp();
      n->b ? expressionTo(n->b, options) : load(Value(), options);
      emit(Op::Import, dst, specifier, options);
      return dst;
    }
    case NodeKind::Array: return array(n, dst);
    case NodeKind::Object: return object(n, dst);
    case NodeKind::Function: return closure(n->fn, dst);
    case NodeKind::Class: return classLiteral(n, dst, nullptr);
    case NodeKind::Unary: {
      if (n->op == static_cast<uint8_t>(UnaryOp::Minus) && n->a->kind == NodeKind::Number) {
        return load(Value::number(-n->a->number), dst);
      }
      dst = target(dst);
      Temps t(*this);
      const int a = expression(n->a);
      mark(n->pos);
      switch (static_cast<UnaryOp>(n->op)) {
        case UnaryOp::Minus: emit(Op::Negate, dst, a); break;
        case UnaryOp::Plus: emit(Op::ToNumber, dst, a); break;
        case UnaryOp::Not: emit(Op::Not, dst, a); break;
        case UnaryOp::BitNot: emit(Op::BitNot, dst, a); break;
        case UnaryOp::Void: load(Value(), dst); break;
      }
      return dst;
    }
    case NodeKind::Typeof: {
      dst = target(dst);
      Temps t(*this);
      const int a = n->a->kind == NodeKind::Identifier ? read(find(n->a->atom, n->a->pos), n->a->atom, kAny, true) : expression(n->a);
      emit(Op::Typeof, dst, a);
      return dst;
    }
    case NodeKind::Delete: return deleteOf(n, dst);
    case NodeKind::Update: return update(n, dst);
    case NodeKind::Binary:
    case NodeKind::Compare: return binaryOperation(n, dst);
    case NodeKind::Logical: return logical(n, dst);
    case NodeKind::Conditional: {
      dst = target(dst);
      Label otherwise, end;
      condition(n->a, otherwise, false);
      {
        Temps t(*this);
        expressionTo(n->b, dst);
      }
      jump(Op::Jump, end);
      land(otherwise);
      Temps t(*this);
      expressionTo(n->c, dst);
      land(end);
      return dst;
    }
    case NodeKind::Assign: return assignment(n, dst);
    case NodeKind::Sequence:
      for (uint32_t i = 0; i + 1 < n->count; ++i) {
        Temps t(*this);
        expression(n->list[i]);
      }
      return expression(n->list[n->count - 1], dst);
    case NodeKind::Member: case NodeKind::Index: case NodeKind::PrivateMember: case NodeKind::SuperMember:
    case NodeKind::SuperIndex: return member(n, dst);
    case NodeKind::PrivateIn: {
      dst = target(dst);
      Temps t(*this);
      const int key = read(find(n->atom, UINT32_MAX - 1), n->atom, temp());
      const int o = expression(n->a);
      emit(Op::HasPrivate, dst, o, key);
      return dst;
    }
    case NodeKind::Call: return call(n, dst);
    case NodeKind::SuperCall: return superCall(n, dst);
    case NodeKind::New: return newObject(n, dst);
    case NodeKind::OptionalChain: {
      dst = target(dst);
      Label none, end;
      chains_.push_back(&none);
      {
        Temps t(*this);
        expressionTo(n->a, dst);
      }
      chains_.pop_back();
      jump(Op::Jump, end);
      land(none);
      load(Value(), dst);
      land(end);
      return dst;
    }
    case NodeKind::Yield: return yield(n, dst);
    case NodeKind::Await: {
      // Not in the register of a variable that something else may read.
      dst = target(dst);
      Temps t(*this);
      const int r = expressionTo(n->a, temp());
      mark(n->pos);
      await(r);
      move(dst, r);
      return dst;
    }
    default: break;
  }
  return load(Value(), dst);
}

int Compiler::binaryOperation(Node* n, int dst) {
  // Long sums are nested to the left as deep as they are long.
  dst = target(dst);
  Temps t(*this);
  const int a = stable(n->a, n->b), b = expression(n->b);
  mark(n->pos);
  if (n->kind == NodeKind::Compare) {
    constexpr Op ops[] = {Op::Equal, Op::NotEqual, Op::StrictEqual, Op::StrictNotEqual, Op::Less,
                          Op::LessEqual, Op::Greater, Op::GreaterEqual, Op::In, Op::InstanceOf};
    emit(ops[n->op], dst, a, b);
  } else {
    emit(static_cast<Op>(static_cast<int>(Op::Add) + n->op), dst, a, b);
  }
  return dst;
}

int Compiler::logical(Node* n, int dst) {
  dst = target(dst);
  // The register of a variable must not have a value that is only halfway.
  const int r = temp();
  Label end;
  expressionTo(n->a, r);
  const auto op = static_cast<LogicalOp>(n->op);
  jump(op == LogicalOp::And ? Op::JumpFalse : op == LogicalOp::Or ? Op::JumpTrue : Op::JumpNotNullish, end, r);
  {
    Temps t(*this);
    expressionTo(n->b, r);
  }
  land(end);
  move(dst, r);
  return dst;
}

int Compiler::propertyKey(Node* p, int dst) {
  if (!p->has(kComputed)) return load(vm_.key(p->a->atom).toValue(vm_), dst);
  dst = target(dst);
  Temps t(*this);
  const int r = expression(p->a);
  emit(Op::ToPropertyKey, dst, r);
  return dst;
}

int Compiler::array(Node* n, int dst) {
  dst = target(dst);
  Temps t(*this);
  const int a = temp();
  arrayFrom(n->list, n->count, a);
  move(dst, a);
  return dst;
}

void Compiler::arrayFrom(Node* const* list, uint32_t count, int dst) {
  emit(Op::NewArray, dst, count);
  for (uint32_t i = 0; i < count && !vm_.hasException(); ++i) {
    Temps t(*this);
    Node* e = list[i];
    if (e->kind == NodeKind::Hole) {
      emit(Op::ArrayHole, dst);
    } else if (e->kind == NodeKind::Spread) {
      const int r = expression(e->a);
      mark(e->pos);
      emit(Op::ArraySpread, dst, r);
    } else {
      emit(Op::ArrayPush, dst, expression(e));
    }
  }
}

int Compiler::object(Node* n, int dst) {
  dst = target(dst);
  Temps outer(*this);
  const int o = temp();
  emit(Op::NewObject, o);
  for (uint32_t i = 0; i < n->count && !vm_.hasException(); ++i) {
    Temps t(*this);
    Node* p = n->list[i];
    if (p->kind == NodeKind::Spread) {
      emit(Op::InitSpread, o, expression(p->a));
      continue;
    }
    if (p->has(kMethod)) {
      const int key = propertyKey(p, temp()), f = closure(p->b->fn, temp());
      if (p->has(kComputed)) emit(Op::SetFunctionName, f, key);
      emit(Op::SetHome, f, o);
      emit(Op::InitMethod, o, key, f, (p->has(kGetter) ? 1 : p->has(kSetter) ? 2 : 0) | 4);
      continue;
    }
    if (!p->has(kComputed)) {
      if (p->a->atom == n_.__proto__.string() && !p->has(kShorthand)) {
        emit(Op::InitProto, o, expression(p->b));
        continue;
      }
      const int v = named(p->b, p->a->atom, kAny);
      const PropertyKey key = vm_.key(p->a->atom);
      if (key.isIndex()) {
        emit(Op::InitIndex, o, load(key.toValue(vm_), kAny), v);
      } else {
        emit(Op::InitProperty, o, name(p->a->atom), v, cache());
      }
      continue;
    }
    const int key = propertyKey(p, temp());
    emit(Op::InitIndex, o, key, namedBy(p->b, key, kAny));
  }
  move(dst, o);
  return dst;
}

int Compiler::templateLiteral(Node* n, int dst) {
  dst = target(dst);
  Temps outer(*this);
  const int r = temp();
  load(n->list[0]->atom, r);
  for (uint32_t i = 1; i < n->count; ++i) {
    Temps t(*this);
    if (i % 2 == 0 && n->list[i]->atom->empty()) continue;
    const int part = i % 2 ? temp() : load(n->list[i]->atom, kAny);
    if (i % 2) emit(Op::ToString, part, expression(n->list[i]));
    emit(Op::Add, r, r, part);
  }
  move(dst, r);
  return dst;
}

int Compiler::taggedTemplate(Node* n, int dst) {
  dst = target(dst);
  Temps outer(*this);
  Node* q = n->b;
  const auto count = static_cast<int>(q->count / 2);
  const int base = temps(3 + count);
  Node* callee = n->a;
  if (callee->kind == NodeKind::Member || callee->kind == NodeKind::Index || callee->kind == NodeKind::PrivateMember ||
      callee->kind == NodeKind::SuperMember || callee->kind == NodeKind::SuperIndex) {
    member(callee, base, base + 1);
  } else {
    expressionTo(callee, base);
    load(Value(), base + 1);
  }
  // Both versions of the text, as cooked, raw, cooked, raw...
  Array* parts = vm_.array();
  for (uint32_t i = 0; i < q->count; i += 2) {
    parts->push(q->list[i]->atom ? Value(q->list[i]->atom) : Value());
    parts->push(q->list[i]->atom2);
  }
  emit(Op::Template, base + 2, out_.constants.size());
  out_.constants.push(parts);
  for (int i = 0; i < count; ++i) {
    Temps t(*this);
    expressionTo(q->list[i * 2 + 1], base + 3 + i);
  }
  mark(n->pos);
  emit(Op::Call, dst, base, count + 1);
  return dst;
}

int Compiler::member(Node* n, int dst, int thisReg) {
  dst = target(dst);
  Temps t(*this);
  const bool isSuper = n->kind == NodeKind::SuperMember || n->kind == NodeKind::SuperIndex;
  if (isSuper) {
    const int self = readThis(n->pos, thisReg >= 0 ? thisReg : temp());
    const int home = temp();
    int key = -1;
    if (n->kind == NodeKind::SuperIndex) {
      key = expression(n->b, temp());
    } else {
      key = load(vm_.key(n->atom).toValue(vm_), kAny);
    }
    readHidden("%home", home);
    mark(n->pos);
    emit(Op::SuperBase, home, home);
    emit(Op::GetSuper, dst, home, key, self);
    return dst;
  }
  int object = -1;
  if (thisReg >= 0) {
    object = expressionTo(n->a, thisReg);
  } else {
    object = n->kind == NodeKind::Index ? stable(n->a, n->b) : expression(n->a);
  }
  if (n->has(kOptional)) jump(Op::JumpNullish, *chains_.back(), object);
  if (n->kind == NodeKind::Member) {
    mark(n->pos);
    const PropertyKey key = vm_.key(n->atom);
    if (key.isIndex()) {
      emit(Op::GetIndex, dst, object, load(key.toValue(vm_), kAny));
    } else {
      emit(Op::GetProperty, dst, object, name(n->atom), cache());
    }
  } else if (n->kind == NodeKind::PrivateMember) {
    const int key = read(find(n->atom, UINT32_MAX - 1), n->atom, temp());
    mark(n->pos);
    emit(Op::GetPrivate, dst, object, key);
  } else {
    const int key = expression(n->b);
    mark(n->pos);
    emit(Op::GetIndex, dst, object, key);
  }
  return dst;
}

int Compiler::deleteOf(Node* n, int dst) {
  dst = target(dst);
  Temps t(*this);
  Node* a = n->a;
  Label none, end;
  const bool isChain = a->kind == NodeKind::OptionalChain;
  if (isChain) {
    chains_.push_back(&none);
    a = a->a;
  }
  switch (a->kind) {
    case NodeKind::Member:
    case NodeKind::Index: {
      const int object = a->kind == NodeKind::Index ? stable(a->a, a->b) : expression(a->a);
      if (a->has(kOptional)) jump(Op::JumpNullish, *chains_.back(), object);
      const int key = a->kind == NodeKind::Member ? load(vm_.key(a->atom).toValue(vm_), kAny) : expression(a->b);
      mark(n->pos);
      emit(Op::DeleteIndex, dst, object, key);
      break;
    }
    case NodeKind::SuperMember:
    case NodeKind::SuperIndex:
      readThis(n->pos, temp());
      if (a->kind == NodeKind::SuperIndex) expression(a->b);
      emit(Op::DeleteSuper, dst);
      break;
    case NodeKind::Identifier: {
      const Access where = find(a->atom, a->pos);
      if (where.kind == Access::Global) {
        emit(Op::DeleteGlobal, dst, name(a->atom));
      } else if (where.kind == Access::Dynamic) {
        emit(Op::DynDelete, dst, where.env, name(a->atom));
      } else {
        load(false, dst);
      }
      break;
    }
    default:
      expression(a);
      load(true, dst);
  }
  if (isChain) {
    chains_.pop_back();
    jump(Op::Jump, end);
    land(none);
    load(true, dst);
    land(end);
  }
  return dst;
}

void Compiler::arguments(Node* n, int first) {
  for (uint32_t i = 0; i < n->count && !vm_.hasException(); ++i) {
    Temps t(*this);
    expressionTo(n->list[i], first + static_cast<int>(i));
  }
}

int Compiler::call(Node* n, int dst) {
  dst = target(dst);
  Temps outer(*this);
  const bool isSpread = hasSpread(n);
  const auto count = static_cast<int>(n->count);
  const int base = temps(isSpread ? 3 : 2 + count);
  Node* callee = n->a;
  // (a?.b)() calls with a as this, as a?.b() does.
  Label none, end;
  const bool isChain = callee->kind == NodeKind::OptionalChain && callee->has(kParenthesised);
  if (isChain) {
    chains_.push_back(&none);
    callee = callee->a;
  }
  switch (callee->kind) {
    case NodeKind::Member: case NodeKind::Index: case NodeKind::PrivateMember: case NodeKind::SuperMember:
    case NodeKind::SuperIndex: {
      Temps t(*this);
      member(callee, base, base + 1);
      break;
    }
    case NodeKind::Identifier: {
      const Access a = find(callee->atom, callee->pos);
      if (a.kind == Access::Dynamic) {
        mark(callee->pos);
        emit(Op::DynGetThis, base, a.env, name(callee->atom));
        break;
      }
      expressionTo(callee, base);
      load(Value(), base + 1);
      break;
    }
    default: {
      Temps t(*this);
      expressionTo(callee, base);
      load(Value(), base + 1);
    }
  }
  if (isChain) {
    chains_.pop_back();
    jump(Op::Jump, end);
    land(none);
    load(Value(), base);
    load(Value(), base + 1);
    land(end);
  }
  if (n->has(kOptional)) jump(Op::JumpNullish, *chains_.back(), base);
  if (isSpread) {
    arrayFrom(n->list, n->count, base + 2);
  } else {
    arguments(n, base + 2);
  }
  mark(n->pos);
  if (n->has(kDirectEval)) {
    if (isSpread) {
      emit(Op::DirectEvalSpread, dst, base, 0, currentEnv());
    } else {
      emit(Op::DirectEval, dst, base, count, currentEnv());
    }
  } else if (isSpread) {
    emit(Op::CallSpread, dst, base);
  } else {
    emit(Op::Call, dst, base, count);
  }
  return dst;
}

int Compiler::newObject(Node* n, int dst) {
  dst = target(dst);
  Temps outer(*this);
  const bool isSpread = hasSpread(n);
  const auto count = static_cast<int>(n->count);
  const int base = temps(isSpread ? 3 : 2 + count);
  {
    Temps t(*this);
    expressionTo(n->a, base);
  }
  move(base + 1, base);
  if (isSpread) {
    arrayFrom(n->list, n->count, base + 2);
    mark(n->pos);
    emit(Op::NewSpread, dst, base);
  } else {
    arguments(n, base + 2);
    mark(n->pos);
    emit(Op::New, dst, base, count);
  }
  return dst;
}

int Compiler::superCall(Node* n, int dst) {
  dst = target(dst);
  Temps outer(*this);
  const bool isSpread = hasSpread(n);
  const auto count = static_cast<int>(n->count);
  const int f = readHidden("%func", temp());
  const int base = temps(isSpread ? 3 : 2 + count);
  emit(Op::SuperConstructor, base, f);
  String* newTarget = n_.newTarget.string();
  read(find(newTarget, 0), newTarget, base + 1);
  const int result = temp();
  if (isSpread) {
    arrayFrom(n->list, n->count, base + 2);
    mark(n->pos);
    emit(Op::NewSpread, result, base);
  } else {
    arguments(n, base + 2);
    mark(n->pos);
    emit(Op::New, result, base, count);
  }
  String* self = n_.this_.string();
  Access a = find(self, 0);
  a.check = false;
  const int before = temp();
  if (a.kind == Access::Dynamic) {
    // The value may be missing, which only this operation accepts.
    emit(Op::DynGetFrom, before, a.env, name(self));
    emit(Op::BindThis, before, result);
    emit(Op::DynInit, before, a.env, name(self));
  } else {
    read(a, self, before);
    emit(Op::BindThis, before, result);
    write(a, self, before, true);
  }
  emit(Op::InitFields, f, result);
  move(dst, result);
  return dst;
}

// ---- Yield ----

void Compiler::afterYield(int value, int mode, bool isAwaited) {
  Label go;
  // Exceptions have been thrown already.
  jump(Op::JumpIfInt, go, mode, static_cast<int>(ResumeMode::Next));
  if (isAwaited) await(value);
  returnValue(value);
  land(go);
}

int Compiler::yield(Node* n, int dst) {
  if (n->has(kDelegate)) return yieldDelegate(n, dst);
  dst = target(dst);
  Temps t(*this);
  const int value = temp(), mode = temp();
  if (n->a) {
    expressionTo(n->a, value);
  } else {
    load(Value(), value);
  }
  mark(n->pos);
  if (fn_->isAsync) await(value);
  emit(Op::Yield, value, mode, 0);
  afterYield(value, mode, fn_->isAsync);
  move(dst, value);
  return dst;
}

int Compiler::yieldDelegate(Node* n, int dst) {
  dst = target(dst);
  Temps t(*this);
  const int iterator = temps(3), value = temp(), mode = temp(), result = temp();
  expressionTo(n->a, value);
  mark(n->pos);
  emit(fn_->isAsync ? Op::GetAsyncIterator : Op::GetIterator, iterator, value);
  load(Value(), value);
  load(Value(static_cast<int32_t>(ResumeMode::Next)), mode);
  const uint32_t start = here();
  Label more, end, isReturn;
  emit(Op::Delegate, result, iterator, value, mode);
  // Asked to return, and the iterator does not care.
  Label called;
  Label none;
  jump(Op::JumpEmpty, none, result);
  if (fn_->isAsync) await(result);
  emit(Op::CheckObject, result);
  jump(Op::Jump, called);
  land(none);
  if (fn_->isAsync) await(value);
  returnValue(value);
  land(called);
  jump(Op::IteratorDone, more, value, result);
  jump(Op::JumpIfInt, isReturn, mode, static_cast<int>(ResumeMode::Return));
  jump(Op::Jump, end);
  land(isReturn);
  returnValue(value);
  land(more);
  // Passes the result on as it is; async generators unwrap it.
  move(value, result);
  emit(Op::Yield, value, mode, 1);
  if (fn_->isAsync) {
    // What a return brings is awaited; if that fails it becomes a throw.
    Label isReturn2;
    jump(Op::JumpIfInt, isReturn2, mode, static_cast<int>(ResumeMode::Return));
    loopTo(start);
    land(isReturn2);
    const uint32_t from = here();
    await(value);
    const uint32_t to = here();
    loopTo(start);
    out_.handlers.push_back({from, to, here()});
    emit(Op::Catch, value);
    load(Value(static_cast<int32_t>(ResumeMode::Throw)), mode);
  }
  loopTo(start);
  land(end);
  move(dst, value);
  return dst;
}

// ---- Assigning ----

Compiler::Target Compiler::prepare(Node* n, const Node* later) {
  Target t;
  t.node = n;
  switch (n->kind) {
    case NodeKind::Identifier:
      t.kind = Target::Variable;
      t.name = n->atom;
      t.access = find(n->atom, n->pos);
      if (t.access.kind == Access::Dynamic) {
        t.reference = temp();
        emit(Op::DynResolve, t.reference, t.access.env, name(n->atom));
      } else if (t.access.kind == Access::Global && isStrict_ && later && !isLeaf(later)) {
        t.reference = temp();
        emit(Op::HasGlobal, t.reference, name(n->atom));
      }
      break;
    case NodeKind::Member:
      t.object = stable(n->a, later);
      t.name = n->atom;
      t.kind = Target::Property;
      if (vm_.key(n->atom).isIndex()) {
        t.kind = Target::Index;
        t.key = load(vm_.key(n->atom).toValue(vm_), kAny);
      }
      break;
    case NodeKind::Index:
      t.kind = Target::Index;
      t.object = stable(n->a, later && isLeaf(later) ? n->b : later);
      t.key = stable(n->b, later);
      break;
    case NodeKind::PrivateMember:
      t.kind = Target::Private;
      t.object = stable(n->a, later);
      t.key = read(find(n->atom, UINT32_MAX - 1), n->atom, temp());
      break;
    case NodeKind::SuperMember:
    case NodeKind::SuperIndex:
      t.kind = Target::Super;
      t.self = readThis(n->pos, temp());
      t.object = temp();
      t.key = n->kind == NodeKind::SuperIndex ? expressionTo(n->b, temp()) : load(vm_.key(n->atom).toValue(vm_), temp());
      readHidden("%home", t.object);
      emit(Op::SuperBase, t.object, t.object);
      break;
    case NodeKind::ArrayPattern:
    case NodeKind::ObjectPattern: t.kind = Target::Pattern; break;
    case NodeKind::Call:
      // Allowed in sloppy code, as long as it does not run.
      expression(n);
      mark(n->pos);
      emit(Op::ThrowReference, 0, constant(vm_.string(Chars("the result of a call cannot be assigned to"))));
      break;
    default: break;
  }
  return t;
}

// Something that is read and then written looks at its key only one time.
void Compiler::keyOnce(Target& t) {
  if (t.kind != Target::Index && t.kind != Target::Super) return;
  const Node* key = t.node->b;
  if (!key || key->kind == NodeKind::Number || key->kind == NodeKind::String) return;
  const int r = temp();
  emit(Op::ToKeyOf, r, t.object, t.key);
  t.key = r;
}

int Compiler::load(const Target& t, int dst) {
  dst = target(dst);
  mark(t.node->pos);
  switch (t.kind) {
    case Target::Variable:
      if (t.access.kind == Access::Dynamic) {
        emit(Op::DynGetFrom, dst, t.reference, name(t.name));
        // From a reference, not from an environment.
        out_.code.back() |= 1u << 31;
        return dst;
      }
      return read(t.access, t.name, dst);
    case Target::Property: emit(Op::GetProperty, dst, t.object, name(t.name), cache()); break;
    case Target::Index: emit(Op::GetIndex, dst, t.object, t.key); break;
    case Target::Private: emit(Op::GetPrivate, dst, t.object, t.key); break;
    case Target::Super: emit(Op::GetSuper, dst, t.object, t.key, t.self); break;
    default: break;
  }
  return dst;
}

void Compiler::store(const Target& t, int value) {
  mark(t.node->pos);
  switch (t.kind) {
    case Target::Variable:
      if (t.access.kind == Access::Dynamic) {
        emit(Op::DynPut, value, t.reference, name(t.name));
      } else if (t.reference >= 0) {
        emit(Op::CheckedPutGlobal, value, name(t.name), t.reference);
      } else {
        write(t.access, t.name, value, false);
      }
      break;
    case Target::Property: emit(Op::PutProperty, t.object, name(t.name), value, cache()); break;
    case Target::Index: emit(Op::PutIndex, t.object, t.key, value); break;
    case Target::Private: emit(Op::PutPrivate, t.object, t.key, value); break;
    case Target::Super: emit(Op::PutSuper, t.object, t.key, value, t.self); break;
    case Target::Pattern: assignPattern(t.node, value, Mode::Assign); break;
    case Target::None: break;
  }
}

int Compiler::assignment(Node* n, int dst) {
  Node* left = n->a;
  const bool isName = left->kind == NodeKind::Identifier;
  if (n->op == kPlainAssign) {
    // Into the variable, if nothing can see it halfway.
    if (isName) {
      const Access a = find(left->atom, left->pos);
      if (a.kind == Access::Register && !a.check && a.variable->kind != VarKind::Const && a.variable->kind != VarKind::FunctionName &&
          a.variable->kind != VarKind::Class) {
        const int r = a.variable->reg;
        const bool isDirect = n->b->kind == NodeKind::Binary || n->b->kind == NodeKind::Number || n->b->kind == NodeKind::Call ||
                              n->b->kind == NodeKind::Member || n->b->kind == NodeKind::Index;
        if (isDirect) {
          expressionTo(n->b, r);
        } else {
          Temps t(*this);
          move(r, named(n->b, left->atom, kAny));
        }
        if (dst == kAny) return r;
        move(dst, r);
        return dst;
      }
    }
    // The value is also the result, so it must not be in a temporary register
    // that is freed.
    const int result = dst == kAny ? temp() : dst;
    Temps t(*this);
    const Target where = prepare(left, n->b);
    int v = isName && isAnonymous(n->b) && !left->has(kParenthesised) ? named(n->b, left->atom, temp()) : expression(n->b);
    store(where, v);
    move(result, v);
    return result;
  }
  const int result = dst == kAny ? temp() : dst;
  Temps t(*this);
  Target where = prepare(left, n->b);
  keyOnce(where);
  if (n->op >= kLogicalAssign) {
    Label end;
    const int r = temp();
    move(r, load(where, r));
    const auto op = static_cast<LogicalOp>(n->op - kLogicalAssign);
    jump(op == LogicalOp::And ? Op::JumpFalse : op == LogicalOp::Or ? Op::JumpTrue : Op::JumpNotNullish, end, r);
    {
      Temps inner(*this);
      const int v = isName && !left->has(kParenthesised) ? named(n->b, left->atom, kAny) : expression(n->b);
      move(r, v);
    }
    store(where, r);
    land(end);
    move(result, r);
    return result;
  }
  const int old = load(where, temp());
  const int b = expression(n->b), r = temp();
  mark(n->pos);
  emit(static_cast<Op>(static_cast<int>(Op::Add) + n->op - kBinaryAssign), r, old, b);
  store(where, r);
  move(result, r);
  return result;
}

int Compiler::update(Node* n, int dst) {
  const Op op = n->op == 0 ? Op::Increment : Op::Decrement;
  if (n->a->kind == NodeKind::Identifier) {
    const Access a = find(n->a->atom, n->a->pos);
    if (a.kind == Access::Register && !a.check && a.variable->kind != VarKind::Const && a.variable->kind != VarKind::FunctionName &&
        a.variable->kind != VarKind::Class) {
      const int r = a.variable->reg;
      mark(n->pos);
      if (n->has(kPrefix)) {
        emit(op, r, r);
        if (dst == kAny) return r;
        move(dst, r);
        return dst;
      }
      dst = target(dst);
      Temps t(*this);
      const int old = dst == r ? temp() : dst;
      emit(Op::ToNumeric, old, r);
      emit(op, r, old);
      move(dst, old);
      return dst;
    }
  }
  const int result = target(dst);
  Temps t(*this);
  Target where = prepare(n->a);
  keyOnce(where);
  const int old = temp(), next = temp();
  emit(Op::ToNumeric, old, load(where, old));
  mark(n->pos);
  emit(op, next, old);
  store(where, next);
  move(result, n->has(kPrefix) ? next : old);
  return result;
}

void Compiler::assignPattern(Node* n, int value, Mode mode) {
  if (!vm_.checkStack()) return;
  switch (n->kind) {
    case NodeKind::Identifier:
      if (mode == Mode::Init) return initialise(n->atom, value);
      return write(find(n->atom, n->pos), n->atom, value, false);
    case NodeKind::ArrayPattern: return arrayPattern(n, value, mode);
    case NodeKind::ObjectPattern: return objectPattern(n, value, mode);
    default: {
      Temps t(*this);
      store(prepare(n), value);
    }
  }
}

// A target that may have a default. `value` is a register that can be changed
// only if it is a temporary one, so it is copied.
void Compiler::assignElement(Node* n, int value, Mode mode) {
  if (n->kind != NodeKind::Assign) return assignPattern(n, value, mode);
  Temps t(*this);
  const int r = temp();
  move(r, value);
  Label has;
  jump(Op::JumpNotUndefined, has, r);
  {
    Temps inner(*this);
    if (n->a->kind == NodeKind::Identifier && !n->a->has(kParenthesised)) {
      named(n->b, n->a->atom, r);
    } else {
      expressionTo(n->b, r);
    }
  }
  land(has);
  assignPattern(n->a, r, mode);
}

void Compiler::arrayPattern(Node* n, int value, Mode mode) {
  Temps outer(*this);
  const int iterator = temps(3);
  mark(n->pos);
  emit(Op::GetIterator, iterator, value);
  Control& c = push(Control::Iterator);
  c.iterator = iterator;
  openRegion(c);
  for (uint32_t i = 0; i < n->count && !vm_.hasException(); ++i) {
    Temps t(*this);
    Node* e = n->list[i];
    const int v = temp();
    if (e->kind == NodeKind::Hole) {
      emit(Op::IteratorValue, v, iterator);
      continue;
    }
    const bool isRest = e->kind == NodeKind::Spread;
    Node* element = isRest ? e->a : e;
    Node* where = element->kind == NodeKind::Assign ? element->a : element;
    const Op next = isRest ? Op::IteratorRest : Op::IteratorValue;
    const bool isPlain = mode != Mode::Assign || where->kind == NodeKind::ArrayPattern || where->kind == NodeKind::ObjectPattern;
    if (isPlain && !(mode == Mode::Var && where->kind == NodeKind::Identifier)) {
      emit(next, v, iterator);
      assignElement(element, v, mode);
      continue;
    }
    // Where it goes is looked at first.
    const Target t2 = prepare(where, element->kind == NodeKind::Assign ? element->b : nullptr);
    emit(next, v, iterator);
    if (element->kind == NodeKind::Assign) {
      Label has;
      jump(Op::JumpNotUndefined, has, v);
      {
        Temps inner(*this);
        const int d = where->kind == NodeKind::Identifier && !where->has(kParenthesised) ? named(element->b, where->atom, kAny) : expression(element->b);
        move(v, d);
      }
      land(has);
    }
    store(t2, v);
  }
  closeRegion(controls_.back());
  const std::vector<size_t> regions = std::move(controls_.back().regions);
  controls_.pop_back();
  emit(Op::IteratorClose, iterator);
  if (regions.empty()) return;
  Label end;
  jump(Op::Jump, end);
  landRegions(regions);
  const int error = temp();
  emit(Op::Catch, error);
  emit(Op::IteratorCloseQuiet, iterator);
  emit(Op::Throw, error);
  land(end);
}

void Compiler::objectPattern(Node* n, int value, Mode mode) {
  Temps outer(*this);
  mark(n->pos);
  emit(Op::CheckCoercible, value);
  const bool hasRest = n->count > 0 && n->list[n->count - 1]->kind == NodeKind::Spread;
  // The names that are taken, one after another, for the rest.
  const int keys = hasRest && n->count > 1 ? temps(static_cast<int>(n->count) - 1) : top_;
  for (uint32_t i = 0; i < n->count && !vm_.hasException(); ++i) {
    Temps t(*this);
    Node* p = n->list[i];
    if (p->kind == NodeKind::Spread) {
      Target t2;
      if (mode == Mode::Assign) t2 = prepare(p->a);
      const int r = temp();
      emit(Op::ObjectRest, r, value, i, keys);
      if (mode == Mode::Assign) {
        store(t2, r);
      } else {
        assignPattern(p->a, r, mode);
      }
      continue;
    }
    Node* element = p->b;
    Node* where = element->kind == NodeKind::Assign ? element->a : element;
    int key = -1;
    const bool isSimple = !p->has(kComputed) && !vm_.key(p->a->atom).isIndex();
    if (hasRest || !isSimple) key = propertyKey(p, hasRest ? keys + static_cast<int>(i) : temp());
    const int v = temp();
    Target t2;
    const bool isPlain = (mode != Mode::Assign && mode != Mode::Var) || where->kind == NodeKind::ArrayPattern || where->kind == NodeKind::ObjectPattern;
    if (!isPlain) t2 = prepare(where, element->kind == NodeKind::Assign ? element->b : nullptr);
    mark(p->pos);
    if (isSimple) {
      emit(Op::GetProperty, v, value, name(p->a->atom), cache());
    } else {
      emit(Op::GetIndex, v, value, key);
    }
    if (isPlain) {
      assignElement(element, v, mode);
      continue;
    }
    if (element->kind == NodeKind::Assign) {
      Label has;
      jump(Op::JumpNotUndefined, has, v);
      {
        Temps inner(*this);
        const int d = where->kind == NodeKind::Identifier && !where->has(kParenthesised) ? named(element->b, where->atom, kAny) : expression(element->b);
        move(v, d);
      }
      land(has);
    }
    store(t2, v);
  }
}

// ---- Classes ----

int Compiler::classLiteral(Node* n, int dst, String* givenName, int nameReg) {
  dst = target(dst);
  Temps outer(*this);
  Scope* s = n->scope;
  enterScope(s);
  for (const Variable& v : s->vars) {
    if (v.kind < VarKind::Private || v.kind > VarKind::PrivateAccessor) continue;
    Temps t(*this);
    const int r = temp();
    emit(Op::NewPrivateName, r, name(v.name));
    initialise(v.name, r);
  }
  int parent = -1;
  if (n->a) {
    parent = temp();
    Temps t(*this);
    enterScope(n->a->scope);
    expressionTo(n->a->a, parent);
    leaveScope(n->a->scope);
  }
  FunctionNode* fn = n->fn;
  if (!fn) {
    // As if it was written: constructor(...args) { super(...args); }
    fn = s_.program.function();
    fn->kind = n->a ? FunctionKind::DerivedConstructor : FunctionKind::Constructor;
    fn->isStrict = true;
    fn->scope = s_.program.scope(ScopeKind::Function, s, fn);
    fn->body = s_.program.node(NodeKind::Block, n->pos);
    if (n->a) {
      // One without a list stands for the call with all arguments.
      Node* all = s_.program.node(NodeKind::Field, n->pos);
      fn->body->kind = NodeKind::Field;
      fn->body->a = all;
    }
  }
  fn->pos = n->pos;
  fn->end = n->end;
  fn->name = n->atom ? n->atom : givenName;
  CodeBlock* const code = child(fn);
  code->name = fn->name;
  const int c = temps(2), prototype = c + 1;
  mark(n->pos);
  emit(Op::Class, c, parent, out_.functions.size() - 1, currentEnv());
  if (nameReg >= 0 && !n->atom) emit(Op::SetFunctionName, c, nameReg);
  for (uint32_t i = 0; i < n->count && !vm_.hasException(); ++i) {
    Temps t(*this);
    Node* e = n->list[i];
    const int home = e->has(kStatic) ? c : prototype;
    if (e->kind == NodeKind::Field) {
      const int key = propertyKey(e, temp());
      initialise(e->atom2, key);
      continue;
    }
    if (e->has(kPrivate)) {
      const int f = closure(e->b->fn, temp());
      emit(Op::SetHome, f, home);
      if (e->atom2) {
        initialise(e->atom2, f);
      } else {
        const int key = read(find(e->atom, UINT32_MAX - 1), e->atom, temp());
        emit(Op::DefinePrivateMethod, c, key, f, e->has(kGetter) ? 16 : e->has(kSetter) ? 32 : 0);
      }
      continue;
    }
    const int key = propertyKey(e, temp()), f = closure(e->b->fn, temp());
    if (e->has(kComputed)) emit(Op::SetFunctionName, f, key);
    emit(Op::SetHome, f, home);
    emit(Op::InitMethod, home, key, f, e->has(kGetter) ? 1 : e->has(kSetter) ? 2 : 0);
  }
  if (n->c) {
    Temps t(*this);
    const int f = closure(n->c->fn, temp());
    emit(Op::SetHome, f, prototype);
    emit(Op::SetFields, c, f);
  }
  if (n->atom) initialise(n->atom, c);
  if (n->d) {
    Temps t(*this);
    const int base = temps(2);
    closure(n->d->fn, base);
    emit(Op::SetHome, base, c);
    move(base + 1, c);
    emit(Op::Call, base, base, 0);
  }
  leaveScope(s);
  move(dst, c);
  return dst;
}

}  // namespace

// The constructor of a derived class that has none.
static void compileDefaultConstructor(CodeBlock& out) {
  const auto emit = [&](Op op, uint32_t a, std::initializer_list<uint32_t> words = {}) {
    out.code.push_back(static_cast<uint32_t>(op) | a << 8);
    out.code.insert(out.code.end(), words);
  };
  out.registers = 2;
  out.needsArguments = true;
  emit(Op::LoadCallee, 0);
  emit(Op::ForwardConstruct, 1, {0});
  emit(Op::InitFields, 0, {1});
  emit(Op::Return, 1);
}

CodeBlock* compile(VM& vm, Program& program, Source* source, Module* module, CodeBlock** setup, ScopeInfo** info) {
  Shared shared{vm, program, source, module, {}};
  const auto make = [&] {
    auto* code = vm.heap().make<CodeBlock>();
    code->source = source;
    code->module = module;
    code->kind = FunctionKind::Program;
    code->end = program.main->end;
    code->isStrict = program.main->isStrict;
    return code;
  };
  // Everything hangs on the first one, which is kept alive by the stack.
  CodeBlock* main = make();
  main->isAsync = program.main->isAsync;
  if (setup) {
    *setup = make();
    main->functions.push_back(*setup);
  }
  Compiler(shared, program.main, main).program(setup ? *setup : nullptr, info);
  for (size_t i = 0; i < shared.queue.size() && !vm.hasException(); ++i) {
    const auto [fn, code] = shared.queue[i];
    if (fn->body->kind == NodeKind::Field && fn->kind == FunctionKind::DerivedConstructor) {
      compileDefaultConstructor(*code);
    } else {
      Compiler(shared, fn, code).function();
    }
  }
  return vm.hasException() ? nullptr : main;
}

// ---- What the interpreter asks for ----

std::pair<uint32_t, uint32_t> Source::lineAndColumn(uint32_t pos) {
  if (lines_.empty()) {
    lines_.push_back(0);
    for (uint32_t i = 0; i < text.size(); ++i) {
      if (text[i] == '\n' || text[i] == 0x2028 || text[i] == 0x2029 || (text[i] == '\r' && !(i + 1 < text.size() && text[i + 1] == '\n'))) {
        lines_.push_back(i + 1);
      }
    }
  }
  const auto it = std::upper_bound(lines_.begin(), lines_.end(), pos);
  return {static_cast<uint32_t>(it - lines_.begin()), pos - *std::prev(it) + 1};
}

uint32_t CodeBlock::positionAt(uint32_t pc) const {
  auto it = std::upper_bound(positions.begin(), positions.end(), pc, [](uint32_t p, const auto& e) { return p < e.first; });
  return it == positions.begin() ? start : std::prev(it)->second;
}

}  // namespace twb::js
