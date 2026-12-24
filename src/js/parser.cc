#include "js/parser.h"

#include <algorithm>

#include "js/bigint.h"
#include "js/lexer.h"
#include "js/numbers.h"
#include "js/regexp.h"

namespace twb::js {
namespace {

// How a word that may be reserved is to be read.
enum class Word : uint8_t { Name, Keyword, Forbidden };

class Parser {
 public:
  Parser(VM& vm, Program& program, std::u16string_view source)
      : vm_(vm), n_(vm.names), p_(program), source_(source), lexer_(vm, program, source, program.kind == ProgramKind::Module) {}

  bool parse();
  bool parseOnlyFunction(bool isAsync, bool isGenerator);
  bool checkParameters(bool isAsync, bool isGenerator);
  bool checkBody(bool isAsync, bool isGenerator);
  ParseError error() const;

 private:
  // What changes from one function to the next.
  struct State {
    FunctionNode* fn = nullptr;
    Word await = Word::Name, yield = Word::Name;
    bool isStrict = false;
    bool allowReturn = false, allowNewTarget = false, allowSuperProperty = false, allowSuperCall = false;
    bool forbidArguments = false;
    bool isInParams = false;  // where yield and await expressions are not allowed
    int loops = 0, switches = 0;
    std::vector<std::pair<String*, bool>> labels;  // and whether it is a loop
  };
  struct Snapshot {
    Lexer lexer;
    Token token;
    uint32_t end;
    Scope* scope;
    size_t refs, children;
  };

  // ---- Tokens ----

  bool ok() const { return !failed_; }
  Node* fail(const std::string& message, uint32_t at = UINT32_MAX) {
    if (!failed_) {
      failed_ = true;
      message_ = message;
      errorAt_ = at == UINT32_MAX ? t_.pos : at;
    }
    t_ = Token{};
    t_.pos = t_.end = errorAt_;
    return &dummy_;
  }
  Node* unexpected() {
    if (t_.type == Tok::Invalid) return fail(t_.error);
    if (t_.type == Tok::End) return fail("unexpected end of the script");
    return fail("unexpected '" + Chars(source_.substr(t_.pos, std::min<uint32_t>(t_.end - t_.pos, 30))).toUtf8() + "'");
  }
  void advance() {
    if (failed_) return;
    if (t_.type == Tok::Invalid) return void(unexpected());
    end_ = t_.end;
    t_ = lexer_.next();
  }
  Token peek() const {
    Lexer copy = lexer_;
    return copy.next();
  }
  bool at(Tok type) const { return t_.type == type; }
  // A word that is only special in some places.
  bool atWord(PropertyKey word) const { return at(Tok::Identifier) && !t_.hasEscape && t_.atom == word.string(); }
  bool eat(Tok type) {
    if (t_.type != type) return false;
    advance();
    return ok();
  }
  void expect(Tok type) {
    if (t_.type != type) return void(unexpected());
    advance();
  }
  void semicolon() {
    if (eat(Tok::Semicolon) || at(Tok::RightBrace) || (at(Tok::End) && ok()) || t_.hasNewlineBefore) return;
    unexpected();
  }
  // Names of properties may be reserved words.
  bool atName() const {
    return at(Tok::Identifier) || t_.type >= Tok::Break || at(Tok::In) || at(Tok::InstanceOf);
  }

  Snapshot save() const { return {lexer_, t_, end_, scope_, scope_->refs.size(), scope_->children.size()}; }
  void restore(const Snapshot& s) {
    lexer_ = s.lexer;
    t_ = s.token;
    end_ = s.end;
    scope_ = s.scope;
    scope_->refs.resize(s.refs);
    scope_->children.resize(s.children);
    failed_ = false;
  }
  bool enter() {
    if (failed_) return false;
    if (vm_.checkStack()) return true;
    vm_.takeException();
    fail("the code is nested too deeply");
    return false;
  }

  Node* node(NodeKind kind) { return p_.node(kind, t_.pos); }
  Node* node(NodeKind kind, uint32_t pos) { return p_.node(kind, pos); }
  Node* done(Node* n) {
    n->end = end_;
    return n;
  }
  void setList(Node* n, const std::vector<Node*>& items) {
    n->list = p_.list(items);
    n->count = static_cast<uint32_t>(items.size());
  }

  // ---- Scopes ----

  Scope* pushScope(ScopeKind kind) {
    Scope* s = p_.scope(kind, scope_, state_.fn);
    s->isStrict = state_.isStrict;
    if (scope_) scope_->children.push_back(s);
    return scope_ = s;
  }
  void popScope() { scope_ = scope_->parent; }
  Variable* add(Scope* s, String* name, VarKind kind) {
    Variable& v = s->vars.emplace_back(Variable{name, kind, s});
    s->names[name] = &v;
    return &v;
  }
  String* hidden(const std::string& name) {
    String* s = lexer_.atom(Chars(std::string_view(name)));
    return s;
  }
  static bool isLexical(const Scope* s, const Variable* v) {
    switch (v->kind) {
      case VarKind::Let: case VarKind::Const: case VarKind::Class: case VarKind::Import:
      case VarKind::CatchParameter: return true;
      case VarKind::Function: return !s->hasVars() || s->kind == ScopeKind::Module;
      default: return false;
    }
  }
  void declareVar(String* name, VarKind kind, uint32_t pos);
  void declareLexical(String* name, VarKind kind, uint32_t pos, bool isPlainFunction = false);
  void ref(String* name) { scope_->refs.push_back(name); }
  void hoistBlockFunctions(FunctionNode* fn);

  // ---- Names ----

  bool isStrictReserved(const String* s) const {
    static const std::unordered_set<std::string_view> words = {"implements", "interface", "let", "package", "private",
                                                               "protected", "public", "static", "yield"};
    const Chars c = s->chars();
    return !c.isWide && words.contains({reinterpret_cast<const char*>(c.narrow()), c.size});
  }
  // Whether the token may be used as the name of a variable here.
  bool checkIdentifier(const Token& t) {
    if (t.type != Tok::Identifier) {
      unexpected();
      return false;
    }
    const char* problem = nullptr;
    if (state_.isStrict && isStrictReserved(t.atom)) problem = "a reserved word in strict code";
    if (t.atom == n_.yield.string() && (state_.yield != Word::Name || state_.isStrict)) problem = "'yield' is reserved here";
    if (t.atom == n_.await.string() && (state_.await != Word::Name || p_.kind == ProgramKind::Module)) {
      problem = "'await' is reserved here";
    }
    if (t.hasEscape && !problem) {
      // Reserved words stay reserved when written with an escape.
      const std::u16string text = t.atom->toU16();
      Lexer again(vm_, p_, text, true);
      if (again.next().type != Tok::Identifier) problem = "a reserved word";
    }
    if (problem) fail(problem, t.pos);
    return !problem;
  }
  bool checkBinding(const Token& t) {
    if (!checkIdentifier(t)) return false;
    if (state_.isStrict && (t.atom == n_.eval.string() || t.atom == n_.arguments.string())) {
      fail("cannot declare 'eval' or 'arguments' in strict code", t.pos);
      return false;
    }
    return true;
  }

  // ---- Grammar ----

  void statements(std::vector<Node*>& out, Tok end);
  bool directives(std::vector<Node*>& out);
  Node* statement(bool isListItem);
  Node* embedded();  // the body of an if
  Node* loopBody();
  Node* noFunction(Node* n);
  Node* block(bool ownScope = true, bool isCatchBody = false);
  Node* variables(VarKind kind, bool in, bool isForHead);
  Node* forStatement();
  Node* tryStatement();
  Node* switchStatement();
  Node* labelled();
  Node* functionDeclaration(bool isListItem, bool isDefault = false);
  Node* classDeclaration(bool isDefault = false);
  bool atLetDeclaration(bool isListItem);
  Node* importDeclaration();
  Node* exportDeclaration();
  String* moduleName(bool* isString = nullptr);
  uint32_t moduleRequest();

  Node* expression(bool in = true);
  Node* sequence(Node* first, bool in);
  Node* value(bool in = true);  // an expression without commas, on its own
  Node* assignment(bool in = true);
  Node* conditional(bool in);
  Node* binary(int least, bool in);
  Node* unary();
  Node* postfix();
  Node* leftHandSide();
  Node* primary();
  Node* memberTail(Node* base, bool allowCalls);
  Node* newExpression();
  Node* importExpression();
  Node* superExpression();
  Node* templateLiteral(bool isTagged);
  Node* regExp();
  Node* arrayLiteral();
  Node* objectLiteral();
  Node* yieldExpression(bool in);
  void arguments(Node* call);
  Node* propertyName(bool* isComputed);
  Node* identifier(const Token& t);

  Node* tryArrow(bool in, bool isAsync);
  Node* functionExpression(bool isAsync, uint32_t pos);
  Node* classExpression();
  Node* classBody(String* name, uint32_t pos);
  Node* method(FunctionKind kind, bool isAsync, bool isGenerator, uint32_t pos);
  void startFunction(FunctionNode* fn, State& outer);
  void parameters(FunctionNode* fn);
  void parameter(FunctionNode* fn, std::vector<Node*>& params);
  void functionBody(FunctionNode* fn, bool in = true);
  void finishFunction(FunctionNode* fn, const State& outer, String* expressionName = nullptr);

  // ---- Patterns ----

  enum class Binding : uint8_t { Var, Let, Const, Parameter, CatchParameter };
  Node* bindingTarget(Binding kind);
  Node* bindingElement(Binding kind);
  void bind(const Token& name, Binding kind);
  Node* toPattern(Node* n);   // of an assignment
  Node* toTarget(Node* n);    // an element of one, which may have a default
  // Also notes that the variable changes. Sloppy code may assign to a call, which
  // fails when it runs.
  bool isSimpleTarget(const Node* n, bool allowsCall = false);
  void boundNames(const Node* pattern, std::vector<String*>& out);
  void setInitialised(const Node* pattern, uint32_t pos);

  static constexpr uint8_t kCrossed = 1, kAssigned = 2;
  bool resolve(Scope* s, std::unordered_map<String*, uint8_t>& free);
  bool finishProgram();

