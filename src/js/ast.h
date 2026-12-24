#pragma once

#include <cstdint>
#include <deque>
#include <memory>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include "js/heap.h"
#include "js/string.h"

// What the parser makes and the compiler reads. All of it lives in a Program.
namespace twb::js {

enum class NodeKind : uint8_t {
  // Expressions.
  Number, String, BigInt, Null, True, False, RegExp, Template, TaggedTemplate, Identifier, This, NewTarget,
  ImportMeta, ImportCall, Array, Object, Property, Spread, Hole, Function, Class, Unary, Typeof, Delete, Update,
  Binary, Compare, Logical, Conditional, Assign, Sequence, Member, Index, PrivateMember, SuperMember, SuperIndex,
  PrivateIn, Call, SuperCall, New, OptionalChain, Yield, Await,
  // Patterns; their parts are Assign (with a default), Spread, Hole and Property.
  ArrayPattern, ObjectPattern,
  // Statements.
  Block, Var, Declarator, Expression, If, For, ForIn, ForOf, While, DoWhile, Return, Break, Continue, Throw, Try,
  Switch, Case, Labelled, With, Empty, FunctionDeclaration, ClassDeclaration, StaticBlock, Field, Heritage,
};

enum NodeFlags : uint16_t {
  kParenthesised = 1,
  kOptional = 2,       // a?.b, a?.[b], a?.()
  kComputed = 4,       // property names in brackets
  kShorthand = 8,      // {a}
  kStatic = 16,
  kMethod = 32,        // properties: methods, getters and setters
  kGetter = 64,
  kSetter = 128,
  kAwait = 256,        // for await
  kDelegate = 256,     // yield*
  kPrefix = 512,       // ++a
  kHoisted = 1024,     // a function in a block that is also a var
  kPrivate = 2048,     // class elements: #name
  kDirectEval = 4096,
  kStrictCode = 8192,
  kDefaultClause = 16384,
};

enum class CompareOp : uint8_t { Equal, NotEqual, StrictEqual, StrictNotEqual, Less, LessEqual, Greater, GreaterEqual, In, InstanceOf };
enum class LogicalOp : uint8_t { And, Or, Coalesce };
enum class UnaryOp : uint8_t { Minus, Plus, Not, BitNot, Void };
// How `op` of an Assign node is encoded: nothing, a BinaryOp or a LogicalOp.
constexpr uint8_t kPlainAssign = 0, kBinaryAssign = 1, kLogicalAssign = 32;

struct FunctionNode;
struct Scope;

struct Node {
  NodeKind kind;
  uint8_t op = 0;
  uint16_t flags = 0;
  uint32_t pos = 0, end = 0;
  Node *a = nullptr, *b = nullptr, *c = nullptr, *d = nullptr;
  Node** list = nullptr;
  uint32_t count = 0;
  String* atom = nullptr;   // names, text
  String* atom2 = nullptr;  // flags of a RegExp, raw text of a template
  double number = 0;
  FunctionNode* fn = nullptr;
  Scope* scope = nullptr;

  bool has(uint16_t f) const { return flags & f; }
};

enum class VarKind : uint8_t {
  Var, Parameter, Function, Let, Const, Class, CatchParameter, SimpleCatchParameter, FunctionName, Import,
  Private,         // the symbol of a #name, and
  PrivateMethod, PrivateGetter, PrivateSetter, PrivateAccessor,  // what is known about it
  Hidden,          // names that no script can write, such as "%home"
  This,
};

struct Variable {
  String* name;
  VarKind kind;
  Scope* scope;
  uint32_t initPos = 0;       // from here on in the source it has a value
  bool isCaptured = false;    // lives in an Environment
  bool isReassigned = false;  // by something other than its declaration
  bool isStaticPrivate = false;
  bool isPlainFunction = false;  // not async and not a generator
  bool hasTdz = false;
  int reg = -1, slot = -1;
};

enum class ScopeKind : uint8_t { Script, Module, Eval, Function, Body, Block, Catch, Class, With, StaticBlock };

struct Scope {
  ScopeKind kind;
  Scope* parent;
  FunctionNode* function;
  bool isStrict = false;
  bool isSwitch = false;       // declarations may be jumped over
  bool isDynamic = false;      // a direct eval or `with` within needs its variables by name
  bool hasSloppyEval = false;  // for those that have var: eval may add some
  bool isCatchBody = false;    // the block of a catch whose parameter has a scope of its own
  bool isHeritage = false;     // what a class extends, which does not see its private names
  bool isLoop = false;         // the head of a for loop: a new copy for each iteration
  std::deque<Variable> vars;
  std::unordered_map<String*, Variable*> names;
  std::unordered_set<String*> passing;  // vars declared within that belong further out
  std::vector<String*> refs, assigned;  // used here
  std::vector<Scope*> children;

