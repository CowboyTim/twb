#include "js/module.h"

#include <algorithm>

#include "base/log.h"
#include "js/parser.h"

namespace twb::js {

void Module::trace(Tracer& t) {
  t.visit(realm);
  t.visit(meta);
  t.visit(environment);
  t.visit(code_);
  t.visit(setup_);
  t.visit(info_);
  t.visit(namespace_);
  t.visit(error_);
  t.visit(cycleRoot_);
  t.visit(promise_);
  for (const Module* m : requested) t.visit(m);
  for (const Module* m : parents_) t.visit(m);
  for (const auto& r : requests) t.visit(r.specifier);
  for (const auto& i : imports_) {
    t.visit(i.name);
    t.visit(i.local);
  }
  for (const auto& e : exports_) {
    t.visit(e.exported);
    t.visit(e.local);
  }
  for (const auto& [s, slot] : slots_) t.visit(s);
}

Module* Module::parse(VM& vm, std::u16string text, const std::string& name) {
  auto* source = vm.heap().make<Source>(std::move(text), name);
  ParseError error;
  const auto program = parseProgram(vm, source->text, ProgramKind::Module, {}, error);
  if (!program) {
    return vm.throwSyntaxError(error.message + " (" + name + ":" + std::to_string(error.line) + ":" + std::to_string(error.column) + ")");
  }
  auto* m = vm.heap().make<Module>();
  m->name = name;
  m->realm = vm.realm();
  m->hasAwait_ = program->hasTopLevelAwait;
  TRY(m->code_, compile(vm, *program, source, m, &m->setup_, &m->info_));
  m->requests = program->requests;
  m->imports_ = program->imports;
  m->exports_ = program->exports;
  for (const auto& [s, e] : m->info_->names) m->slots_[s] = static_cast<int>(e.slot);
  m->status_ = Status::Unlinked;
  return m;
}

Module* Module::fromValue(VM& vm, Value defaultExport, const std::string& name) {
  auto* m = vm.heap().make<Module>();
  m->name = name;
  m->realm = vm.realm();
  String* s = vm.names.default_.string();
  m->exports_.push_back({s, s, -1});
  m->slots_[s] = 0;
  m->environment = Environment::make(vm, nullptr, nullptr, 1);
  m->environment->slots()[0] = defaultExport;
  m->status_ = Status::Unlinked;
  return m;
}

// ---- Names ----

Module::Resolution Module::resolve(String* exportName) {
  Seen seen;
  return resolveIn(exportName, seen);
}

Module::Resolution Module::resolveIn(String* exportName, Seen& seen) {
  if (std::find(seen.begin(), seen.end(), std::pair(this, exportName)) != seen.end()) return {};
  seen.emplace_back(this, exportName);
  for (const ExportEntry& e : exports_) {
    if (e.exported != exportName) continue;
    if (e.request >= 0) {
      Module* from = requested[static_cast<size_t>(e.request)];
      if (!e.local) return {Resolution::Found, from, -1};
      return from->resolveIn(e.local, seen);
    }
    // One that is imported here belongs to where it comes from.
    for (const ImportEntry& i : imports_) {
      if (i.local != e.local) continue;
      Module* from = requested[i.request];
      if (!i.name) return {Resolution::Found, from, -1};
      return from->resolveIn(i.name, seen);
    }
    return {Resolution::Found, this, slots_.at(e.local)};
  }
  if (exportName->chars() == Chars("default")) return {};
  Resolution found;
  for (const ExportEntry& e : exports_) {
    if (e.exported) continue;
    const Resolution r = requested[static_cast<size_t>(e.request)]->resolveIn(exportName, seen);
    if (r.kind == Resolution::Ambiguous) return r;
    if (r.kind == Resolution::NotFound) continue;
    if (found.kind == Resolution::NotFound) {
      found = r;
    } else if (found.module != r.module || found.slot != r.slot) {
      return {Resolution::Ambiguous};
    }
  }
  return found;
}

void Module::namesIn(std::vector<Module*>& seen, std::vector<String*>& out) {
  if (std::find(seen.begin(), seen.end(), this) != seen.end()) return;
  seen.push_back(this);
  for (const ExportEntry& e : exports_) {
    if (e.exported) out.push_back(e.exported);
  }
  for (const ExportEntry& e : exports_) {
    if (e.exported) continue;
    std::vector<String*> theirs;
    requested[static_cast<size_t>(e.request)]->namesIn(seen, theirs);
    for (String* s : theirs) {
      if (s->chars() != Chars("default") && std::find(out.begin(), out.end(), s) == out.end()) out.push_back(s);
    }
  }
}

std::vector<String*> Module::exportedNames() {
  std::vector<Module*> seen;
  std::vector<String*> out;
  namesIn(seen, out);
  return out;
}

ModuleNamespace* Module::nameSpace(VM& vm) {
  if (namespace_) return namespace_;
  auto* n = vm.heap().make<ModuleNamespace>(vm.rootShape(nullptr), this);
  namespace_ = n;
  for (String* s : exportedNames()) {
    const Resolution r = resolve(s);
    if (r.kind == Resolution::Found) n->exports.emplace_back(s, r);
  }
  std::sort(n->exports.begin(), n->exports.end(), [](const auto& a, const auto& b) { return a.first->chars().compare(b.first->chars()) < 0; });
  n->setDirect(vm, vm.symbols.toStringTag, vm.string(std::string("Module")), kNone);
  return n;
}

// ---- Linking ----

bool Module::link(VM& vm) {
  std::vector<Module*> stack;
  uint32_t index = 0;
  if (linkIn(vm, stack, index)) return true;
  for (Module* m : stack) {
    m->status_ = Status::Unlinked;
    if (m->code_) m->environment = nullptr;
  }
  return false;
}

bool Module::linkIn(VM& vm, std::vector<Module*>& stack, uint32_t& index) {
  if (status_ >= Status::Linking) return true;
  if (!vm.checkStack()) return false;
  status_ = Status::Linking;
  index_ = ancestor_ = index++;
  stack.push_back(this);
  for (Module* m : requested) {
    if (!m->linkIn(vm, stack, index)) return false;
    if (m->status_ == Status::Linking) ancestor_ = std::min(ancestor_, m->ancestor_);
  }
  for (const ModuleRequest& r : requests) {
    if (!r.unknown.empty()) return vm.throwSyntaxError("the import attribute '" + r.unknown + "' is not supported");
  }
  if (code_ && !initialise(vm)) return false;
  if (ancestor_ == index_) {
    for (Module* m = nullptr; m != this;) {
      m = stack.back();
      stack.pop_back();
      m->status_ = Status::Linked;
    }
  }
  return true;
}

bool Module::initialise(VM& vm) {
  RealmScope scope(vm, realm);
  const auto problem = [&](String* s, const Resolution& r) {
    return vm.throwSyntaxError("'" + s->toUtf8() + "' " + (r.kind == Resolution::Ambiguous ? "is exported more than once" : "is not exported"));
  };
  for (const ExportEntry& e : exports_) {
    if (e.request < 0 || !e.exported || !e.local) continue;
    const Resolution r = resolve(e.exported);
    if (r.kind != Resolution::Found) return problem(e.exported, r);
  }
  // Others that need this one may have made it already.
  if (!environment) environment = Environment::make(vm, nullptr, info_, static_cast<uint32_t>(info_->names.size()));
  for (const ImportEntry& i : imports_) {
    Module* from = requested[i.request];
    Value& slot = environment->slots()[slots_.at(i.local)];
    if (!i.name) {
      slot = from->nameSpace(vm);
      continue;
    }
    const Resolution r = from->resolve(i.name);
    if (r.kind != Resolution::Found) return problem(i.name, r);
    if (r.slot < 0) {
      slot = r.module->nameSpace(vm);
    } else {
      // Its environment may not be there yet, if they need each other.
      if (!r.module->environment) {
        r.module->environment = Environment::make(vm, nullptr, r.module->info_, static_cast<uint32_t>(r.module->info_->names.size()));
      }
      slot = Value::cell(vm.heap().make<ImportReference>(r.module->environment, static_cast<uint32_t>(r.slot)));
    }
  }
  TRY_VOID(vm.runCode(setup_, environment, Value()));
  return true;
}

// ---- Running ----

// By the algorithm of the standard: modules without `await` run at once in
// order, and those that wait for others run when these are done.
PromiseObject* Module::evaluate(VM& vm) {
  Module* m = this;
  if (status_ == Status::EvaluatingAsync || status_ == Status::Evaluated) m = cycleRoot_ ? cycleRoot_ : this;
  if (m->promise_) return m->promise_;
  m->promise_ = newPromise(vm);
  std::vector<Module*> stack;
  uint32_t index = 0;
  if (!m->evaluateIn(vm, stack, index)) {
    if (vm.isTerminating()) return m->promise_;
    const Value error = vm.takeException();
    for (Module* s : stack) {
      s->status_ = Status::Evaluated;
      s->hasError_ = true;
      s->error_ = error;
      if (!s->cycleRoot_) s->cycleRoot_ = s;
    }
    rejectPromise(vm, m->promise_, error);
    return m->promise_;
  }
  if (!m->isAsync_ || m->status_ == Status::Evaluated) resolvePromise(vm, m->promise_, Value());
  return m->promise_;
}

static uint32_t nextAsyncOrder = 1;

bool Module::evaluateIn(VM& vm, std::vector<Module*>& stack, uint32_t& index) {
  if (status_ == Status::EvaluatingAsync || status_ == Status::Evaluated) {
    if (hasError_) vm.throwValue(error_);
    return !hasError_;
  }
  if (status_ == Status::Evaluating) return true;
  if (!vm.checkStack()) return false;
  status_ = Status::Evaluating;
  index_ = ancestor_ = index++;
  pending_ = 0;
  stack.push_back(this);
  for (Module* m : requested) {
    if (!m->evaluateIn(vm, stack, index)) return false;
    if (m->status_ == Status::Evaluating) {
      ancestor_ = std::min(ancestor_, m->ancestor_);
    } else {
      m = m->cycleRoot_ ? m->cycleRoot_ : m;
      if (m->hasError_) {
        vm.throwValue(m->error_);
        return false;
      }
    }
    if (m->isAsync_ && m->status_ != Status::Evaluated) {
      ++pending_;
      m->parents_.push_back(this);
    }
  }
  if (pending_ > 0 || hasAwait_) {
    isAsync_ = true;
    asyncOrder_ = nextAsyncOrder++;
    if (pending_ == 0) executeAsync(vm);
  } else if (code_) {
    RealmScope scope(vm, realm);
    TRY_VOID(vm.runCode(code_, environment, Value()));
  }
  if (ancestor_ == index_) {
    for (Module* m = nullptr; m != this;) {
      m = stack.back();
      stack.pop_back();
      m->status_ = m->isAsync_ ? Status::EvaluatingAsync : Status::Evaluated;
      m->cycleRoot_ = this;
    }
  }
  return true;
}

void Module::executeAsync(VM& vm) {
  RealmScope scope(vm, realm);
  const Value p = vm.runCode(code_, environment, Value());
  if (vm.hasException()) return;
  thenNative(
      vm, static_cast<PromiseObject*>(p.asObject()),
      [](VM& v, Args& args) -> Value {
        finishedAsync(v, static_cast<Module*>(static_cast<NativeFunction*>(args.callee)->data[0].asCell()));
        return {};
      },
      [](VM& v, Args& args) -> Value {
        failedAsync(v, static_cast<Module*>(static_cast<NativeFunction*>(args.callee)->data[0].asCell()), args[0]);
        return {};
      },
      {Value::cell(this)});
}

void Module::gatherAvailable(Module* m, std::vector<Module*>& out) {
  for (Module* p : m->parents_) {
    if (std::find(out.begin(), out.end(), p) != out.end() || (p->cycleRoot_ && p->cycleRoot_->hasError_)) continue;
    if (--p->pending_ > 0) continue;
    out.push_back(p);
    if (!p->hasAwait_) gatherAvailable(p, out);
  }
}

void Module::finishedAsync(VM& vm, Module* m) {
  if (m->status_ == Status::Evaluated) return;
  m->status_ = Status::Evaluated;
  if (m->promise_) resolvePromise(vm, m->promise_, Value());
  std::vector<Module*> ready;
  gatherAvailable(m, ready);
  std::sort(ready.begin(), ready.end(), [](const Module* a, const Module* b) { return a->asyncOrder_ < b->asyncOrder_; });
  for (Module* p : ready) {
    if (p->status_ == Status::Evaluated) continue;
    if (p->hasAwait_) {
      p->executeAsync(vm);
      continue;
    }
    {
      RealmScope scope(vm, p->realm);
      vm.runCode(p->code_, p->environment, Value());
    }
    if (vm.isTerminating()) return;
    if (vm.hasException()) {
      failedAsync(vm, p, vm.takeException());
      continue;
    }
    p->status_ = Status::Evaluated;
    if (p->promise_) resolvePromise(vm, p->promise_, Value());
  }
}

void Module::failedAsync(VM& vm, Module* m, Value error) {
  if (m->status_ == Status::Evaluated) return;
  m->status_ = Status::Evaluated;
  m->hasError_ = true;
  m->error_ = error;
  if (m->promise_) rejectPromise(vm, m->promise_, error);
  for (Module* p : m->parents_) failedAsync(vm, p, error);
}

// ---- The object of `import * as` ----

void ModuleNamespace::trace(Tracer& t) {
  Object::trace(t);
  t.visit(module);
  for (const auto& [name, r] : exports) {
    t.visit(name);
    t.visit(r.module);
  }
}

const Module::Resolution* ModuleNamespace::find(VM& vm, PropertyKey key) const {
  if (key.isSymbol()) return nullptr;
  const Value name = key.toValue(vm);
  for (const auto& [n, r] : exports) {
    if (strictEquals(n, name)) return &r;
  }
  return nullptr;
}

Value ModuleNamespace::get(VM& vm, PropertyKey key, Value receiver) {
  if (key.isSymbol()) return Object::get(vm, key, receiver);
  const Module::Resolution* r = find(vm, key);
  if (!r) return {};
  if (r->slot < 0) return r->module->nameSpace(vm);
  const Value v = r->module->environment ? r->module->environment->slots()[r->slot] : Value::empty();
  if (v.isEmpty()) return vm.throwReferenceError("'" + key.toUtf8() + "' is used before it has a value");
  return v;
}

bool ModuleNamespace::getOwnProperty(VM& vm, PropertyKey key, PropertyDescriptor& out) {
  if (key.isSymbol()) return Object::getOwnProperty(vm, key, out);
  if (!find(vm, key)) return false;
  TRY(const Value v, get(vm, key, this));
  out = PropertyDescriptor::data(v, kWritable | kEnumerable);
  return true;
}

bool ModuleNamespace::defineOwnProperty(VM& vm, PropertyKey key, const PropertyDescriptor& d) {
  if (key.isSymbol()) return Object::defineOwnProperty(vm, key, d);
  PropertyDescriptor current;
  TRY(const bool found, getOwnProperty(vm, key, current));
  if (!found || (d.hasConfigurable && d.configurable) || (d.hasEnumerable && !d.enumerable) || d.isAccessor() ||
      (d.hasWritable && !d.writable)) {
    return false;
  }
  return !d.hasValue || sameValue(d.value, current.value);
}

bool ModuleNamespace::hasProperty(VM& vm, PropertyKey key) {
  return key.isSymbol() ? Object::hasProperty(vm, key) : find(vm, key) != nullptr;
}
bool ModuleNamespace::set(VM&, PropertyKey, Value, Value) { return false; }
bool ModuleNamespace::deleteProperty(VM& vm, PropertyKey key) {
  return key.isSymbol() ? Object::deleteProperty(vm, key) : !find(vm, key);
}
void ModuleNamespace::ownKeys(VM& vm, ValueList& out) {
  for (const auto& e : exports) out.push(e.first);
  Object::ownKeys(vm, out);
}

// ---- import() ----

Value importModule(VM& vm, Module* referrer, const std::string& from, Value specifier, Value options) {
  PromiseObject* p = newPromise(vm);
  String* name = toString(vm, specifier);
  std::string type;
  const auto check = [&]() -> bool {
    if (options.isUndefined()) return true;
    if (!options.isObject()) return vm.throwTypeError("the options of an import are not an object");
    TRY(const Value with, options.asObject()->get(vm, vm.names.with));
    if (with.isUndefined()) return true;
    if (!with.isObject()) return vm.throwTypeError("the attributes of an import are not an object");
    ValueList keys(vm);
    TRY_VOID((with.asObject()->ownKeys(vm, keys), 0));
    bool isKnown = true;
    for (const Value k : keys) {
      if (!k.isString()) continue;
      PropertyDescriptor d;
      TRY(const bool found, with.asObject()->getOwnProperty(vm, vm.key(k.asString()), d));
      if (!found || !d.enumerable) continue;
      TRY(const Value v, with.asObject()->get(vm, vm.key(k.asString())));
      if (!v.isString()) return vm.throwTypeError("the attribute of an import is not a string");
      if (vm.key(k.asString()) == vm.names.type) {
        type = v.asString()->toUtf8();
      } else {
        isKnown = false;
      }
    }
    return isKnown || vm.throwTypeError("unknown import attribute");
  };
  if (vm.hasException() || !check()) {
    if (vm.isTerminating()) return {};
    rejectPromise(vm, p, vm.takeException());
    return p;
  }
  const uint32_t token = vm.nextImport++;
  vm.imports.emplace(token, std::make_unique<VM::PendingImport>(vm, p));
  vm.host().loadModule(vm, referrer, from, name, type, token);
  return p;
}

namespace {

Value importReady(VM& vm, Args& args) {
  resolvePromise(vm, static_cast<PromiseObject*>(captured(args, 0).asObject()), static_cast<Module*>(captured(args, 1).asCell())->nameSpace(vm));
  return {};
}
Value importFailed(VM& vm, Args& args) {
  rejectPromise(vm, static_cast<PromiseObject*>(captured(args, 0).asObject()), args[0]);
  return {};
}

}  // namespace

void VM::finishImport(uint32_t token, Module* module) {
  const auto it = imports.find(token);
  if (it == imports.end()) return;
  PromiseObject* p = it->second->promise.get();
  imports.erase(it);
  const Value error = module ? Value() : takeException();
  if (isTerminating_) return;
  // Not right now, as the script that called import() has to go on first.
  enqueue({JobKind::Native, realm_, p, module ? Value::cell(module) : Value::empty(), error, Value(), [](VM& vm, Args& args) -> Value {
    auto* promise = static_cast<PromiseObject*>(args[0].asObject());
    if (args[1].isEmpty()) {
      rejectPromise(vm, promise, args[2]);
      return {};
    }
    auto* m = static_cast<Module*>(args[1].asCell());
    if (!m->link(vm)) {
      if (!vm.isTerminating()) rejectPromise(vm, promise, vm.takeException());
      return {};
    }
    PromiseObject* done = m->evaluate(vm);
    if (vm.isTerminating()) return {};
    thenNative(vm, done, importReady, importFailed, {promise, Value::cell(m)});
    return {};
  }});
}

void VM::traceImports(Tracer&) {}  // their handles are roots by themselves

Object* importMeta(VM& vm, Module* m) {
  if (m->meta) return m->meta;
  m->meta = vm.objectWith(nullptr);
  vm.host().fillImportMeta(vm, m, m->meta);
  return m->meta;
}

}  // namespace twb::js