  VM& vm_;
  const VM::Names& n_;
  Program& p_;
  const std::u16string_view source_;
  Lexer lexer_;
  Token t_;
  uint32_t end_ = 0;  // of the token before
  State state_;
  Scope* scope_ = nullptr;
  bool failed_ = false;
  std::string message_;
  uint32_t errorAt_ = 0;
  Node dummy_{NodeKind::Empty};
  std::unordered_set<uint32_t> notArrows_;
  // {a = 1} is only valid if it turns out to be a pattern. This is the last one
  // that has not.
  uint32_t coverInit_ = UINT32_MAX;
  uint32_t duplicateProto_ = UINT32_MAX;
  uint32_t duplicateParameter_ = UINT32_MAX;
  int hiddenCount_ = 0;
  std::unordered_set<String*> exported_;
  std::vector<std::pair<String*, uint32_t>> exportedLocals_;
};

// ---- Scopes ----

void Parser::declareVar(String* name, VarKind kind, uint32_t pos) {
  if (!ok()) return;
  for (Scope* s = scope_;; s = s->parent) {
    Variable* v = s->find(name);
    if (v && isLexical(s, v)) return void(fail("'" + name->toUtf8() + "' has already been declared", pos));
    if (!s->hasVars()) {
      s->passing.insert(name);
      continue;
    }
    if (!v) v = add(s, name, kind);
    if (kind == VarKind::Function && v->kind == VarKind::Var) v->kind = kind;
    // More than one place gives it a value.
    v->isReassigned = true;
    return;
  }
}

void Parser::declareLexical(String* name, VarKind kind, uint32_t pos, bool isPlainFunction) {
  if (!ok()) return;
  Scope* s = scope_;
  const Variable* v = s->find(name);
  bool conflict = v || s->passing.contains(name);
  // Two plain functions in one block are allowed in sloppy code.
  if (v && isPlainFunction && v->isPlainFunction && !state_.isStrict && !s->passing.contains(name)) conflict = false;
  if (v && conflict && v->kind == VarKind::Hidden) conflict = false;
  if (s->kind == ScopeKind::Body) {
    const Variable* parameter = s->parent->find(name);
    conflict |= parameter && parameter->kind == VarKind::Parameter;
  } else if (s->isCatchBody) {
    conflict |= s->parent->find(name) != nullptr;
  }
  if (conflict) return void(fail("'" + name->toUtf8() + "' has already been declared", pos));
  if (v) return;
  Variable* added = add(s, name, kind);
  added->isPlainFunction = isPlainFunction;
  added->initPos = kind == VarKind::Function ? 0 : UINT32_MAX;
  added->hasTdz = kind != VarKind::Function;
  if (kind == VarKind::Function) added->isReassigned = true;
}

// Annex B.3.2: functions in blocks also become a var of the function around
// them, unless that would be an error if they were written as one.
void Parser::hoistBlockFunctions(FunctionNode* fn) {
  for (const auto& [n, where] : fn->blockFunctions) {
    String* name = n->atom;
    bool isAllowed = true;
    Scope* s = where->parent;
    for (; isAllowed; s = s->parent) {
      const Variable* v = s->find(name);
      if (v && isLexical(s, v)) isAllowed = false;
      if (s->hasVars()) break;
    }
    if (!isAllowed) continue;
    const Variable* parameter = s->kind == ScopeKind::Body ? s->parent->find(name) : s->find(name);
    if (parameter && parameter->kind == VarKind::Parameter) continue;
    for (Scope* b = where->parent; b != s; b = b->parent) b->passing.insert(name);
    n->flags |= kHoisted;
    if (!s->find(name)) {
      add(s, name, VarKind::Var);
    }
    s->find(name)->isReassigned = true;
  }
}

// ---- Statements ----

void Parser::statements(std::vector<Node*>& out, Tok end) {
  while (ok() && !at(end)) out.push_back(statement(true));
}

// Returns whether the code is strict from here on.
bool Parser::directives(std::vector<Node*>& out) {
  bool isStrict = false, hasOctal = false;
  while (at(Tok::String)) {
    const Token t = t_;
    Node* n = statement(true);
    if (!ok()) break;
    out.push_back(n);
    if (n->kind != NodeKind::Expression || n->a->kind != NodeKind::String || n->a->has(kParenthesised)) break;
    hasOctal |= t.isLegacyOctal;
    if (!t.hasEscape && t.atom == n_.use_strict.string()) isStrict = state_.isStrict = scope_->isStrict = true;
    if (hasOctal && state_.isStrict) fail("octal escapes are not allowed in strict code", t.pos);
  }
  return isStrict;
}

bool Parser::atLetDeclaration(bool isListItem) {
  if (!atWord(n_.let)) return false;
  const Token next = peek();
  if (next.type == Tok::LeftBracket) return true;
  if (!isListItem && next.hasNewlineBefore) return false;
  return next.type == Tok::LeftBrace || (next.type == Tok::Identifier) || next.type >= Tok::Break;
}

Node* Parser::statement(bool isListItem) {
  if (!enter()) return &dummy_;
  Node* n = node(NodeKind::Empty);
  switch (t_.type) {
    case Tok::LeftBrace: return block();
    case Tok::Semicolon: advance(); return done(n);
    case Tok::Var: {
      n = variables(VarKind::Var, true, false);
      semicolon();
      return done(n);
    }
    case Tok::Const:
      if (!isListItem) return unexpected();
      n = variables(VarKind::Const, true, false);
      semicolon();
      return done(n);
    case Tok::Function:
      if (!isListItem) return unexpected();
      return functionDeclaration(true);
    case Tok::Class:
      if (!isListItem) return unexpected();
      return classDeclaration();
    case Tok::If:
      n->kind = NodeKind::If;
      advance();
      expect(Tok::LeftParen);
      n->a = expression();
      expect(Tok::RightParen);
      n->b = embedded();
      if (eat(Tok::Else)) n->c = embedded();
      return done(n);
    case Tok::For: return forStatement();
    case Tok::While:
      n->kind = NodeKind::While;
      advance();
      expect(Tok::LeftParen);
      n->a = expression();
      expect(Tok::RightParen);
      n->d = loopBody();
      return done(n);
    case Tok::Do:
      n->kind = NodeKind::DoWhile;
      advance();
      n->d = loopBody();
      expect(Tok::While);
      expect(Tok::LeftParen);
      n->a = expression();
      expect(Tok::RightParen);
      eat(Tok::Semicolon);
      return done(n);
    case Tok::Continue:
    case Tok::Break: {
      const bool isBreak = at(Tok::Break);
      n->kind = isBreak ? NodeKind::Break : NodeKind::Continue;
      advance();
      if (at(Tok::Identifier) && !t_.hasNewlineBefore) {
        if (!checkIdentifier(t_)) return n;
        n->atom = t_.atom;
        const auto it = std::find_if(state_.labels.begin(), state_.labels.end(), [&](const auto& l) { return l.first == n->atom; });
        if (it == state_.labels.end() || (!isBreak && !it->second)) return fail("there is no such label around this");
        advance();
      } else if (state_.loops == 0 && !(isBreak && state_.switches > 0)) {
        return fail(isBreak ? "nothing to break out of" : "no loop to continue", n->pos);
      }
      semicolon();
      return done(n);
    }
    case Tok::Return:
      n->kind = NodeKind::Return;
      if (!state_.allowReturn) return fail("return outside of a function");
      advance();
      if (!at(Tok::Semicolon) && !at(Tok::RightBrace) && !at(Tok::End) && !t_.hasNewlineBefore) n->a = expression();
      semicolon();
      return done(n);
    case Tok::Throw:
      n->kind = NodeKind::Throw;
      advance();
      if (t_.hasNewlineBefore) return fail("unexpected line break after throw");
      n->a = expression();
      semicolon();
      return done(n);
    case Tok::Try: return tryStatement();
    case Tok::Switch: return switchStatement();
    case Tok::With:
      n->kind = NodeKind::With;
      if (state_.isStrict) return fail("'with' is not allowed in strict code");
      advance();
      expect(Tok::LeftParen);
      n->a = expression();
      expect(Tok::RightParen);
      n->scope = pushScope(ScopeKind::With);
      n->scope->isDynamic = true;
      n->d = noFunction(statement(false));
      popScope();
      return done(n);
    case Tok::Debugger: advance(); semicolon(); return done(n);
    case Tok::Import: {
      const Token next = peek();
      if (next.type == Tok::LeftParen || next.type == Tok::Dot) break;
      if (p_.kind != ProgramKind::Module || scope_->kind != ScopeKind::Module || !isListItem) {
        return fail("imports are only allowed at the top of a module");
      }
      return importDeclaration();
    }
    case Tok::Export:
      if (p_.kind != ProgramKind::Module || scope_->kind != ScopeKind::Module || !isListItem) {
        return fail("exports are only allowed at the top of a module");
      }
      return exportDeclaration();
    case Tok::Identifier: {
      if (isListItem || atWord(n_.let)) {
        if (atLetDeclaration(isListItem)) {
          if (!isListItem) return fail("a declaration is not allowed here");
          n = variables(VarKind::Let, true, false);
          semicolon();
          return done(n);
        }
      }
      const Token next = peek();
      if (atWord(n_.async) && next.type == Tok::Function && !next.hasNewlineBefore) {
        if (!isListItem) return fail("a declaration is not allowed here");
        return functionDeclaration(true);
      }
      if (next.type == Tok::Colon) {
        return labelled();
      }
      break;
    }
    default: break;
  }
  n->kind = NodeKind::Expression;
  n->a = expression();
  semicolon();
  return done(n);
}

// The body of if and else, where sloppy code may have a function.
Node* Parser::embedded() {
  if (!at(Tok::Function) || state_.isStrict) return noFunction(statement(false));
  if (peek().type == Tok::Star) return unexpected();
  Node* n = node(NodeKind::Block);
  n->scope = pushScope(ScopeKind::Block);
  setList(n, {functionDeclaration(false)});
  popScope();
  return done(n);
}

Node* Parser::loopBody() {
  ++state_.loops;
  Node* n = noFunction(statement(false));
  --state_.loops;
  return n;
}

// The body of a statement is not a function, and a label does not make it better.
Node* Parser::noFunction(Node* n) {
  for (const Node* i = n; i; i = i->a) {
    if (i->kind == NodeKind::FunctionDeclaration) return fail("unexpected function declaration", i->pos);
    if (i->kind != NodeKind::Labelled) break;
  }
  return n;
}

Node* Parser::block(bool ownScope, bool isCatchBody) {
  Node* n = node(NodeKind::Block);
  expect(Tok::LeftBrace);
  if (ownScope) {
    n->scope = pushScope(ScopeKind::Block);
    n->scope->isCatchBody = isCatchBody;
  }
  std::vector<Node*> items;
  statements(items, Tok::RightBrace);
  if (ownScope) popScope();
  expect(Tok::RightBrace);
  setList(n, items);
  return done(n);
}

Node* Parser::variables(VarKind kind, bool in, bool isForHead) {
  Node* n = node(NodeKind::Var);
  n->op = static_cast<uint8_t>(kind);
  const Binding binding = kind == VarKind::Var ? Binding::Var : kind == VarKind::Let ? Binding::Let : Binding::Const;
  advance();
  std::vector<Node*> items;
  do {
    Node* d = node(NodeKind::Declarator);
    d->a = bindingTarget(binding);
    const bool isInOf = isForHead && (at(Tok::In) || (atWord(n_.of) && items.empty()));
    if (eat(Tok::Assign)) {
      d->b = value(in);
    } else if (!isInOf && (d->a->kind != NodeKind::Identifier || kind == VarKind::Const)) {
      return fail("a value is missing in the declaration");
    }
    if (kind != VarKind::Var) setInitialised(d->a, end_);
    items.push_back(done(d));
  } while (eat(Tok::Comma));
  setList(n, items);
  return done(n);
}

Node* Parser::forStatement() {
  Node* n = node(NodeKind::For);
  advance();
  bool isAwait = false;
  if (atWord(n_.await)) {
    if (state_.await != Word::Keyword || state_.isInParams) return unexpected();
    if (!state_.fn || state_.fn->kind == FunctionKind::Program) p_.hasTopLevelAwait = true;
    isAwait = true;
    advance();
  }
  expect(Tok::LeftParen);
  // The body and the head see a scope of their own if there is a let or const.
  Node* init = nullptr;
  bool startsWithLet = false, startsWithAsync = false;
  n->scope = pushScope(ScopeKind::Block);
  const uint32_t start = t_.pos;
  if (at(Tok::Var)) {
    init = variables(VarKind::Var, false, true);
  } else if (at(Tok::Const) || (atWord(n_.let) && [&] {
               const Token next = peek();
               return next.type == Tok::LeftBracket || next.type == Tok::LeftBrace ||
                      (next.type == Tok::Identifier && !(next.atom == n_.of.string() && !next.hasEscape && [&] {
                         // `for (let of ...` declares only if it is not `for (let of x)`,
                         // which is an error anyway.
                         Lexer copy = lexer_;
                         copy.next();
                         const Token after = copy.next();
                         return after.type != Tok::Assign && after.type != Tok::Semicolon && after.type != Tok::Comma &&
                                after.type != Tok::In && !(after.type == Tok::Identifier && after.atom == n_.of.string());
                       }())) ||
                      (next.type >= Tok::Break && next.type != Tok::In && next.type != Tok::InstanceOf);
             }())) {
    init = variables(at(Tok::Const) ? VarKind::Const : VarKind::Let, false, true);
  } else if (!at(Tok::Semicolon)) {
    startsWithLet = atWord(n_.let);
    startsWithAsync = atWord(n_.async) && peek().type == Tok::Identifier;
    const uint32_t cover = coverInit_, proto = duplicateProto_;
    coverInit_ = duplicateProto_ = UINT32_MAX;
    init = assignment(false);
    const bool isOf = atWord(n_.of);
    if (ok() && (at(Tok::In) || isOf)) {
      if (isOf && startsWithLet) return fail("'let' is not allowed here", start);
      if (isOf && startsWithAsync && !isAwait && init->kind == NodeKind::Identifier) return fail("'async' is not allowed here", start);
      if ((init->kind == NodeKind::Array || init->kind == NodeKind::Object) && !init->has(kParenthesised)) {
        init = toPattern(init);
        coverInit_ = duplicateProto_ = UINT32_MAX;
      } else if (!isSimpleTarget(init, true)) {
        return fail("invalid left side of a loop", start);
      }
    } else {
      init = sequence(init, false);
    }
    if (coverInit_ != UINT32_MAX) return fail("invalid shorthand property", coverInit_);
    if (duplicateProto_ != UINT32_MAX) return fail("__proto__ is there twice", duplicateProto_);
    coverInit_ = cover;
    duplicateProto_ = proto;
  }
  if (ok() && init && (at(Tok::In) || atWord(n_.of))) {
    const bool isOf = !at(Tok::In);
    if (isAwait && !isOf) return unexpected();
    if (init->kind == NodeKind::Var) {
      if (init->count != 1) return fail("only one variable is allowed in the head of this loop", start);
      const Node* d = init->list[0];
      const bool isLegacy = !isOf && !state_.isStrict && init->op == static_cast<uint8_t>(VarKind::Var) &&
                            d->a->kind == NodeKind::Identifier;
      if (d->b && !isLegacy) return fail("no initial value is allowed in the head of this loop", start);
    }
    advance();
    n->kind = isOf ? NodeKind::ForOf : NodeKind::ForIn;
    if (isAwait) n->flags |= kAwait;
    n->a = init;
    if (init->kind == NodeKind::Var && init->op != static_cast<uint8_t>(VarKind::Var)) {
      setInitialised(init->list[0]->a, UINT32_MAX);
    }
    n->b = isOf ? value() : expression();
    if (init->kind == NodeKind::Var && init->op != static_cast<uint8_t>(VarKind::Var)) setInitialised(init->list[0]->a, end_);
    expect(Tok::RightParen);
    n->d = loopBody();
    popScope();
    return done(n);
  }
  if (isAwait) return unexpected();
  for (uint32_t i = 0; init && init->kind == NodeKind::Var && i < init->count; ++i) {
    const Node* d = init->list[i];
    if (!d->b && (d->a->kind != NodeKind::Identifier || init->op == static_cast<uint8_t>(VarKind::Const))) {
      return fail("a value is missing in the declaration", d->pos);
    }
  }
  n->a = init;
  n->scope->isLoop = true;
  expect(Tok::Semicolon);
  if (!at(Tok::Semicolon)) n->b = expression();
  expect(Tok::Semicolon);
  if (!at(Tok::RightParen)) n->c = expression();
  expect(Tok::RightParen);
  n->d = loopBody();
  popScope();
  return done(n);
}

Node* Parser::tryStatement() {
  Node* n = node(NodeKind::Try);
  advance();
  n->a = block();
  if (eat(Tok::Catch)) {
    n->scope = pushScope(ScopeKind::Catch);
    if (eat(Tok::LeftParen)) {
      n->b = bindingTarget(Binding::CatchParameter);
      if (ok() && n->b->kind == NodeKind::Identifier) scope_->find(n->b->atom)->kind = VarKind::SimpleCatchParameter;
      setInitialised(n->b, end_);
      expect(Tok::RightParen);
    }
    // What is in the block is not visible in the parameter.
    const bool ownScope = n->b && n->b->kind != NodeKind::Identifier;
    n->c = block(ownScope, true);
    popScope();
  }
  if (eat(Tok::Finally)) n->d = block();
  if (!n->c && !n->d) return unexpected();
  return done(n);
}

Node* Parser::switchStatement() {
  Node* n = node(NodeKind::Switch);
  advance();
  expect(Tok::LeftParen);
  n->a = expression();
  expect(Tok::RightParen);
  expect(Tok::LeftBrace);
  n->scope = pushScope(ScopeKind::Block);
  n->scope->isSwitch = true;
  ++state_.switches;
  std::vector<Node*> cases;
  bool hasDefault = false;
  while (ok() && !at(Tok::RightBrace)) {
    Node* c = node(NodeKind::Case);
    if (eat(Tok::Default)) {
      if (hasDefault) return fail("more than one default clause", c->pos);
      hasDefault = true;
      c->flags |= kDefaultClause;
    } else {
      expect(Tok::Case);
      c->a = expression();
    }
    expect(Tok::Colon);
    std::vector<Node*> items;
    while (ok() && !at(Tok::Case) && !at(Tok::Default) && !at(Tok::RightBrace)) items.push_back(statement(true));
    setList(c, items);
    cases.push_back(done(c));
  }
  --state_.switches;
  popScope();
  expect(Tok::RightBrace);
  setList(n, cases);
  return done(n);
}

Node* Parser::labelled() {
  Node* n = node(NodeKind::Labelled);
  if (!checkIdentifier(t_)) return n;
  n->atom = t_.atom;
  for (const auto& l : state_.labels) {
    if (l.first == n->atom) return fail("the label is already in use");
  }
  advance();
  advance();
  // Whether it can be continued depends on what comes after all labels.
  Lexer ahead = lexer_;
  Token t = t_;
  while (t.type == Tok::Identifier) {
    if (ahead.next().type != Tok::Colon) break;
    t = ahead.next();
  }
  state_.labels.emplace_back(n->atom, t.type == Tok::For || t.type == Tok::While || t.type == Tok::Do);
  if (at(Tok::Function)) {
    if (state_.isStrict || peek().type == Tok::Star) return unexpected();
    n->a = functionDeclaration(true);
  } else {
    n->a = statement(false);
  }
  state_.labels.pop_back();
  return done(n);
}

Node* Parser::functionDeclaration(bool, bool isDefault) {
  Node* n = node(NodeKind::FunctionDeclaration);
  const uint32_t start = t_.pos;
  const bool isAsync = at(Tok::Identifier);
  if (isAsync) advance();
  expect(Tok::Function);
  const bool isGenerator = eat(Tok::Star);
  const Token name = t_;
  if (isDefault && at(Tok::LeftParen)) {
    n->atom = n_.starDefault.string();
  } else {
    if (!checkBinding(t_)) return n;
    n->atom = t_.atom;
    advance();
  }
  const bool isTop = scope_->hasVars() && scope_->kind != ScopeKind::Module;
  if (isTop) {
    declareVar(n->atom, VarKind::Function, name.pos);
  } else {
    declareLexical(n->atom, VarKind::Function, name.pos, !isAsync && !isGenerator);
  }
  FunctionNode* const outer = state_.fn;
  n->fn = method(FunctionKind::Normal, isAsync, isGenerator, start)->fn;
  n->fn->name = isDefault && n->atom == n_.starDefault.string() ? n_.default_.string() : n->atom;
  n->fn->isDeclaration = true;
  if (!ok()) return n;
  if (n->fn->isStrict && !state_.isStrict && name.type == Tok::Identifier) {
    // The name follows the rules of the body.
    state_.isStrict = true;
    checkBinding(name);
    state_.isStrict = false;
  }
  if (!isTop && scope_->kind != ScopeKind::Module && !isAsync && !isGenerator && !state_.isStrict) {
    outer->blockFunctions.emplace_back(n, scope_);
  }
  return done(n);
}

Node* Parser::classDeclaration(bool isDefault) {
  Node* n = node(NodeKind::ClassDeclaration);
  const uint32_t start = t_.pos;
  advance();
  String* name = nullptr;
  if (isDefault && (at(Tok::Extends) || at(Tok::LeftBrace))) {
    n->atom = n_.starDefault.string();
  } else {
    const bool before = state_.isStrict;
    state_.isStrict = true;
    if (!checkBinding(t_)) return n;
    state_.isStrict = before;
    n->atom = name = t_.atom;
  }
  const uint32_t namePos = t_.pos;
  if (name) advance();
  declareLexical(n->atom, VarKind::Class, namePos);
  n->a = classBody(name, start);
  if (!ok()) return n;
  scope_->find(n->atom)->initPos = end_;
  return done(n);
}

// ---- Modules ----

String* Parser::moduleName(bool* isString) {
  if (isString) *isString = at(Tok::String);
  if (at(Tok::String)) {
    const Chars c = t_.atom->chars();
    for (size_t i = 0; i < c.size;) {
      const char32_t code = c.codePointAt(i);
      if (code >= 0xD800 && code < 0xE000) fail("the name is not valid Unicode");
    }
  } else if (!atName()) {
    unexpected();
  }
  String* s = t_.atom;
  advance();
  return ok() ? s : n_.empty.string();
}

uint32_t Parser::moduleRequest() {
  if (!at(Tok::String)) {
    unexpected();
    return 0;
  }
  ModuleRequest r{t_.atom, ""};
  advance();
  if (eat(Tok::With)) {
    expect(Tok::LeftBrace);
    std::unordered_set<String*> keys;
    while (ok() && !at(Tok::RightBrace)) {
      if (!at(Tok::String) && !atName()) unexpected();
      String* key = t_.atom;
      if (ok() && !keys.insert(key).second) fail("the attribute is there twice");
      advance();
      expect(Tok::Colon);
      if (!at(Tok::String)) unexpected();
      if (ok()) (key == n_.type.string() ? r.type : r.unknown) = (key == n_.type.string() ? t_.atom : key)->toUtf8();
      advance();
      if (!eat(Tok::Comma)) break;
    }
    expect(Tok::RightBrace);
  }
  for (uint32_t i = 0; i < p_.requests.size(); ++i) {
    if (p_.requests[i].specifier == r.specifier && p_.requests[i].type == r.type &&
        p_.requests[i].unknown == r.unknown) {
      return i;
    }
  }
  p_.requests.push_back(r);
  return static_cast<uint32_t>(p_.requests.size() - 1);
}

Node* Parser::importDeclaration() {
  Node* n = node(NodeKind::Empty);
  advance();
  if (at(Tok::String)) {
    moduleRequest();
    semicolon();
    return done(n);
  }
  std::vector<ImportEntry> entries;
  const auto local = [&]() -> String* {
    if (!checkBinding(t_)) return nullptr;
    String* s = t_.atom;
    declareLexical(s, VarKind::Import, t_.pos);
    advance();
    return s;
  };
  bool more = true;
  if (at(Tok::Identifier)) {
    entries.push_back({nullptr, n_.default_.string(), local(), 0});
    more = eat(Tok::Comma);
  }
  if (more && eat(Tok::Star)) {
    if (!atWord(n_.as)) return unexpected();
    advance();
    entries.push_back({nullptr, nullptr, local(), 0});
  } else if (more) {
    expect(Tok::LeftBrace);
    while (ok() && !at(Tok::RightBrace)) {
      const Token first = t_;
      String* name = moduleName();
      if (atWord(n_.as)) {
        advance();
        entries.push_back({nullptr, name, local(), 0});
      } else {
        if (!checkBinding(first)) return n;
        declareLexical(name, VarKind::Import, first.pos);
        entries.push_back({nullptr, name, name, 0});
      }
      if (!eat(Tok::Comma)) break;
    }
    expect(Tok::RightBrace);
  }
  if (!atWord(n_.from)) return unexpected();
  advance();
  const uint32_t request = moduleRequest();
  semicolon();
  for (ImportEntry& e : entries) {
    e.request = request;
    p_.imports.push_back(e);
  }
  return done(n);
}

Node* Parser::exportDeclaration() {
  Node* n = node(NodeKind::Empty);
  advance();
  const auto add = [&](String* exported, String* local, int request) {
    if (exported && ok() && !exported_.insert(exported).second) {
      return void(fail("'" + exported->toUtf8() + "' is exported twice"));
    }
    p_.exports.push_back({exported, local, request});
  };
  if (eat(Tok::Star)) {
    String* name = nullptr;
    if (atWord(n_.as)) {
      advance();
      name = moduleName();
    }
    if (!atWord(n_.from)) return unexpected();
    advance();
    add(name, nullptr, static_cast<int>(moduleRequest()));
    semicolon();
    return done(n);
  }
  if (eat(Tok::LeftBrace)) {
    struct Item {
      String *local, *exported;
      Token token;
    };
    std::vector<Item> items;
    while (ok() && !at(Tok::RightBrace)) {
      const Token first = t_;
      String* name = moduleName();
      String* exported = name;
      if (atWord(n_.as)) {
        advance();
        exported = moduleName();
      }
      items.push_back({name, exported, first});
      if (!eat(Tok::Comma)) break;
    }
    expect(Tok::RightBrace);
    int request = -1;
    if (atWord(n_.from)) {
      advance();
      request = static_cast<int>(moduleRequest());
    } else {
      for (const Item& i : items) {
        if (!checkIdentifier(i.token)) return n;
        exportedLocals_.emplace_back(i.local, i.token.pos);
      }
    }
    for (const Item& i : items) add(i.exported, i.local, request);
    semicolon();
    return done(n);
  }
  if (eat(Tok::Default)) {
    String* def = n_.default_.string();
    const Token next = peek();
    if (at(Tok::Function) || (atWord(n_.async) && next.type == Tok::Function && !next.hasNewlineBefore)) {
      n = functionDeclaration(true, true);
      add(def, n->atom, -1);
      return n;
    }
    if (at(Tok::Class)) {
      n = classDeclaration(true);
      add(def, n->atom, -1);
      return n;
    }
    // Like `const *default* = ...`.
    n->kind = NodeKind::Var;
    n->op = static_cast<uint8_t>(VarKind::Const);
    Node* d = node(NodeKind::Declarator);
    d->a = node(NodeKind::Identifier);
    d->a->atom = n_.starDefault.string();
    declareLexical(d->a->atom, VarKind::Const, t_.pos);
    d->b = value();
    setInitialised(d->a, end_);
    semicolon();
    setList(n, {done(d)});
    add(def, n_.starDefault.string(), -1);
    return done(n);
  }
  if (at(Tok::Var) || at(Tok::Const) || at(Tok::Class) || at(Tok::Function) || atLetDeclaration(true) || atWord(n_.async)) {
    if (atWord(n_.async) && peek().type != Tok::Function) return unexpected();
    n = statement(true);
    std::vector<String*> names;
    if (n->kind == NodeKind::Var) {
      for (uint32_t i = 0; i < n->count; ++i) boundNames(n->list[i]->a, names);
    } else {
      names.push_back(n->atom);
    }
    for (String* name : names) add(name, name, -1);
    return n;
  }
  return unexpected();
}

// ---- Patterns ----

void Parser::bind(const Token& t, Binding kind) {
  if (!checkBinding(t)) return;
  if ((kind == Binding::Let || kind == Binding::Const) && t.atom == n_.let.string()) {
    return void(fail("'let' cannot be the name of a variable here", t.pos));
  }
  switch (kind) {
    case Binding::Var: return declareVar(t.atom, VarKind::Var, t.pos);
    case Binding::Let: return declareLexical(t.atom, VarKind::Let, t.pos);
    case Binding::Const: return declareLexical(t.atom, VarKind::Const, t.pos);
    case Binding::CatchParameter: return declareLexical(t.atom, VarKind::CatchParameter, t.pos);
    case Binding::Parameter:
      if (scope_->find(t.atom)) {
        duplicateParameter_ = std::min(duplicateParameter_, t.pos);
      } else {
        add(scope_, t.atom, VarKind::Parameter)->initPos = UINT32_MAX;
      }
      return;
  }
}

Node* Parser::bindingTarget(Binding kind) {
  if (!enter()) return &dummy_;
  if (at(Tok::LeftBracket)) {
    Node* n = node(NodeKind::ArrayPattern);
    advance();
    std::vector<Node*> items;
    while (ok() && !at(Tok::RightBracket)) {
      if (at(Tok::Comma)) {
        items.push_back(node(NodeKind::Hole));
        advance();
        continue;
      }
      if (at(Tok::Ellipsis)) {
        Node* rest = node(NodeKind::Spread);
        advance();
        rest->a = bindingTarget(kind);
        items.push_back(done(rest));
        break;
      }
      items.push_back(bindingElement(kind));
      if (!at(Tok::RightBracket)) expect(Tok::Comma);
    }
    expect(Tok::RightBracket);
    setList(n, items);
    return done(n);
  }
  if (at(Tok::LeftBrace)) {
    Node* n = node(NodeKind::ObjectPattern);
    advance();
    std::vector<Node*> items;
    while (ok() && !at(Tok::RightBrace)) {
      if (at(Tok::Ellipsis)) {
        Node* rest = node(NodeKind::Spread);
        advance();
        const Token t = t_;
        rest->a = node(NodeKind::Identifier);
        rest->a->atom = t.atom;
        bind(t, kind);
        advance();
        items.push_back(done(rest));
        break;
      }
      Node* item = node(NodeKind::Property);
      const Token first = t_;
      bool isComputed = false;
      item->a = propertyName(&isComputed);
      if (isComputed) item->flags |= kComputed;
      if (eat(Tok::Colon)) {
        item->b = bindingElement(kind);
      } else {
        if (first.type != Tok::Identifier) return unexpected();
        item->b = node(NodeKind::Identifier, first.pos);
        item->b->atom = first.atom;
        bind(first, kind);
        done(item->b);
        if (at(Tok::Assign)) {
          Node* assign = node(NodeKind::Assign, first.pos);
          advance();
          assign->a = item->b;
          assign->b = value();
          item->b = done(assign);
        }
      }
      items.push_back(done(item));
      if (!at(Tok::RightBrace)) expect(Tok::Comma);
    }
    expect(Tok::RightBrace);
    setList(n, items);
    return done(n);
  }
  Node* n = node(NodeKind::Identifier);
  n->atom = t_.atom;
  bind(t_, kind);
  advance();
  return done(n);
}

Node* Parser::bindingElement(Binding kind) {
  Node* target = bindingTarget(kind);
  if (!at(Tok::Assign)) return target;
  Node* n = node(NodeKind::Assign, target->pos);
  advance();
  n->a = target;
  n->b = value();
  return done(n);
}

void Parser::boundNames(const Node* n, std::vector<String*>& out) {
  if (!n) return;
  switch (n->kind) {
    case NodeKind::Identifier: out.push_back(n->atom); break;
    case NodeKind::Assign:
    case NodeKind::Spread: boundNames(n->a, out); break;
    case NodeKind::Property: boundNames(n->b, out); break;
    case NodeKind::ArrayPattern:
    case NodeKind::ObjectPattern:
      for (uint32_t i = 0; i < n->count; ++i) boundNames(n->list[i], out);
      break;
    default: break;
  }
}

void Parser::setInitialised(const Node* pattern, uint32_t pos) {
  if (!ok()) return;
  std::vector<String*> names;
  boundNames(pattern, names);
  for (String* name : names) {
    if (Variable* v = scope_->find(name)) v->initPos = pos;
  }
}

bool Parser::isSimpleTarget(const Node* n, bool allowsCall) {
  switch (n->kind) {
    case NodeKind::Identifier:
      scope_->assigned.push_back(n->atom);
      return !state_.isStrict || (n->atom != n_.eval.string() && n->atom != n_.arguments.string());
    case NodeKind::Member: case NodeKind::Index: case NodeKind::PrivateMember: case NodeKind::SuperMember:
    case NodeKind::SuperIndex: return true;
    case NodeKind::Call: return allowsCall && !state_.isStrict;
    default: return false;
  }
}

Node* Parser::toTarget(Node* n) {
  if (n->kind == NodeKind::Assign && n->op == kPlainAssign && !n->has(kParenthesised)) {
    // Its left side has been looked at already.
    if (!n->has(kShorthand) || isSimpleTarget(n->a)) return n;
  }
  if ((n->kind == NodeKind::Array || n->kind == NodeKind::Object) && !n->has(kParenthesised)) return toPattern(n);
  if (!isSimpleTarget(n)) return fail("invalid assignment target", n->pos);
  return n;
}

Node* Parser::toPattern(Node* n) {
  if (!enter()) return n;
  const bool isArray = n->kind == NodeKind::Array;
  n->kind = isArray ? NodeKind::ArrayPattern : NodeKind::ObjectPattern;
  for (uint32_t i = 0; i < n->count && ok(); ++i) {
    Node*& item = n->list[i];
    if (item->kind == NodeKind::Hole) continue;
    if (item->kind == NodeKind::Spread) {
      if (i + 1 < n->count || item->has(kDefaultClause)) return fail("the rest has to come last", item->pos);
      if (isArray) {
        if (item->a->kind == NodeKind::Assign) return fail("invalid assignment target", item->pos);
        item->a = toTarget(item->a);
      } else if (!isSimpleTarget(item->a)) {
        return fail("invalid assignment target", item->pos);
      }
    } else if (isArray) {
      item = toTarget(item);
    } else {
      if (item->has(kMethod)) return fail("invalid assignment target", item->pos);
      item->b = toTarget(item->b);
    }
  }
  return n;
}

// ---- Expressions ----

Node* Parser::identifier(const Token& t) {
  Node* n = node(NodeKind::Identifier, t.pos);
  n->end = t.end;
  if (!checkIdentifier(t)) return n;
  if (state_.forbidArguments && t.atom == n_.arguments.string()) return fail("'arguments' is not allowed here", t.pos);
  n->atom = t.atom;
  ref(t.atom);
  return n;
}

Node* Parser::value(bool in) {
  const uint32_t cover = coverInit_, proto = duplicateProto_;
  coverInit_ = duplicateProto_ = UINT32_MAX;
  Node* n = assignment(in);
  if (coverInit_ != UINT32_MAX) return fail("invalid shorthand property", coverInit_);
  if (duplicateProto_ != UINT32_MAX) return fail("__proto__ is there twice", duplicateProto_);
  coverInit_ = cover;
  duplicateProto_ = proto;
  return n;
}

// What may come after the first part of an expression.
Node* Parser::sequence(Node* first, bool in) {
  if (!at(Tok::Comma)) return first;
  std::vector<Node*> items{first};
  while (eat(Tok::Comma)) items.push_back(assignment(in));
  Node* all = node(NodeKind::Sequence, first->pos);
  setList(all, items);
  return done(all);
}

Node* Parser::expression(bool in) {
  const uint32_t cover = coverInit_, proto = duplicateProto_;
  coverInit_ = duplicateProto_ = UINT32_MAX;
  Node* n = sequence(assignment(in), in);
  if (coverInit_ != UINT32_MAX) return fail("invalid shorthand property", coverInit_);
  if (duplicateProto_ != UINT32_MAX) return fail("__proto__ is there twice", duplicateProto_);
  coverInit_ = cover;
  duplicateProto_ = proto;
  return n;
}

Node* Parser::yieldExpression(bool in) {
  Node* n = node(NodeKind::Yield);
  if (state_.isInParams) return fail("'yield' is not allowed in parameters");
  advance();
  if (!t_.hasNewlineBefore) {
    if (at(Tok::Star)) {
      advance();
      n->flags |= kDelegate;
      n->a = assignment(in);
    } else {
      switch (t_.type) {
        case Tok::End: case Tok::RightParen: case Tok::RightBrace: case Tok::RightBracket: case Tok::Colon:
        case Tok::Semicolon: case Tok::Comma: case Tok::In: break;
        default: n->a = assignment(in);
      }
    }
  }
  return done(n);
}

Node* Parser::assignment(bool in) {
  if (!enter()) return &dummy_;
  if (atWord(n_.yield) && state_.yield == Word::Keyword) return yieldExpression(in);
  // Functions with an arrow.
  if (at(Tok::LeftParen)) {
    if (Node* n = tryArrow(in, false)) return n;
  } else if (at(Tok::Identifier)) {
    const Token next = peek();
    if (next.type == Tok::Arrow && !next.hasNewlineBefore) {
      if (Node* n = tryArrow(in, false)) return n;
    }
    if (atWord(n_.async) && !next.hasNewlineBefore && (next.type == Tok::LeftParen || next.type == Tok::Identifier)) {
      if (Node* n = tryArrow(in, true)) return n;
    }
  }
  const uint32_t start = t_.pos;
  const uint32_t cover = coverInit_, proto = duplicateProto_;
  Node* left = conditional(in);
  if (t_.type < Tok::Assign || t_.type > Tok::CoalesceAssign || !ok()) return left;
  Node* n = node(NodeKind::Assign, start);
  if (at(Tok::Assign)) {
    if ((left->kind == NodeKind::Array || left->kind == NodeKind::Object) && !left->has(kParenthesised)) {
      left = toPattern(left);
      coverInit_ = cover;
      duplicateProto_ = proto;
    } else if (!isSimpleTarget(left, true)) {
      return fail("invalid assignment target", start);
    }
  } else {
    if (t_.type >= Tok::AndAndAssign) {
      n->op = static_cast<uint8_t>(kLogicalAssign + (static_cast<int>(t_.type) - static_cast<int>(Tok::AndAndAssign)));
    } else {
      n->op = static_cast<uint8_t>(kBinaryAssign + (static_cast<int>(t_.type) - static_cast<int>(Tok::PlusAssign)));
    }
    if (!isSimpleTarget(left, t_.type < Tok::AndAndAssign)) return fail("invalid assignment target", start);
  }
  advance();
  n->a = left;
  const uint32_t pending = coverInit_;
  coverInit_ = UINT32_MAX;
  n->b = assignment(in);
  if (coverInit_ != UINT32_MAX) return fail("invalid shorthand property", coverInit_);
  coverInit_ = pending;
  return done(n);
}

Node* Parser::conditional(bool in) {
  const uint32_t start = t_.pos;
  Node* test = binary(0, in);
  if (!at(Tok::Question)) return test;
  Node* n = node(NodeKind::Conditional, start);
  advance();
  n->a = test;
  n->b = assignment(true);
  expect(Tok::Colon);
  n->c = assignment(in);
  return done(n);
}

int precedence(Tok t) {
  switch (t) {
    case Tok::Coalesce: return 1;
    case Tok::OrOr: return 2;
    case Tok::AndAnd: return 3;
    case Tok::Or: return 4;
    case Tok::Xor: return 5;
    case Tok::And: return 6;
    case Tok::Equal: case Tok::NotEqual: case Tok::StrictEqual: case Tok::StrictNotEqual: return 7;
    case Tok::Less: case Tok::LessEqual: case Tok::Greater: case Tok::GreaterEqual: case Tok::In:
    case Tok::InstanceOf: return 8;
    case Tok::ShiftLeft: case Tok::ShiftRight: case Tok::ShiftRightZero: return 9;
    case Tok::Plus: case Tok::Minus: return 10;
    case Tok::Star: case Tok::Slash: case Tok::Percent: return 11;
    case Tok::Power: return 12;
    default: return 0;
  }
}

Node* Parser::binary(int least, bool in) {
  if (!enter()) return &dummy_;
  const uint32_t start = t_.pos;
  Node* left;
  if (at(Tok::PrivateName)) {
    // #name in object
    left = node(NodeKind::PrivateIn);
    left->atom = t_.atom;
    ref(t_.atom);
    advance();
    if (!at(Tok::In) || !in || least >= 8) return unexpected();
    advance();
    left->a = binary(8, in);
    done(left);
  } else {
    left = unary();
  }
  for (;;) {
    const Tok type = t_.type;
    const int p = precedence(type);
    if (p == 0 || p <= least || (type == Tok::In && !in)) return left;
    Node* n = node(NodeKind::Binary, start);
    if (type == Tok::Power) {
      const bool isUnary = left->kind == NodeKind::Unary || left->kind == NodeKind::Typeof ||
                           left->kind == NodeKind::Delete || left->kind == NodeKind::Await;
      if (isUnary && !left->has(kParenthesised) && left->pos == start) {
        return fail("a unary operator before ** needs parentheses");
      }
    }
    advance();
    n->a = left;
    // To the right for **, otherwise to the left.
    n->b = binary(type == Tok::Power ? p - 1 : p, in);
    if (p <= 3) {
      n->kind = NodeKind::Logical;
      n->op = static_cast<uint8_t>(type == Tok::AndAnd ? LogicalOp::And : type == Tok::OrOr ? LogicalOp::Or : LogicalOp::Coalesce);
      const auto mixes = [&](const Node* x) {
        return x->kind == NodeKind::Logical && !x->has(kParenthesised) &&
               (x->op == static_cast<uint8_t>(LogicalOp::Coalesce)) != (n->op == static_cast<uint8_t>(LogicalOp::Coalesce));
      };
      if (mixes(n->a) || mixes(n->b)) return fail("?? cannot be mixed with && and || without parentheses", n->pos);
    } else if (p == 7 || p == 8) {
      n->kind = NodeKind::Compare;
      n->op = static_cast<uint8_t>(static_cast<int>(type) - static_cast<int>(Tok::Equal));
    } else {
      n->op = static_cast<uint8_t>(static_cast<int>(type) - static_cast<int>(Tok::Plus));
    }
    left = done(n);
  }
}

Node* Parser::unary() {
  if (!enter()) return &dummy_;
  Node* n = node(NodeKind::Unary);
  switch (t_.type) {
    case Tok::Minus: n->op = static_cast<uint8_t>(UnaryOp::Minus); break;
    case Tok::Plus: n->op = static_cast<uint8_t>(UnaryOp::Plus); break;
    case Tok::Not: n->op = static_cast<uint8_t>(UnaryOp::Not); break;
    case Tok::Tilde: n->op = static_cast<uint8_t>(UnaryOp::BitNot); break;
    case Tok::Void: n->op = static_cast<uint8_t>(UnaryOp::Void); break;
    case Tok::Typeof: n->kind = NodeKind::Typeof; break;
    case Tok::Delete: n->kind = NodeKind::Delete; break;
    case Tok::Increment:
    case Tok::Decrement:
      n->kind = NodeKind::Update;
      n->op = at(Tok::Decrement);
      n->flags = kPrefix;
      advance();
      n->a = unary();
      if (ok() && !isSimpleTarget(n->a, true)) return fail("invalid operand of an increment", n->a->pos);
      return done(n);
    case Tok::Identifier:
      if (atWord(n_.await) && state_.await == Word::Keyword) {
        if (state_.isInParams) return fail("'await' is not allowed in parameters");
        if (state_.fn->kind == FunctionKind::Program) p_.hasTopLevelAwait = true;
        n->kind = NodeKind::Await;
        break;
      }
      return postfix();
    default: return postfix();
  }
  advance();
  n->a = unary();
  if (n->kind == NodeKind::Delete && ok()) {
    if (state_.isStrict && n->a->kind == NodeKind::Identifier) return fail("cannot delete a variable in strict code", n->pos);
    const Node* last = n->a->kind == NodeKind::OptionalChain ? n->a->a : n->a;
    if (last->kind == NodeKind::PrivateMember) return fail("cannot delete a private member", n->pos);
  }
  return done(n);
}

Node* Parser::postfix() {
  Node* n = leftHandSide();
  if ((!at(Tok::Increment) && !at(Tok::Decrement)) || t_.hasNewlineBefore) return n;
  if (!isSimpleTarget(n, true)) return fail("invalid operand of an increment", n->pos);
  Node* update = node(NodeKind::Update, n->pos);
  update->op = at(Tok::Decrement);
  update->a = n;
  advance();
  return done(update);
}

void Parser::arguments(Node* call) {
  expect(Tok::LeftParen);
  std::vector<Node*> items;
  while (ok() && !at(Tok::RightParen)) {
    if (at(Tok::Ellipsis)) {
      Node* spread = node(NodeKind::Spread);
      advance();
      spread->a = assignment();
      items.push_back(done(spread));
    } else {
      items.push_back(assignment());
    }
    if (!at(Tok::RightParen)) expect(Tok::Comma);
  }
  expect(Tok::RightParen);
  setList(call, items);
}

Node* Parser::leftHandSide() {
  const uint32_t start = t_.pos;
  Node* base = nullptr;
  if (at(Tok::New)) {
    base = newExpression();
  } else if (at(Tok::Super)) {
    base = superExpression();
  } else if (at(Tok::Import)) {
    base = importExpression();
  } else {
    base = primary();
    if (base->kind == NodeKind::Function && base->fn->isArrow() && !base->has(kParenthesised)) return base;
  }
  base->pos = base->has(kParenthesised) ? base->pos : start;
  return memberTail(base, true);
}

Node* Parser::memberTail(Node* base, bool allowCalls) {
  const uint32_t start = base->pos;
  bool isChain = false;
  while (ok()) {
    Node* n = node(NodeKind::Member, start);
    bool isOptional = false;
    if (at(Tok::QuestionDot)) {
      if (!allowCalls) return unexpected();
      advance();
      isChain = isOptional = true;
      if (at(Tok::Template)) return unexpected();
    }
    if (at(Tok::LeftBracket)) {
      advance();
      n->kind = NodeKind::Index;
      n->a = base;
      n->b = expression();
      expect(Tok::RightBracket);
    } else if (at(Tok::LeftParen)) {
      if (!allowCalls) break;
      n->kind = NodeKind::Call;
      n->a = base;
      if (base->kind == NodeKind::Identifier && base->atom == n_.eval.string() && !isOptional) {
        n->flags |= kDirectEval;
        for (Scope* s = scope_; s; s = s->parent) s->isDynamic = true;
        if (!state_.isStrict) {
          Scope* s = scope_;
          while (!s->hasVars()) s = s->parent;
          s->hasSloppyEval = true;
        }
        if (state_.isStrict) n->flags |= kStrictCode;
      }
      arguments(n);
    } else if (at(Tok::Dot) || isOptional) {
      if (!isOptional) advance();
      n->a = base;
      n->atom = t_.atom;
      if (at(Tok::PrivateName)) {
        n->kind = NodeKind::PrivateMember;
        ref(t_.atom);
      } else if (!atName()) {
        return unexpected();
      }
      advance();
    } else if (at(Tok::Template)) {
      if (isChain) return fail("a template is not allowed in an optional chain");
      n->kind = NodeKind::TaggedTemplate;
      n->a = base;
      n->b = templateLiteral(true);
    } else {
      break;
    }
    if (isOptional) n->flags |= kOptional;
    base = done(n);
  }
  if (!isChain) return base;
  Node* chain = node(NodeKind::OptionalChain, start);
  chain->a = base;
  return done(chain);
}

Node* Parser::newExpression() {
  if (!enter()) return &dummy_;
  Node* n = node(NodeKind::New);
  advance();
  if (at(Tok::Dot)) {
    advance();
    if (!atWord(n_.target)) return unexpected();
    if (!state_.allowNewTarget) return fail("'new.target' is not allowed here", n->pos);
    advance();
    n->kind = NodeKind::NewTarget;
    ref(n_.newTarget.string());
    return done(n);
  }
  Node* callee = nullptr;
  if (at(Tok::New)) {
    callee = newExpression();
  } else if (at(Tok::Super)) {
    callee = superExpression();
    if (callee->kind == NodeKind::SuperCall) return fail("'super' cannot be constructed", n->pos);
  } else if (at(Tok::Import)) {
    callee = importExpression();
    if (callee->kind == NodeKind::ImportCall) return fail("import() cannot be constructed", n->pos);
  } else {
    callee = primary();
  }
  n->a = memberTail(callee, false);
  if (at(Tok::QuestionDot)) return unexpected();
  if (at(Tok::LeftParen)) arguments(n);
  return done(n);
}

Node* Parser::importExpression() {
  Node* n = node(NodeKind::ImportCall);
  advance();
  if (eat(Tok::Dot)) {
    if (!atWord(n_.meta) || p_.kind != ProgramKind::Module) return unexpected();
    advance();
    n->kind = NodeKind::ImportMeta;
    return done(n);
  }
  expect(Tok::LeftParen);
  n->a = assignment();
  if (eat(Tok::Comma) && !at(Tok::RightParen)) {
    n->b = assignment();
    eat(Tok::Comma);
  }
  expect(Tok::RightParen);
  return done(n);
}

Node* Parser::superExpression() {
  Node* n = node(NodeKind::SuperMember);
  advance();
  ref(n_.this_.string());
  if (at(Tok::LeftParen)) {
    if (!state_.allowSuperCall) return fail("'super' is not allowed here", n->pos);
    n->kind = NodeKind::SuperCall;
    ref(hidden("%func"));
    ref(n_.newTarget.string());
    arguments(n);
    return done(n);
  }
  if (!state_.allowSuperProperty) return fail("'super' is not allowed here", n->pos);
  ref(hidden("%home"));
  if (eat(Tok::LeftBracket)) {
    n->kind = NodeKind::SuperIndex;
    n->b = expression();
    expect(Tok::RightBracket);
    return done(n);
  }
  expect(Tok::Dot);
  if (!atName()) return unexpected();
  n->atom = t_.atom;
  advance();
  return done(n);
}

Node* Parser::templateLiteral(bool isTagged) {
  Node* n = node(NodeKind::Template);
  std::vector<Node*> parts;
  for (;;) {
    Node* text = node(NodeKind::String);
    text->atom = t_.atom;
    text->atom2 = t_.raw;
    parts.push_back(text);
    if (!t_.atom && !isTagged) return fail("invalid escape in a template");
    if (t_.isTemplateEnd) break;
    advance();
    parts.push_back(expression());
    if (!at(Tok::RightBrace)) return unexpected();
    t_ = lexer_.templateRest(t_);
    if (!at(Tok::Template)) return unexpected();
  }
  advance();
  setList(n, parts);
  return done(n);
}

Node* Parser::regExp() {
  Node* n = node(NodeKind::RegExp);
  t_ = lexer_.regExp(t_);
  if (at(Tok::Invalid)) return unexpected();
  n->atom = t_.atom;
  n->atom2 = t_.raw;
  std::string problem;
  if (!regexp::check(n->atom->chars(), n->atom2->chars(), problem)) return fail("invalid regular expression: " + problem);
  advance();
  return done(n);
}

Node* Parser::arrayLiteral() {
  Node* n = node(NodeKind::Array);
  advance();
  std::vector<Node*> items;
  while (ok() && !at(Tok::RightBracket)) {
    if (at(Tok::Comma)) {
      items.push_back(node(NodeKind::Hole));
      advance();
      continue;
    }
    if (at(Tok::Ellipsis)) {
      Node* spread = node(NodeKind::Spread);
      advance();
      spread->a = assignment();
      items.push_back(done(spread));
      // A pattern has no comma behind the rest.
      if (at(Tok::Comma)) spread->flags |= kDefaultClause;
    } else {
      items.push_back(assignment());
    }
    if (!at(Tok::RightBracket)) expect(Tok::Comma);
  }
  expect(Tok::RightBracket);
  setList(n, items);
  return done(n);
}

Node* Parser::propertyName(bool* isComputed) {
  Node* n = node(NodeKind::String);
  *isComputed = false;
  if (at(Tok::LeftBracket)) {
    advance();
    *isComputed = true;
    const bool before = state_.isInParams;
    n = value();
    state_.isInParams = before;
    expect(Tok::RightBracket);
    return n;
  }
  if (at(Tok::Number)) {
    if (t_.isLegacyOctal && state_.isStrict) return fail("octal numbers are not allowed in strict code");
    n->atom = lexer_.atom(Chars(std::string_view(numberToString(t_.number))));
  } else if (at(Tok::BigInt)) {
    const BigInt* b = BigInt::fromString(vm_, t_.atom->chars());
    n->atom = lexer_.atom(Chars(std::string_view(b ? b->toString() : "")));
  } else if (at(Tok::String)) {
    if (t_.isLegacyOctal && state_.isStrict) return fail("octal escapes are not allowed in strict code");
    n->atom = t_.atom;
  } else if (atName()) {
    n->atom = t_.atom;
  } else {
    return unexpected();
  }
  advance();
  return done(n);
}

Node* Parser::objectLiteral() {
  Node* n = node(NodeKind::Object);
  advance();
  std::vector<Node*> items;
  bool hasProto = false;
  while (ok() && !at(Tok::RightBrace)) {
    Node* item = node(NodeKind::Property);
    if (at(Tok::Ellipsis)) {
      item->kind = NodeKind::Spread;
      advance();
      item->a = assignment();
      items.push_back(done(item));
      if (at(Tok::Comma) && peek().type == Tok::RightBrace) item->flags |= kDefaultClause;
      if (!at(Tok::RightBrace)) expect(Tok::Comma);
      continue;
    }
    const uint32_t start = t_.pos;
    bool isAsync = false, isGenerator = false;
    FunctionKind kind = FunctionKind::Method;
    const auto endsName = [](const Token& t) {
      return t.type == Tok::Comma || t.type == Tok::RightBrace || t.type == Tok::Colon || t.type == Tok::LeftParen ||
             t.type == Tok::Assign || t.type == Tok::End;
    };
    if (atWord(n_.async)) {
      const Token next = peek();
      if (!endsName(next)) {
        if (next.hasNewlineBefore) return unexpected();
        advance();
        isAsync = true;
      }
    }
    if (at(Tok::Star)) {
      advance();
      isGenerator = true;
    } else if (!isAsync && (atWord(n_.get) || atWord(n_.set)) && !endsName(peek())) {
      kind = atWord(n_.get) ? FunctionKind::Getter : FunctionKind::Setter;
      item->flags |= kind == FunctionKind::Getter ? kGetter : kSetter;
      advance();
    }
    const Token first = t_;
    bool isComputed = false;
    item->a = propertyName(&isComputed);
    if (isComputed) item->flags |= kComputed;
    if (isAsync || isGenerator || kind != FunctionKind::Method || at(Tok::LeftParen)) {
      item->flags |= kMethod;
      item->b = method(kind, isAsync, isGenerator, start);
      if (!isComputed && ok()) item->b->fn->name = item->a->atom;
    } else if (eat(Tok::Colon)) {
      item->b = assignment();
      if (!isComputed && item->a->atom == n_.__proto__.string()) {
        if (hasProto) duplicateProto_ = std::min(duplicateProto_, item->pos);
        hasProto = true;
      }
    } else {
      if (first.type != Tok::Identifier) return unexpected();
      item->flags |= kShorthand;
      item->b = identifier(first);
      if (at(Tok::Assign)) {
        if (coverInit_ == UINT32_MAX) coverInit_ = t_.pos;
        const uint32_t cover = coverInit_;
        Node* assign = node(NodeKind::Assign, first.pos);
        assign->flags |= kShorthand;
        advance();
        assign->a = item->b;
        assign->b = assignment();
        coverInit_ = cover;
        item->b = done(assign);
      }
    }
    items.push_back(done(item));
    if (!at(Tok::RightBrace)) expect(Tok::Comma);
  }
  expect(Tok::RightBrace);
  setList(n, items);
  return done(n);
}

Node* Parser::primary() {
  if (!enter()) return &dummy_;
  Node* n = node(NodeKind::Null);
  switch (t_.type) {
    case Tok::Identifier: {
      if (atWord(n_.async)) {
        const Token next = peek();
        if (next.type == Tok::Function && !next.hasNewlineBefore) {
          advance();
          return functionExpression(true, n->pos);
        }
      }
      n = identifier(t_);
      advance();
      return n;
    }
    case Tok::Number:
      if (t_.isLegacyOctal && state_.isStrict) return fail("octal numbers are not allowed in strict code");
      n->kind = NodeKind::Number;
      n->number = t_.number;
      break;
    case Tok::BigInt:
      n->kind = NodeKind::BigInt;
      n->atom = t_.atom;
      break;
    case Tok::String:
      if (t_.isLegacyOctal && state_.isStrict) return fail("octal escapes are not allowed in strict code");
      n->kind = NodeKind::String;
      n->atom = t_.atom;
      break;
    case Tok::Null: break;
    case Tok::True: n->kind = NodeKind::True; break;
    case Tok::False: n->kind = NodeKind::False; break;
    case Tok::This:
      n->kind = NodeKind::This;
      ref(n_.this_.string());
      break;
    case Tok::LeftParen: {
      advance();
      n = expression();
      expect(Tok::RightParen);
      n->flags |= kParenthesised;
      return n;
    }
    case Tok::LeftBracket: return arrayLiteral();
    case Tok::LeftBrace: return objectLiteral();
    case Tok::Function: return functionExpression(false, t_.pos);
    case Tok::Class: return classExpression();
    case Tok::Template: return templateLiteral(false);
    case Tok::Slash:
    case Tok::SlashAssign: return regExp();
    default: return unexpected();
  }
  advance();
  return done(n);
}

// ---- Functions ----

void Parser::startFunction(FunctionNode* fn, State& outer) {
  outer = std::move(state_);
  state_ = State{};
  state_.fn = fn;
  state_.isStrict = outer.isStrict;
  state_.allowReturn = true;
  if (fn->isArrow()) {
    state_.allowNewTarget = outer.allowNewTarget;
    state_.allowSuperProperty = outer.allowSuperProperty;
    state_.allowSuperCall = outer.allowSuperCall;
    state_.forbidArguments = outer.forbidArguments;
    // Its parameters belong to what is around it.
    state_.yield = outer.yield;
    state_.await = fn->isAsync ? Word::Keyword : outer.await;
  } else {
    state_.allowNewTarget = true;
    state_.allowSuperProperty = fn->kind != FunctionKind::Normal;
    state_.allowSuperCall = fn->kind == FunctionKind::DerivedConstructor;
    state_.yield = fn->isGenerator ? Word::Keyword : Word::Name;
    state_.await = fn->isAsync ? Word::Keyword : Word::Name;
  }
  fn->scope = pushScope(ScopeKind::Function);
}

void Parser::parameter(FunctionNode* fn, std::vector<Node*>& params) {
  if (at(Tok::Ellipsis)) {
    Node* rest = node(NodeKind::Spread);
    advance();
    rest->a = bindingTarget(Binding::Parameter);
    if (rest->a->kind != NodeKind::Identifier) fn->hasParamExpressions = true;
    setInitialised(rest->a, end_);
    fn->hasSimpleParams = false;
    params.push_back(done(rest));
    return;
  }
  Node* p = bindingElement(Binding::Parameter);
  if (p->kind != NodeKind::Identifier) {
    fn->hasSimpleParams = false;
    fn->hasParamExpressions = true;
  }
  if (p->kind != NodeKind::Assign && fn->length == params.size()) ++fn->length;
  setInitialised(p, end_);
  params.push_back(p);
}

void Parser::parameters(FunctionNode* fn) {
  state_.isInParams = true;
  duplicateParameter_ = UINT32_MAX;
  std::vector<Node*> params;
  expect(Tok::LeftParen);
  while (ok() && !at(Tok::RightParen)) {
    const bool isRest = at(Tok::Ellipsis);
    parameter(fn, params);
    if (isRest || !at(Tok::Comma)) break;
    advance();
  }
  expect(Tok::RightParen);
  state_.isInParams = false;
  fn->params = p_.list(params);
  fn->paramCount = static_cast<uint32_t>(params.size());
  if (fn->kind == FunctionKind::Getter && !params.empty()) fail("a getter has no parameters");
  if (fn->kind == FunctionKind::Setter && (params.size() != 1 || params[0]->kind == NodeKind::Spread)) {
    fail("a setter has one parameter");
  }
}

void Parser::functionBody(FunctionNode* fn, bool in) {
  const uint32_t duplicate = duplicateParameter_;
  if (fn->isArrow()) {
    state_.yield = state_.isStrict ? Word::Forbidden : Word::Name;
    if (!fn->isAsync) state_.await = p_.kind == ProgramKind::Module ? Word::Forbidden : Word::Name;
  }
  if (fn->hasParamExpressions) fn->bodyScope = pushScope(ScopeKind::Body);
  if (fn->isArrow() && !at(Tok::LeftBrace)) {
    fn->isExpressionBody = true;
    fn->body = assignment(in);
  } else {
    Node* n = node(NodeKind::Block);
    expect(Tok::LeftBrace);
    std::vector<Node*> items;
    fn->hasUseStrict = directives(items);
    if (fn->hasUseStrict) {
      fn->scope->isStrict = true;
      if (!fn->hasSimpleParams) fail("\"use strict\" is not allowed in a function with such parameters", n->pos);
      // What was fine before the first line is not any more.
      for (const Variable& v : fn->scope->vars) {
        if (v.kind != VarKind::Parameter) continue;
        if (isStrictReserved(v.name) || v.name == n_.eval.string() || v.name == n_.arguments.string()) {
          fail("invalid name of a parameter in strict code", n->pos);
        }
      }
    }
    statements(items, Tok::RightBrace);
    setList(n, items);
    end_ = t_.end;
    fn->body = done(n);
  }
  if (duplicate != UINT32_MAX && (state_.isStrict || !fn->hasSimpleParams || fn->isArrow() || fn->kind != FunctionKind::Normal)) {
    fail("two parameters have the same name", duplicate);
  }
}

void Parser::finishFunction(FunctionNode* fn, const State& outer, String* expressionName) {
  fn->isStrict = state_.isStrict;
  if (ok()) {
    hoistBlockFunctions(fn);
    if (expressionName && !fn->scope->find(expressionName)) add(fn->scope, expressionName, VarKind::FunctionName);
  }
  if (fn->bodyScope) popScope();
  popScope();
  state_ = outer;
  // The brace is read with the rules of what is around the function.
  if (!fn->isExpressionBody) {
    expect(Tok::RightBrace);
  }
  fn->end = end_;
}

// From the parameters on.
Node* Parser::method(FunctionKind kind, bool isAsync, bool isGenerator, uint32_t pos) {
  Node* n = node(NodeKind::Function, pos);
  FunctionNode* fn = n->fn = p_.function();
  if (!enter()) return n;
  fn->kind = kind;
  fn->isAsync = isAsync;
  fn->isGenerator = isGenerator;
  fn->pos = pos;
  State outer;
  startFunction(fn, outer);
  parameters(fn);
  functionBody(fn);
  finishFunction(fn, outer);
  return done(n);
}

Node* Parser::functionExpression(bool isAsync, uint32_t pos) {
  Node* n = node(NodeKind::Function, pos);
  advance();
  const bool isGenerator = eat(Tok::Star);
  FunctionNode* fn = n->fn = p_.function();
  fn->isAsync = isAsync;
  fn->isGenerator = isGenerator;
  fn->pos = pos;
  State outer;
  startFunction(fn, outer);
  Token name;
  if (at(Tok::Identifier)) {
    name = t_;
    if (!checkBinding(t_)) return n;
    fn->name = t_.atom;
    advance();
  }
  parameters(fn);
  functionBody(fn);
  if (fn->name && state_.isStrict && !outer.isStrict) checkBinding(name);
  finishFunction(fn, outer, fn->name);
  return done(n);
}

Node* Parser::tryArrow(bool in, bool isAsync) {
  const uint32_t start = t_.pos;
  if (notArrows_.contains(start)) return nullptr;
  const Snapshot before = save();
  Node* n = node(NodeKind::Function, start);
  FunctionNode* fn = n->fn = p_.function();
  fn->kind = FunctionKind::Arrow;
  fn->isAsync = isAsync;
  fn->pos = start;
  State outer;
  const uint32_t cover = coverInit_, proto = duplicateProto_;
  startFunction(fn, outer);
  const bool isInParams = outer.isInParams;
  if (isAsync) advance();
  if (at(Tok::LeftParen)) {
    parameters(fn);
  } else {
    duplicateParameter_ = UINT32_MAX;
    std::vector<Node*> params;
    params.push_back(bindingTarget(Binding::Parameter));
    setInitialised(params[0], 0);
    fn->params = p_.list(params);
    fn->paramCount = fn->length = 1;
  }
  if (!ok() || !at(Tok::Arrow) || t_.hasNewlineBefore) {
    popScope();
    state_ = std::move(outer);
    restore(before);
    coverInit_ = cover;
    duplicateProto_ = proto;
    notArrows_.insert(start);
    return nullptr;
  }
  advance();
  coverInit_ = duplicateProto_ = UINT32_MAX;
  functionBody(fn, in);
  if (coverInit_ != UINT32_MAX) fail("invalid shorthand property", coverInit_);
  if (duplicateProto_ != UINT32_MAX) fail("__proto__ is there twice", duplicateProto_);
  coverInit_ = cover;
  duplicateProto_ = proto;
  finishFunction(fn, outer);
  state_.isInParams = isInParams;
  return done(n);
}

// ---- Classes ----

Node* Parser::classExpression() {
  const uint32_t start = t_.pos;
  advance();
  String* name = nullptr;
  if (at(Tok::Identifier)) {
    const bool before = state_.isStrict;
    state_.isStrict = true;
    if (!checkBinding(t_)) return &dummy_;
    state_.isStrict = before;
    name = t_.atom;
    advance();
  }
  return classBody(name, start);
}

Node* Parser::classBody(String* name, uint32_t pos) {
  Node* n = node(NodeKind::Class, pos);
  n->atom = name;
  const bool wasStrict = state_.isStrict;
  state_.isStrict = true;
  n->scope = pushScope(ScopeKind::Class);
  if (name) declareLexical(name, VarKind::Class, pos);
  if (eat(Tok::Extends)) {
    n->a = node(NodeKind::Heritage);
    n->a->scope = pushScope(ScopeKind::Block);
    n->a->scope->isHeritage = true;
    n->a->a = leftHandSide();
    popScope();
  }
  expect(Tok::LeftBrace);

  // The fields are set by functions of their own, one for instances and one for
  // the class itself. Their code runs with `this` as in a method.
  FunctionNode* inits[2] = {};
  std::vector<Node*> fields[2];
  const auto within = [&](bool isStatic, auto f) {
    FunctionNode*& fn = inits[isStatic];
    State outer;
    if (!fn) {
      fn = p_.function();
      fn->kind = FunctionKind::FieldInit;
      fn->isStrict = true;
      fn->pos = fn->end = pos;
      startFunction(fn, outer);
    } else {
      Scope* const scope = fn->scope;
      startFunction(fn, outer);
      // Again the one from before.
      scope_->parent->children.pop_back();
      fn->scope = scope_ = scope;
    }
    state_.allowReturn = false;
    state_.forbidArguments = true;
    f();
    popScope();
    state_ = std::move(outer);
  };

  std::vector<Node*> elements;
  Node* constructor = nullptr;
  while (ok() && !at(Tok::RightBrace)) {
    if (eat(Tok::Semicolon)) continue;
    uint32_t start = t_.pos;
    const auto endsName = [](const Token& t) {
      return t.type == Tok::LeftParen || t.type == Tok::Assign || t.type == Tok::Semicolon || t.type == Tok::RightBrace || t.type == Tok::End;
    };
    Node* e = node(NodeKind::Field);
    bool isAsync = false, isGenerator = false;
    FunctionKind kind = FunctionKind::Method;
    if (atWord(n_.static_) && !endsName(peek())) {
      advance();
      e->flags |= kStatic;
      if (at(Tok::LeftBrace)) {
        e->kind = NodeKind::StaticBlock;
        within(true, [&] {
          e->scope = pushScope(ScopeKind::StaticBlock);
          state_.await = Word::Forbidden;
          expect(Tok::LeftBrace);
          std::vector<Node*> items;
          statements(items, Tok::RightBrace);
          setList(e, items);
          if (ok()) hoistBlockFunctions(state_.fn);
          state_.fn->blockFunctions.clear();
          popScope();
        });
        expect(Tok::RightBrace);
        fields[1].push_back(done(e));
        continue;
      }
      start = t_.pos;
    }
    if (atWord(n_.async)) {
      const Token next = peek();
      if (!endsName(next) && !next.hasNewlineBefore) {
        advance();
        isAsync = true;
      }
    }
    if (at(Tok::Star)) {
      advance();
      isGenerator = true;
    } else if (!isAsync && (atWord(n_.get) || atWord(n_.set))) {
      const Token next = peek();
      if (!endsName(next) && next.type != Tok::Star) {
        kind = atWord(n_.get) ? FunctionKind::Getter : FunctionKind::Setter;
        e->flags |= kind == FunctionKind::Getter ? kGetter : kSetter;
        advance();
      }
    }
    const bool isStatic = e->has(kStatic);
    bool isComputed = false;
    if (at(Tok::PrivateName)) {
      e->flags |= kPrivate;
      e->atom = t_.atom;
      if (t_.atom->chars() == Chars("#constructor")) return fail("a private name cannot be #constructor");
      e->a = node(NodeKind::String);
      e->a->atom = t_.atom;
      advance();
    } else {
      e->a = propertyName(&isComputed);
      if (isComputed) e->flags |= kComputed;
    }
    if (!ok()) return n;
    const bool isPrivate = e->has(kPrivate);
    const bool isNamed = !isComputed && !isPrivate;
    if (isPrivate) {
      const VarKind k = kind == FunctionKind::Getter ? VarKind::PrivateGetter
                        : kind == FunctionKind::Setter ? VarKind::PrivateSetter
                        : at(Tok::LeftParen)           ? VarKind::PrivateMethod
                                                       : VarKind::Private;
      Variable* v = scope_->find(e->atom);
      if (!v) {
        v = add(scope_, e->atom, k);
        v->isStaticPrivate = isStatic;
      } else if (((v->kind == VarKind::PrivateGetter && k == VarKind::PrivateSetter) ||
                  (v->kind == VarKind::PrivateSetter && k == VarKind::PrivateGetter)) &&
                 v->isStaticPrivate == isStatic) {
        v->kind = VarKind::PrivateAccessor;
      } else {
        return fail("the private name is there twice", start);
      }
    }
    if (at(Tok::LeftParen) || isAsync || isGenerator || kind != FunctionKind::Method) {
      e->kind = NodeKind::Property;
      e->flags |= kMethod;
      if (isNamed && !isStatic && e->a->atom == n_.constructor.string()) {
        if (kind != FunctionKind::Method || isAsync || isGenerator) return fail("the constructor cannot be of this kind", start);
        if (constructor) return fail("a class has only one constructor", start);
        constructor = method(n->a ? FunctionKind::DerivedConstructor : FunctionKind::Constructor, false, false, start);
        continue;
      }
      if (isNamed && isStatic && e->a->atom == n_.prototype.string()) return fail("a static method cannot be called 'prototype'", start);
      e->b = method(kind, isAsync, isGenerator, start);
      if (!isComputed && ok()) e->b->fn->name = e->a->atom;
      if (isPrivate && !isStatic) {
        // Installed on each instance, from a variable that has the function.
        e->atom2 = hidden("%method" + std::to_string(hiddenCount_++));
        add(scope_, e->atom2, VarKind::Hidden);
        within(false, [&] {
          ref(e->atom);
          ref(e->atom2);
        });
        // Before all fields.
        fields[0].insert(std::find_if(fields[0].begin(), fields[0].end(), [](const Node* f) { return f->kind == NodeKind::Field; }), e);
      }
      elements.push_back(done(e));
      continue;
    }
    if (isNamed && (e->a->atom == n_.constructor.string() || (isStatic && e->a->atom == n_.prototype.string()))) {
      return fail("a field cannot have this name", start);
    }
    if (isComputed) {
      e->atom2 = hidden("%key" + std::to_string(hiddenCount_++));
      add(scope_, e->atom2, VarKind::Hidden);
      elements.push_back(e);
    }
    const bool hasValue = eat(Tok::Assign);
    within(isStatic, [&] {
      ref(n_.this_.string());
      if (isPrivate) ref(e->atom);
      if (isComputed) ref(e->atom2);
      if (hasValue) e->b = value();
    });
    semicolon();
    fields[isStatic].push_back(done(e));
  }
  expect(Tok::RightBrace);
  n->end = end_;
  if (constructor) {
    n->fn = constructor->fn;
    n->fn->name = nullptr;
  }
  for (int i = 0; i < 2; ++i) {
    if (!inits[i]) continue;
    Node* f = node(NodeKind::Function, pos);
    f->fn = inits[i];
    Node* body = node(NodeKind::Block, pos);
    setList(body, fields[i]);
    inits[i]->body = body;
    (i == 0 ? n->c : n->d) = f;
  }
  setList(n, elements);
  popScope();
  state_.isStrict = wasStrict;
  if (name && ok()) n->scope->find(name)->initPos = end_;
  return n;
}

// ---- Whole programs ----

// Finds out which variables closures use. `free` gets the names that are not
// declared in here, and whether they are used by another function or changed.
bool Parser::resolve(Scope* s, std::unordered_map<String*, uint8_t>& free) {
  if (!vm_.checkStack()) {
    vm_.takeException();
    fail("the code is nested too deeply");
    return false;
  }
  std::unordered_map<String*, uint8_t> used;
  for (String* name : s->refs) used.emplace(name, 0);
  for (String* name : s->assigned) used[name] |= kAssigned;
  for (Scope* child : s->children) {
    std::unordered_map<String*, uint8_t> within;
    if (!resolve(child, child->isHeritage ? within : used)) return false;
    for (const auto& [name, how] : within) (!name->empty() && (*name)[0] == '#' ? free : used)[name] |= how;
    s->isDynamic |= child->isDynamic;
  }
  const bool isFunction = s->kind == ScopeKind::Function;
  const bool isOwnThis = isFunction && !s->function->isArrow();
  String* const names[] = {n_.this_.string(), n_.newTarget.string(), hidden("%home"), hidden("%func"), n_.arguments.string()};
  if (isOwnThis) {
    for (String* name : names) {
      if (name == names[4] && s->function->kind == FunctionKind::FieldInit) continue;
      const Variable* inBody = s->function->bodyScope ? s->function->bodyScope->find(name) : nullptr;
      const bool isForBody = name == names[4] && inBody && inBody->kind == VarKind::Var;
      if (!s->isDynamic && !isForBody && !used.contains(name)) continue;
      if (s->find(name)) continue;
      const bool isThis = name == names[0];
      Variable* v = add(s, name, isThis ? VarKind::This : name == names[4] ? VarKind::Var : VarKind::Hidden);
      if (isThis && s->function->kind == FunctionKind::DerivedConstructor) {
        v->hasTdz = true;
        v->initPos = UINT32_MAX;
      }
      if (name == names[4] && !s->isStrict) v->isReassigned = true;
    }
  }
  if (s->isDynamic || s->kind == ScopeKind::Module) {
    for (Variable& v : s->vars) v.isCaptured = true;
  }
  for (const auto& [name, how] : used) {
    if (Variable* v = s->find(name)) {
      v->isCaptured |= (how & kCrossed) != 0;
      v->isReassigned |= (how & kAssigned) != 0;
    } else {
      free[name] |= static_cast<uint8_t>(how | (isFunction ? kCrossed : 0));
    }
  }
  // Changes to the arguments object change the parameters, and the other way.
  if (isOwnThis && !s->function->isStrict && s->function->hasSimpleParams) {
    const Variable* arguments = s->find(names[4]);
    if (arguments && arguments->kind == VarKind::Var && used.contains(names[4])) {
      for (Variable& v : s->vars) v.isCaptured |= v.kind == VarKind::Parameter;
    }
  }
  return true;
}

bool Parser::finishProgram() {
  if (!ok()) return false;
  for (const auto& [name, pos] : exportedLocals_) {
    if (!scope_->find(name)) fail("'" + name->toUtf8() + "' is not declared", pos);
  }
  std::unordered_map<String*, uint8_t> free;
  if (!ok() || !resolve(p_.main->scope, free)) return false;
  for (const auto& [name, how] : free) {
    if (name->empty() || (*name)[0] != '#') continue;
    const auto& known = p_.context.privateNames;
    if (std::find(known.begin(), known.end(), name) == known.end()) {
      errorAt_ = 0;
      fail("the private name " + name->toUtf8() + " is not declared", 0);
      return false;
    }
  }
  return true;
}

bool Parser::parse() {
  FunctionNode* fn = p_.main = p_.function();
  fn->kind = FunctionKind::Program;
  fn->end = static_cast<uint32_t>(source_.size());
  state_.fn = fn;
  const bool isModule = p_.kind == ProgramKind::Module;
  state_.isStrict = isModule || p_.context.isStrict;
  state_.await = isModule ? Word::Keyword : Word::Name;
  state_.allowNewTarget = p_.context.allowNewTarget;
  state_.allowSuperProperty = p_.context.allowSuperProperty;
  state_.allowSuperCall = p_.context.allowSuperCall;
  state_.forbidArguments = p_.context.forbidArguments;
  fn->scope = pushScope(isModule ? ScopeKind::Module : p_.kind == ProgramKind::Eval ? ScopeKind::Eval : ScopeKind::Script);
  if (isModule) state_.fn->isAsync = true;
  advance();
  Node* body = node(NodeKind::Block);
  std::vector<Node*> items;
  directives(items);
  statements(items, Tok::End);
  if (!ok()) return false;
  hoistBlockFunctions(fn);
  setList(body, items);
  fn->body = done(body);
  fn->isStrict = state_.isStrict;
  fn->isAsync = isModule && p_.hasTopLevelAwait;
  return finishProgram();
}

bool Parser::checkParameters(bool isAsync, bool isGenerator) {
  // Ends where the text ends: a comment or a brace must not swallow the rest.
  FunctionNode* fn = p_.function();
  fn->isAsync = isAsync;
  fn->isGenerator = isGenerator;
  p_.main = p_.function();
  p_.main->scope = pushScope(ScopeKind::Script);
  State outer;
  startFunction(fn, outer);
  advance();
  state_.isInParams = true;
  std::vector<Node*> params;
  while (ok() && !at(Tok::End)) {
    const bool isRest = at(Tok::Ellipsis);
    parameter(fn, params);
    if (isRest || !at(Tok::Comma)) break;
    advance();
  }
  if (!at(Tok::End)) unexpected();
  return ok();
}

bool Parser::checkBody(bool isAsync, bool isGenerator) {
  FunctionNode* fn = p_.function();
  fn->isAsync = isAsync;
  fn->isGenerator = isGenerator;
  p_.main = p_.function();
  p_.main->scope = pushScope(ScopeKind::Script);
  State outer;
  startFunction(fn, outer);
  advance();
  std::vector<Node*> items;
  directives(items);
  statements(items, Tok::End);
  return ok();
}

bool Parser::parseOnlyFunction(bool isAsync, bool isGenerator) {
  FunctionNode* fn = p_.main = p_.function();
  fn->kind = FunctionKind::Program;
  fn->end = static_cast<uint32_t>(source_.size());
  state_.fn = fn;
  fn->scope = pushScope(ScopeKind::Eval);
  advance();
  if (isAsync) advance();
  Node* body = node(NodeKind::Block);
  Node* statement = node(NodeKind::Expression);
  // Not a function expression with a name: the name is not visible within.
  advance();
  if (isGenerator) advance();
  String* name = t_.atom;
  advance();
  statement->a = method(FunctionKind::Normal, isAsync, isGenerator, 0);
  if (!at(Tok::End)) unexpected();
  if (!ok()) return false;
  statement->a->fn->name = name;
  setList(body, {statement});
  fn->body = done(body);
  return finishProgram();
}

ParseError Parser::error() const {
  ParseError e{message_, 1, 1};
  const auto end = std::min<size_t>(errorAt_, source_.size());
  for (size_t i = 0; i < end; ++i) {
    const char16_t c = source_[i];
    const bool isEnd = c == '\n' || c == 0x2028 || c == 0x2029 || (c == '\r' && !(i + 1 < source_.size() && source_[i + 1] == '\n'));
    if (isEnd) {
      ++e.line;
      e.column = 1;
    } else {
      ++e.column;
    }
  }
  return e;
}

}  // namespace

std::unique_ptr<Program> parseProgram(VM& vm, std::u16string_view source, ProgramKind kind,
                                      const EvalContext& context, ParseError& error) {
  auto program = std::make_unique<Program>(vm);
  program->kind = kind;
  program->context = context;
  Parser parser(vm, *program, source);
  if (parser.parse()) return program;
  error = parser.error();
  return nullptr;
}

std::unique_ptr<Program> parseFunction(VM& vm, std::u16string_view source, std::u16string_view parameters,
                                       std::u16string_view body, bool isAsync, bool isGenerator, ParseError& error) {
  const auto check = [&](std::u16string_view text, auto f) {
    Program scratch(vm);
    Parser parser(vm, scratch, text);
    if ((parser.*f)(isAsync, isGenerator)) return true;
    error = parser.error();
    return false;
  };
  if (!check(parameters, &Parser::checkParameters) || !check(body, &Parser::checkBody)) return nullptr;
  auto program = std::make_unique<Program>(vm);
  program->kind = ProgramKind::Eval;
  Parser parser(vm, *program, source);
  if (parser.parseOnlyFunction(isAsync, isGenerator)) return program;
  error = parser.error();
  return nullptr;
}

}  // namespace twb::js