  // For the compiler.
  int envReg = -1;
  uint32_t slotCount = 0;
  int evalVarsSlot = -1;

  Variable* find(String* name) const {
    const auto it = names.find(name);
    return it == names.end() ? nullptr : it->second;
  }
  bool hasVars() const {
    return kind == ScopeKind::Script || kind == ScopeKind::Module || kind == ScopeKind::Eval ||
           kind == ScopeKind::Function || kind == ScopeKind::Body || kind == ScopeKind::StaticBlock;
  }
};

enum class FunctionKind : uint8_t { Normal, Arrow, Method, Getter, Setter, Constructor, DerivedConstructor, FieldInit, Program };

struct FunctionNode {
  FunctionKind kind = FunctionKind::Normal;
  bool isAsync = false, isGenerator = false, isStrict = false, isExpressionBody = false;
  bool hasSimpleParams = true, hasParamExpressions = false, hasUseStrict = false;
  bool isDeclaration = false;
  String* name = nullptr;
  uint32_t pos = 0, end = 0;  // the source text
  Node** params = nullptr;
  uint32_t paramCount = 0;
  uint32_t length = 0;  // the property
  Node* body = nullptr;
  Scope* scope = nullptr;      // parameters, and vars unless `bodyScope` is there
  Scope* bodyScope = nullptr;
  std::vector<Node*> functions;  // declarations at the top, to be set up at the start
  std::vector<std::pair<Node*, Scope*>> blockFunctions;  // candidates for kHoisted

  bool isArrow() const { return kind == FunctionKind::Arrow; }
};

enum class ProgramKind : uint8_t { Script, Module, Eval };

struct ImportEntry {
  String *module, *name, *local;  // `name` is null for `* as local`
  uint32_t request;
};
struct ExportEntry {
  String *exported, *local;  // `exported` is null for `export *`
  int request = -1;          // of `export ... from`: then `local` is the name there, null for `*`
};
struct ModuleRequest {
  String* specifier;
  std::string type;     // from `with {type: ...}`
  std::string unknown;  // the name of an attribute that is not supported
};

// What surrounds the text of a direct eval.
struct EvalContext {
  bool isStrict = false, allowNewTarget = false, allowSuperProperty = false, allowSuperCall = false,
       forbidArguments = false, isDirect = false;
  std::vector<String*> privateNames;
};

class Program {
 public:
  explicit Program(VM& vm) : atoms(vm) {}
  ~Program() {
    for (char* p : pages_) delete[] p;
  }
  Program(const Program&) = delete;
  Program& operator=(const Program&) = delete;

  Node* node(NodeKind k, uint32_t pos) {
    auto* n = new (allocate(sizeof(Node))) Node{k};
    n->pos = pos;
    return n;
  }
  Node** list(const std::vector<Node*>& items) {
    auto** out = static_cast<Node**>(allocate(items.size() * sizeof(Node*)));
    std::copy(items.begin(), items.end(), out);
    return out;
  }
  Scope* scope(ScopeKind k, Scope* parent, FunctionNode* fn) {
    Scope& s = scopes_.emplace_back(Scope{k, parent, fn});
    return &s;
  }
  FunctionNode* function() { return &functions_.emplace_back(); }

  ProgramKind kind = ProgramKind::Script;
  FunctionNode* main = nullptr;
  ValueList atoms;  // keeps every string alive
  EvalContext context;

  std::vector<ModuleRequest> requests;
  std::vector<ImportEntry> imports;
  std::vector<ExportEntry> exports;
  bool hasTopLevelAwait = false;

 private:
  void* allocate(size_t size) {
    size = (size + 7) & ~size_t{7};
    if (size > left_) {
      left_ = std::max<size_t>(size, 32 * 1024);
      pages_.push_back(at_ = new char[left_]);
    }
    void* p = at_;
    at_ += size;
    left_ -= size;
    return p;
  }
  std::vector<char*> pages_;
  char* at_ = nullptr;
  size_t left_ = 0;
  std::deque<Scope> scopes_;
  std::deque<FunctionNode> functions_;
};

}  // namespace twb::js
