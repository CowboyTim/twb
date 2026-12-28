#pragma once

#include <functional>
#include <string>
#include <string_view>
#include <vector>

#include "js/builtins/builtins.h"
#include "js/bytecode.h"

namespace twb::js {

class ModuleNamespace;

// A module, from its text or, for others, with a fixed default export.
class Module final : public Cell {
 public:
  enum class Status : uint8_t { New, Unlinked, Linking, Linked, Evaluating, EvaluatingAsync, Evaluated };

  Module() : Cell(CellKind::Other) {}
  void trace(Tracer& t) override;

  // Null after a syntax error, which is thrown.
  static Module* parse(VM& vm, std::u16string source, const std::string& name);
  static Module* fromValue(VM& vm, Value defaultExport, const std::string& name);  // as for JSON

  // All of `requested` have to be there by then, and those of theirs.
  bool link(VM& vm);
  PromiseObject* evaluate(VM& vm);
  bool hasTopLevelAwait() const { return hasAwait_; }
  ModuleNamespace* nameSpace(VM& vm);

  struct Resolution {
    enum Kind : uint8_t { NotFound, Ambiguous, Found } kind = NotFound;
    Module* module = nullptr;
    int slot = -1;  // -1: its namespace
  };
  Resolution resolve(String* name);
  std::vector<String*> exportedNames();

  std::string name;
  Realm* realm = nullptr;
  std::vector<ModuleRequest> requests;
  std::vector<Module*> requested;  // the same order; filled in by the host
  Object* meta = nullptr;
  Environment* environment = nullptr;

 private:
  friend class Evaluation;
  using Seen = std::vector<std::pair<Module*, String*>>;
  Resolution resolveIn(String* exportName, Seen& seen);
  void namesIn(std::vector<Module*>& seen, std::vector<String*>& out);
  bool linkIn(VM& vm, std::vector<Module*>& stack, uint32_t& index);
  bool initialise(VM& vm);
  bool evaluateIn(VM& vm, std::vector<Module*>& stack, uint32_t& index);
  void executeAsync(VM& vm);
  static void finishedAsync(VM& vm, Module* m);
  static void failedAsync(VM& vm, Module* m, Value error);
  static void gatherAvailable(Module* m, std::vector<Module*>& out);

  Status status_ = Status::New;
  std::vector<ImportEntry> imports_;
  std::vector<ExportEntry> exports_;
  std::vector<int> importSlots_;
  std::unordered_map<String*, int> slots_;
  CodeBlock *code_ = nullptr, *setup_ = nullptr;
  ScopeInfo* info_ = nullptr;
  ModuleNamespace* namespace_ = nullptr;
  uint32_t index_ = 0, ancestor_ = 0;
  bool hasAwait_ = false, hasError_ = false;
  Value error_;
  Module* cycleRoot_ = nullptr;
  PromiseObject* promise_ = nullptr;
  uint32_t pending_ = 0, asyncOrder_ = 0;
  bool isAsync_ = false;
  std::vector<Module*> parents_;
};

// Where an imported variable really is.
class ImportReference final : public Cell {
 public:
  ImportReference(Environment* e, uint32_t s) : Cell(CellKind::Other), environment(e), slot(s) {}
  void trace(Tracer& t) override { t.visit(environment); }
  Environment* const environment;
  const uint32_t slot;
};

class ModuleNamespace final : public Object {
 public:
  static constexpr ObjectClass kClass = ObjectClass::ModuleNamespace;
  ModuleNamespace(Shape* shape, Module* m) : Object(shape, kClass), module(m) { flags_ |= kExoticIndex | kNotExtensible; }
  void trace(Tracer& t) override;

  bool getOwnProperty(VM& vm, PropertyKey key, PropertyDescriptor& out) override;
  bool defineOwnProperty(VM& vm, PropertyKey key, const PropertyDescriptor& d) override;
  bool hasProperty(VM& vm, PropertyKey key) override;
  Value get(VM& vm, PropertyKey key, Value receiver) override;
  bool set(VM& vm, PropertyKey key, Value value, Value receiver) override;
  bool deleteProperty(VM& vm, PropertyKey key) override;
  void ownKeys(VM& vm, ValueList& out) override;
  bool setPrototype(VM& vm, Object* p) override { return p == getPrototype(vm); }
  using Object::get;

  Module* const module;
  std::vector<std::pair<String*, Module::Resolution>> exports;  // sorted by name

 private:
  const Module::Resolution* find(VM& vm, PropertyKey key) const;
};

struct VM::PendingImport {
  PendingImport(VM& vm, PromiseObject* p) : promise(vm, p) {}
  Handle<PromiseObject> promise;
};

// Asks the host for it, and returns a promise for its namespace.
Value importModule(VM& vm, Module* referrer, const std::string& from, Value specifier, Value options);
Object* importMeta(VM& vm, Module* m);

}  // namespace twb::js
