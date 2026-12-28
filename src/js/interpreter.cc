#include "js/interpreter.h"

#include <algorithm>
#include <cmath>

#include "base/log.h"
#include "js/bigint.h"
#include "js/builtins/builtins.h"
#include "js/module.h"
#include "js/operations.h"

namespace twb::js {

void CodeBlock::trace(Tracer& t) {
  t.visitAll(constants);
  for (const CodeBlock* f : functions) t.visit(f);
  t.visit(name);
  t.visit(source);
  t.visit(module);
  for (const Declarations& d : declarations) {
    for (const auto* list : {&d.lexical, &d.vars, &d.functions}) {
      for (const String* s : *list) t.visit(s);
    }
  }
  // What is remembered must not keep anything alive, nor be believed when
  // something else is at the same address.
  std::fill(caches.begin(), caches.end(), Cache());
}

void Generator::trace(Tracer& t) {
  Object::trace(t);
  if (frame.code) frame.trace(t);
  t.visitAll(registers);
  t.visit(promise);
  for (const Request& r : queue) {
    t.visit(r.value);
    t.visit(r.promise);
  }
}

// ---- Variables by name ----

bool findBinding(VM& vm, Environment* env, String* name, Binding& out) {
  for (; env; env = env->parent) {
    if (!env->info) continue;
    auto* info = static_cast<ScopeInfo*>(env->info);
    if (info->kind == ScopeKind::With) {
      Object* o = env->slots()[0].asObject();
      TRY(const bool has, o->hasProperty(vm, vm.key(name)));
      if (!has) continue;
      TRY(const Value blocked, o->get(vm, vm.symbols.unscopables));
      if (blocked.isObject()) {
        TRY(const Value b, blocked.asObject()->get(vm, vm.key(name)));
        if (toBoolean(b)) continue;
      }
      out.kind = Binding::Object;
      out.object = o;
      out.isWith = true;
      return true;
    }
    const auto it = info->names.find(name);
    if (it != info->names.end()) {
      out.kind = Binding::Slot;
      out.environment = env;
      out.entry = it->second;
      return true;
    }
    if (info->evalVarsSlot >= 0) {
      const Value vars = env->slots()[info->evalVarsSlot];
      if (vars.isObject() && vars.asObject()->hasOwn(vm, vm.key(name))) {
        out.kind = Binding::Object;
        out.object = vars.asObject();
        return true;
      }
    }
  }
  const PropertyKey key = vm.key(name);
  if (vm.realm()->bindings.contains(key.bits())) {
    out.kind = Binding::Global;
    return true;
  }
  TRY(const bool has, vm.realm()->global->hasProperty(vm, key));
  if (has) out.kind = Binding::Global;
  return true;
}

namespace {

Value uninitialised(VM& vm, String* name) {
  return vm.throwReferenceError("'" + name->toUtf8() + "' is used before it has a value");
}

Value getGlobal(VM& vm, PropertyKey key, Cache* cache, bool isTypeof) {
  Realm* r = vm.realm();
  const auto it = r->bindings.find(key.bits());
  if (it != r->bindings.end()) {
    if (it->second->value.isEmpty()) return uninitialised(vm, key.string());
    if (cache) {
      cache->kind = Cache::Binding;
      cache->binding = it->second;
    }
    return it->second->value;
  }
  Object* g = r->global;
  uint8_t attributes = 0;
  const uint32_t slot = key.isIndex() ? PropertyTable::kNotFound : g->findSlot(key, &attributes);
  if (slot != PropertyTable::kNotFound && !(attributes & kAccessor)) {
    if (cache) {
      cache->kind = Cache::Own;
      cache->shape = g->shape();
      cache->slot = slot;
      cache->epoch = r->bindingsVersion;
      g->shape()->isCached = true;
    }
    return g->slot(slot);
  }
  TRY(const bool has, g->hasProperty(vm, key));
  if (!has) {
    if (isTypeof) return {};
    return vm.throwReferenceError("'" + key.toUtf8() + "' is not defined");
  }
  return g->get(vm, key);
}

bool putGlobal(VM& vm, PropertyKey key, Value v, bool isStrict) {
  Realm* r = vm.realm();
  const auto it = r->bindings.find(key.bits());
  if (it != r->bindings.end()) {
    if (it->second->value.isEmpty()) {
      uninitialised(vm, key.string());
      return false;
    }
    if (it->second->isConstant) return vm.throwTypeError("'" + key.toUtf8() + "' is constant");
    it->second->value = v;
    return true;
  }
  if (isStrict) {
    TRY(const bool has, r->global->hasProperty(vm, key));
    if (!has) return vm.throwReferenceError("'" + key.toUtf8() + "' is not defined");
  }
  TRY(const bool ok, r->global->set(vm, key, v, r->global));
  if (!ok && isStrict) return vm.throwTypeError("cannot set '" + key.toUtf8() + "'");
  return true;
}

Value readBinding(VM& vm, const Binding& b, String* name, bool isTypeof, bool isStrict = false, bool allowEmpty = false) {
  switch (b.kind) {
    case Binding::Slot: {
      Value v = b.environment->slots()[b.entry.slot];
      if (b.entry.kind == VarKind::Import && !v.isEmpty()) {
        if (const auto* i = static_cast<ImportReference*>(v.asCell())) v = i->environment->slots()[i->slot];
      }
      if (!v.isEmpty() || allowEmpty) return v;
      if (b.entry.kind == VarKind::This) return vm.throwReferenceError("super() has not been called yet");
      return uninitialised(vm, name);
    }
    case Binding::Object: {
      const PropertyKey key = vm.key(name);
      if (b.isWith) {
        TRY(const bool has, b.object->hasProperty(vm, key));
        if (!has && isStrict) return vm.throwReferenceError("'" + name->toUtf8() + "' is not defined");
        if (!has) return {};
      }
      return b.object->get(vm, key);
    }
    case Binding::Global: return getGlobal(vm, vm.key(name), nullptr, isTypeof);
    case Binding::None: break;
  }
  if (isTypeof) return {};
  if (name == vm.names.this_.string()) return vm.realm()->global;
  if (name == vm.names.newTarget.string()) return {};
  return vm.throwReferenceError("'" + name->toUtf8() + "' is not defined");
}

// What stays of a binding between looking it up and giving it a value.
Value bindingToReference(const Binding& b) {
  switch (b.kind) {
    case Binding::Slot: return Value::cell(b.environment);
    case Binding::Object: return b.object;
    case Binding::Global: return Value::null();
    case Binding::None: break;
  }
  return {};
}

Binding referenceToBinding(Value r, String* name) {
  Binding b;
  if (r.isNull()) b.kind = Binding::Global;
  if (r.isObject()) {
    b.kind = Binding::Object;
    b.object = r.asObject();
    b.isWith = r.asObject()->prototype() != nullptr || r.asObject()->objectClass() != ObjectClass::Ordinary;
  } else if (r.isCell()) {
    b.kind = Binding::Slot;
    b.environment = static_cast<Environment*>(r.asCell());
    b.entry = static_cast<ScopeInfo*>(b.environment->info)->names.at(name);
  }
  return b;
}

bool putReference(VM& vm, Value reference, String* name, Value v, bool isStrict) {
  const Binding b = referenceToBinding(reference, name);
  const PropertyKey key = vm.key(name);
  switch (b.kind) {
    case Binding::Slot: {
      Value& slot = b.environment->slots()[b.entry.slot];
      switch (b.entry.kind) {
        case VarKind::FunctionName:
          if (!isStrict) return true;
          [[fallthrough]];
        case VarKind::Const:
        case VarKind::Import:
          if (slot.isEmpty()) return uninitialised(vm, name), false;
          return vm.throwTypeError("'" + name->toUtf8() + "' is constant");
        case VarKind::Class:
          if (static_cast<ScopeInfo*>(b.environment->info)->kind == ScopeKind::Class) {
            if (slot.isEmpty()) return uninitialised(vm, name), false;
            return vm.throwTypeError("'" + name->toUtf8() + "' is constant");
          }
          break;
        default: break;
      }
      if (slot.isEmpty()) return uninitialised(vm, name), false;
      slot = v;
      return true;
    }
    case Binding::Object: {
      TRY(const bool has, b.object->hasProperty(vm, key));
      if (!has && isStrict) return vm.throwReferenceError("'" + name->toUtf8() + "' is not defined");
      TRY(const bool ok, b.object->set(vm, key, v, b.object));
      if (!ok && isStrict) return vm.throwTypeError("cannot set '" + name->toUtf8() + "'");
      return true;
    }
    case Binding::Global: return putGlobal(vm, key, v, isStrict);
    case Binding::None: break;
  }
  if (isStrict) return vm.throwReferenceError("'" + name->toUtf8() + "' is not defined");
  return putGlobal(vm, key, v, false);
}

// ---- Properties ----

// Reads a named property and remembers where it was.
Value getNamed(VM& vm, Value base, PropertyKey key, Cache& cache) {
  Object* o = nullptr;
  if (base.isObject()) {
    o = base.asObject();
  } else if (base.isString()) {
    if (key == vm.names.length) return Value::number(base.asString()->length());
    o = vm.intrinsic(Intrinsic::StringPrototype);
  } else if (base.isNumber()) {
    o = vm.intrinsic(Intrinsic::NumberPrototype);
  } else {
    return getValue(vm, base, key);
  }
  if (const auto* a = as<Array>(o); a && key == vm.names.length) return Value::number(a->length());
  // Through to whoever has it, as long as all are ordinary.
  for (Object* p = o; p; p = p->prototype()) {
    if (p->isExotic()) break;
    uint8_t attributes = 0;
    const uint32_t slot = p->findSlot(key, &attributes);
    if (slot == PropertyTable::kNotFound) continue;
    cache.shape = o->shape();
    cache.slot = slot;
    if (p == o) {
      cache.kind = Cache::Own;
      o->shape()->isCached = true;
    } else {
      cache.kind = Cache::Prototype;
      cache.holder = p;
      cache.epoch = vm.prototypeEpoch();
      o->shape()->isAbsenceCached = true;
    }
    const Value v = p->slot(slot);
    if (!(attributes & kAccessor)) return v;
    const Value getter = static_cast<Accessor*>(v.asCell())->getter;
    return getter.isUndefined() ? Value() : call(vm, getter, base, {});
  }
  return o->get(vm, key, base);
}

inline Value fromSlot(VM& vm, Value v, Value base) {
  if (!v.isInternal()) [[likely]] return v;
  const Value getter = static_cast<Accessor*>(v.asCell())->getter;
  return getter.isUndefined() ? Value() : call(vm, getter, base, {});
}

bool putNamed(VM& vm, Value base, PropertyKey key, Value v, Cache& cache, bool isStrict) {
  if (!base.isObject()) {
    if (base.isNullish()) return vm.throwTypeError("cannot set property '" + key.toUtf8() + "' of " + describe(base));
    TRY(Object* o, toObject(vm, base));
    TRY(const bool ok, o->prototype()->set(vm, key, v, base));
    if (!ok && isStrict) return vm.throwTypeError("cannot set property '" + key.toUtf8() + "' of " + describe(base));
    return true;
  }
  Object* o = base.asObject();
  if (!o->isExotic()) {
    uint8_t attributes = 0;
    const uint32_t slot = o->findSlot(key, &attributes);
    if (slot != PropertyTable::kNotFound && (attributes & (kAccessor | kWritable)) == kWritable) {
      cache.kind = Cache::Own;
      cache.shape = o->shape();
      cache.slot = slot;
      o->shape()->isCached = true;
      o->slot(slot) = v;
      return true;
    }
  }
  Shape* const before = o->shape();
  const bool wasOrdinary = !o->isExotic() && !before->isUnique();
  const uint32_t epoch = vm.prototypeEpoch();
  TRY(const bool ok, o->set(vm, key, v, base));
  if (!ok && isStrict) return vm.throwTypeError("cannot set property '" + key.toUtf8() + "'");
  Shape* const after = o->shape();
  if (wasOrdinary && after != before && !after->isUnique() && after->count() == before->count() + 1 &&
      after->isChildOf(before) && epoch == vm.prototypeEpoch()) {
    cache.kind = Cache::Add;
    cache.shape = before;
    cache.next = after;
    cache.epoch = epoch;
  }
  return true;
}

Value getIndexed(VM& vm, Value base, Value index) {
  if (index.isInt() && index.asInt() >= 0) {
    const auto i = static_cast<uint32_t>(index.asInt());
    if (base.isObject()) {
      Object* o = base.asObject();
      if (i < o->elements().size() && !o->isExotic()) {
        const Value v = o->elements()[i];
        if (!v.isEmpty()) return v;
      }
      if (auto* t = as<TypedArray>(base)) return i < t->length() ? t->read(vm, i) : Value();
    } else if (base.isString() && i < base.asString()->length()) {
      return vm.character((*base.asString())[i]);
    }
  }
  if (base.isNullish()) {
    return vm.throwTypeError("cannot read property " + (index.isObject() ? "" : describe(index)) + " of " + describe(base));
  }
  TRY(const PropertyKey key, toPropertyKey(vm, index));
  return getValue(vm, base, key);
}

bool putIndexed(VM& vm, Value base, Value index, Value v, bool isStrict) {
  if (base.isObject() && index.isInt() && index.asInt() >= 0) {
    const auto i = static_cast<uint32_t>(index.asInt());
    Object* o = base.asObject();
    if (!o->isExotic() && i < o->elements().size() && !o->elements()[i].isEmpty()) {
      o->elements()[i] = v;
      return true;
    }
    if (auto* a = as<Array>(base); a && i == a->length() && a->isDense() && a->isLengthWritable() && a->isFlagExtensible() &&
                                   vm.realm()->arePrototypesPlain(a)) {
      a->push(v);
      return true;
    }
  }
  if (base.isNullish()) return vm.throwTypeError("cannot set a property of " + describe(base));
  TRY(const PropertyKey key, toPropertyKey(vm, index));
  Cache unused;
  return putNamed(vm, base, key, v, unused, isStrict);
}

Value getPrivate(VM& vm, Value base, Symbol* name) {
  Value v;
  uint8_t attributes = 0;
  if (!base.isObject() || !base.asObject()->getDirect(name, v, attributes)) {
    return vm.throwTypeError("the object has no private member " + name->description()->toUtf8());
  }
  if (!(attributes & kAccessor)) return v;
  const Value getter = static_cast<Accessor*>(v.asCell())->getter;
  if (getter.isUndefined()) return vm.throwTypeError(name->description()->toUtf8() + " has no getter");
  return call(vm, getter, base, {});
}

bool putPrivate(VM& vm, Value base, Symbol* name, Value v) {
  Value old;
  uint8_t attributes = 0;
  if (!base.isObject() || !base.asObject()->getDirect(name, old, attributes)) {
    return vm.throwTypeError("the object has no private member " + name->description()->toUtf8());
  }
  if (attributes & kAccessor) {
    const Value setter = static_cast<Accessor*>(old.asCell())->setter;
    if (setter.isUndefined()) return vm.throwTypeError(name->description()->toUtf8() + " has no setter");
    TRY_VOID(call(vm, setter, base, {v}));
    return true;
  }
  if (!(attributes & kWritable)) return vm.throwTypeError(name->description()->toUtf8() + " is a method");
  base.asObject()->setDirect(vm, name, v, attributes);
  return true;
}

bool definePrivate(VM& vm, Value base, Symbol* name, Value v, uint32_t kind) {
  Object* o = base.asObject();
  Value old;
  uint8_t attributes = 0;
  const bool exists = o->getDirect(name, old, attributes);
  if (kind & 48) {
    auto* a = vm.heap().make<Accessor>(Value(), Value());
    if (exists && (attributes & kAccessor)) {
      a->getter = static_cast<Accessor*>(old.asCell())->getter;
      a->setter = static_cast<Accessor*>(old.asCell())->setter;
    }
    if (exists && !((kind & 16) ? a->getter : a->setter).isUndefined()) {
      return vm.throwTypeError("the object already has " + name->description()->toUtf8());
    }
    ((kind & 16) ? a->getter : a->setter) = v;
    o->setDirect(vm, name, Value::cell(a), kAccessor);
    return true;
  }
  if (exists) return vm.throwTypeError("the object already has " + name->description()->toUtf8());
  o->setDirect(vm, name, v, static_cast<uint8_t>(kind));
  return true;
}

// ---- Declarations of scripts ----

bool declareGlobals(VM& vm, const Declarations& d) {
  Realm* r = vm.realm();
  Object* g = r->global;
  const auto taken = [&](String* s) { return vm.throwSyntaxError("'" + s->toUtf8() + "' has already been declared"); };
  for (String* s : d.lexical) {
    const PropertyKey key = vm.key(s);
    if (r->bindings.contains(key.bits()) || r->varNames.contains(s)) return taken(s);
    PropertyDescriptor p;
    TRY(const bool has, g->getOwnProperty(vm, key, p));
    if (has && !p.configurable) return taken(s);
  }
  for (const auto* list : {&d.functions, &d.vars}) {
    for (String* s : *list) {
      if (r->bindings.contains(vm.key(s).bits())) return taken(s);
    }
  }
  TRY(const bool extensible, g->isExtensible(vm));
  for (String* s : d.functions) {
    PropertyDescriptor p;
    TRY(const bool has, g->getOwnProperty(vm, vm.key(s), p));
    if (has ? !(p.configurable || (p.isData() && p.writable && p.enumerable)) : !extensible) {
      return vm.throwTypeError("cannot declare the function '" + s->toUtf8() + "'");
    }
  }
  for (String* s : d.vars) {
    TRY(const bool has, g->hasOwn(vm, vm.key(s)));
    if (!has && !extensible) return vm.throwTypeError("cannot declare '" + s->toUtf8() + "'");
  }
  for (size_t i = 0; i < d.lexical.size(); ++i) {
    r->bindings[vm.key(d.lexical[i]).bits()] = vm.heap().make<GlobalBinding>(d.isConst[i]);
    ++r->bindingsVersion;
  }
  for (String* s : d.vars) {
    TRY(const bool has, g->hasOwn(vm, vm.key(s)));
    r->varNames.insert(s);
    if (!has) {
      TRY_VOID(g->defineOrThrow(vm, vm.key(s), PropertyDescriptor::data(Value(), kWritable | kEnumerable)));
    }
  }
  for (String* s : d.functions) r->varNames.insert(s);
  return true;
}

bool declareGlobalFunction(VM& vm, String* name, Value f, bool isDeletable) {
  Object* g = vm.realm()->global;
  const PropertyKey key = vm.key(name);
  PropertyDescriptor p;
  TRY(const bool has, g->getOwnProperty(vm, key, p));
  PropertyDescriptor d;
  d.value = f;
  d.hasValue = true;
  if (!has || p.configurable) {
    d = PropertyDescriptor::data(f, static_cast<uint8_t>(kWritable | kEnumerable | (isDeletable ? kConfigurable : 0)));
  }
  TRY_VOID(g->defineOrThrow(vm, key, d));
  TRY_VOID(g->put(vm, key, f));
  return true;
}

// The scope that gets the variables of a sloppy eval. Null for the global one.
Environment* variableScope(Environment* env) {
  for (; env; env = env->parent) {
    if (env->info && static_cast<ScopeInfo*>(env->info)->hasVars) return env;
  }
  return nullptr;
}

Object* evalVariables(VM& vm, Environment* env) {
  Value& v = env->slots()[static_cast<ScopeInfo*>(env->info)->evalVarsSlot];
  if (v.isEmpty()) v = vm.objectWith(nullptr);
  return v.asObject();
}

bool declareEval(VM& vm, const Declarations& d, Environment* env) {
  Environment* const target = variableScope(env);
  for (const auto* list : {&d.functions, &d.vars}) {
    for (String* s : *list) {
      // Not past a let of the same name.
      for (Environment* e = env; e; e = e->parent) {
        const auto* info = static_cast<ScopeInfo*>(e->info);
        if (info && info->kind != ScopeKind::With) {
          const auto it = info->names.find(s);
          if (it != info->names.end()) {
            const VarKind k = it->second.kind;
            const bool isBlock = !info->hasVars;
            const bool isParameter = e == target && info->isParameters && (k == VarKind::Parameter || s == vm.names.arguments.string());
            if (isParameter || k == VarKind::Let || k == VarKind::Const || k == VarKind::Class || k == VarKind::CatchParameter ||
                (isBlock && k == VarKind::Function && e != target)) {
              return vm.throwSyntaxError("'" + s->toUtf8() + "' has already been declared");
            }
          }
        }
        if (e == target) break;
      }
    }
  }
  if (!target) {
    Realm* r = vm.realm();
    TRY(const bool extensible, r->global->isExtensible(vm));
    for (const auto* list : {&d.functions, &d.vars}) {
      for (String* s : *list) {
        if (r->bindings.contains(vm.key(s).bits())) return vm.throwSyntaxError("'" + s->toUtf8() + "' has already been declared");
      }
    }
    for (String* s : d.functions) {
      PropertyDescriptor p;
      TRY(const bool has, r->global->getOwnProperty(vm, vm.key(s), p));
      if (has ? !(p.configurable || (p.isData() && p.writable && p.enumerable)) : !extensible) {
        return vm.throwTypeError("cannot declare the function '" + s->toUtf8() + "'");
      }
    }
    for (String* s : d.vars) {
      TRY(const bool has, r->global->hasOwn(vm, vm.key(s)));
      if (has) continue;
      if (!extensible) return vm.throwTypeError("cannot declare '" + s->toUtf8() + "'");
      TRY_VOID(r->global->createData(vm, vm.key(s), Value()));
    }
    return true;
  }
  auto* info = static_cast<ScopeInfo*>(target->info);
  for (const auto* list : {&d.functions, &d.vars}) {
    for (String* s : *list) {
      const auto it = info->names.find(s);
      if (it != info->names.end() && it->second.kind != VarKind::FunctionName) continue;
      Object* vars = evalVariables(vm, target);
      if (!vars->hasOwn(vm, vm.key(s))) vars->setDirect(vm, vm.key(s), Value());
    }
  }
  return true;
}

bool declareEvalFunction(VM& vm, String* name, Value f, Environment* env) {
  Environment* const target = variableScope(env);
  if (!target) return declareGlobalFunction(vm, name, f, true);
  auto* info = static_cast<ScopeInfo*>(target->info);
  const auto it = info->names.find(name);
  if (it != info->names.end() && it->second.kind != VarKind::FunctionName) {
    target->slots()[it->second.slot] = f;
  } else {
    evalVariables(vm, target)->setDirect(vm, vm.key(name), f);
  }
  return true;
}

// ---- Classes ----

bool makeClass(VM& vm, Value* out, const Value* parent, CodeBlock* code, Environment* env) {
  Object* prototypeParent = vm.intrinsic(Intrinsic::ObjectPrototype);
  Object* constructorParent = vm.intrinsic(Intrinsic::FunctionPrototype);
  if (parent) {
    if (parent->isNull()) {
      prototypeParent = nullptr;
    } else if (!isConstructor(*parent)) {
      return vm.throwTypeError(describe(*parent) + " is not a constructor");
    } else {
      TRY(const Value p, parent->asObject()->get(vm, vm.names.prototype));
      if (!p.isObject() && !p.isNull()) return vm.throwTypeError("the prototype of the parent class is not an object");
      prototypeParent = p.isNull() ? nullptr : p.asObject();
      constructorParent = parent->asObject();
    }
  }
  Object* prototype = vm.objectWith(prototypeParent);
  auto* f = vm.heap().make<ScriptFunction>(vm.rootShape(constructorParent), code, env, vm.realm());
  f->homeObject = prototype;
  f->setDirect(vm, vm.names.length, Value::number(code->length), kConfigurable);
  f->setDirect(vm, vm.names.name, code->name ? code->name : vm.emptyString(), kConfigurable);
  f->setDirect(vm, vm.names.prototype, prototype, kNone);
  prototype->setDirect(vm, vm.names.constructor, f, kHidden);
  out[0] = f;
  out[1] = prototype;
  return true;
}

bool runFields(VM& vm, Value constructor, Value self) {
  const auto* f = as<ScriptFunction>(constructor);
  if (!f || !f->fields) return true;
  TRY_VOID(call(vm, f->fields, self, {}));
  return true;
}

// ---- Iterators ----

Value delegate(VM& vm, Value* iterator, Value v, ResumeMode mode, bool isAsync) {
  const Iterator it{iterator[0], iterator[1]};
  if (mode == ResumeMode::Next) return call(vm, it.next, it.object, {v});
  const bool isThrow = mode == ResumeMode::Throw;
  TRY(const Value method, getMethod(vm, it.object, isThrow ? vm.names.throw_ : vm.names.return_));
  if (!method.isUndefined()) return call(vm, method, it.object, {v});
  if (!isThrow) return Value::empty();
  if (isAsync) {
    TRY(const Value close, getMethod(vm, it.object, vm.names.return_));
    if (!close.isUndefined()) {
      TRY_VOID(call(vm, close, it.object, {}));
    }
  } else {
    iteratorClose(vm, it);
    if (vm.hasException()) return {};
  }
  return vm.throwTypeError("the iterator has no throw() method");
}

}  // namespace

bool ForInIterator::step(VM& vm, Value& out) {
  while (object) {
    if (!hasKeys) {
      if (!vm.checkLimits()) return false;
      ValueList list(vm);
      object->ownKeys(vm, list);
      if (vm.hasException()) return false;
      // Those that were seen stay, so that nothing else gets their address.
      for (const Value k : list) {
        if (k.isString()) keys.push(k);
      }
      hasKeys = true;
    }
    while (index < keys.size()) {
      const PropertyKey key = vm.key(keys[index].asString());
      keys[index] = key.isIndex() ? keys[index] : Value(key.string());
      ++index;
      if (seen.contains(key.bits())) continue;
      PropertyDescriptor d;
      TRY(const bool found, object->getOwnProperty(vm, key, d));
      if (!found) continue;
      seen.insert(key.bits());
      if (!d.enumerable) continue;
      out = keys[index - 1].isString() ? keys[index - 1] : key.toValue(vm);
      return true;
    }
    TRY(object, object->getPrototype(vm));
    hasKeys = false;
  }
  return false;
}

// ---- Frames ----

Frame& VM::currentFrame() const { return frames_[frameCount_ - 1]; }

Value* Interpreter::top(VM& vm) { return vm.frameCount_ ? vm.currentFrame().end() : vm.stack_.get(); }

bool Interpreter::push(VM& vm, ScriptFunction* f, Value* arguments, uint32_t count, Value thisValue, Value newTarget,
                       Value* base, bool copiesArguments) {
  CodeBlock* const code = f->code;
  if (newTarget.isUndefined()) {
    if (code->isClassConstructor()) {
      RealmScope scope(vm, f->realm);
      return vm.throwTypeError("the constructor of a class needs 'new'");
    }
  } else if (code->kind == FunctionKind::DerivedConstructor) {
    thisValue = Value::empty();
  } else {
    TRY(Object* prototype, prototypeFromConstructor(vm, newTarget, Intrinsic::ObjectPrototype));
    thisValue = vm.objectWith(prototype);
  }
  if (copiesArguments) {
    // Only now: what has run until here may have used the same part of the stack.
    if (base + count >= vm.stackEnd_) return vm.throwRangeError("too many arguments");
    std::copy_n(arguments, count, base);
    arguments = base;
  }
  Value* registers = base;
  if (base == arguments && count > code->parameters && code->needsArguments) registers = base + count;
  if (vm.frameCount_ >= vm.maxFrames_ || registers + code->registers + 16 > vm.stackEnd_) {
    return vm.throwRangeError("too much recursion");
  }
  const uint32_t given = std::min(count, code->parameters);
  if (registers != arguments) std::copy_n(arguments, given, registers);
  std::fill(registers + given, registers + code->parameters, Value());
  Frame& frame = vm.frames_[vm.frameCount_++];
  frame = {code, registers, code->code.data(), f, f->environment, thisValue, newTarget, arguments, count, 0,
           nullptr, vm.realm_, false, !newTarget.isUndefined(), false};
  vm.stackUsed_ = std::max(vm.stackUsed_, frame.end());
  vm.realm_ = f->realm;
  return true;
}

Value VM::callFunction(ScriptFunction* f, Args& args) {
  if (!checkStack()) return {};
  Value* base = Interpreter::top(*this);
  // Arguments that others may change or that are not on the stack are copied.
  const bool copies = f->code->needsArguments && args.count > f->code->parameters;
  if (!Interpreter::push(*this, f, args.values, args.count, args.thisValue, args.newTarget, base, copies)) return {};
  currentFrame().isEntry = true;
  return Interpreter::run(*this);
}

Value VM::runCode(CodeBlock* code, Environment* env, Value thisValue, ScriptFunction* function) {
  if (!checkStack()) return {};
  Value* base = Interpreter::top(*this);
  if (frameCount_ >= maxFrames_ || base + code->registers + 16 > stackEnd_) return throwRangeError("too much recursion");
  Frame& frame = frames_[frameCount_++];
  frame = {code, base, code->code.data(), function, env, thisValue, Value(), nullptr, 0, 0, nullptr, realm_, true, false, false};
  stackUsed_ = std::max(stackUsed_, frame.end());
  return Interpreter::run(*this);
}

Value VM::resume(Generator* g, Value value, uint8_t mode) {
  if (!checkStack()) return {};
  Value* base = Interpreter::top(*this);
  if (frameCount_ >= maxFrames_ || base + g->frame.code->registers + 16 > stackEnd_) return throwRangeError("too much recursion");
  Frame& frame = frames_[frameCount_++];
  frame = g->frame;
  frame.registers = base;
  frame.previousRealm = realm_;
  frame.isEntry = frame.isResumed = true;
  frame.generator = g;
  stackUsed_ = std::max(stackUsed_, frame.end());
  std::copy(g->registers.begin(), g->registers.end(), base);
  if (frame.function) realm_ = frame.function->realm;
  const bool isFirst = g->state == Generator::State::Start;
  g->state = Generator::State::Running;
  if (static_cast<ResumeMode>(mode) == ResumeMode::Throw && !g->passesThrows) {
    throwValue(value);
  } else if (!isFirst) {
    base[g->valueRegister] = value;
    if (g->hasModeRegister) base[g->modeRegister] = static_cast<int32_t>(mode);
  }
  g->passesThrows = false;
  return Interpreter::run(*this);
}

void VM::noteThrowSite(CodeBlock* code, uint32_t at) {
  if (!code->source) return;
  const auto [line, column] = code->source->lineAndColumn(code->positionAt(at));
  throwSite_ = ThrowSite{code->source->name, line, column, code->source->isMuted};
}

std::string VM::stackTrace() const {
  std::string out;
  size_t lines = 0;
  for (size_t i = frameCount_; i-- > 0 && lines < 30; ++lines) {
    const Frame& f = frames_[i];
    // Those that have called another one are already behind the call.
    const auto pc = static_cast<uint32_t>(f.pc - f.code->code.data()) - (i + 1 < frameCount_ && !frames_[i + 1].isEntry ? 1 : 0);
    if (!f.code->source) continue;
    const auto [line, column] = f.code->source->lineAndColumn(f.code->positionAt(pc));
    out += "    at ";
    if (f.code->name) out += f.code->name->toUtf8() + " (";
    out += f.code->source->name + ":" + std::to_string(line) + ":" + std::to_string(column);
    out += f.code->name ? ")\n" : "\n";
  }
  return out;
}

// ---- The loop ----

Value Interpreter::run(VM& vm) {
  Frame* frame = &vm.currentFrame();
  const uint32_t* pc = frame->pc;
  Value* r = frame->registers;
  const Value* constants = frame->code->constants.begin();
  Value result;

#define A r[pc[0] >> 8]
#define B r[pc[1]]
#define C r[pc[2]]
#define D r[pc[3]]
#define KEY(word) PropertyKey::fromInterned(constants[word].asString())
#define CHECK() \
  if (vm.hasException_) [[unlikely]] goto exception
#define ENV(word) (static_cast<int32_t>(word) < 0 ? frame->environment : static_cast<Environment*>(r[word].asCell()))
#define RELOAD()                                 \
  frame = &vm.currentFrame();                    \
  pc = frame->pc;                                \
  r = frame->registers;                          \
  constants = frame->code->constants.begin()
#define NEXT(words) \
  pc += (words);    \
  break
#define ARITHMETIC(fast, op)                                      \
  {                                                               \
    const Value a = B, b = C;                                     \
    fast;                                                         \
    if (a.isNumber() && b.isNumber()) {                           \
      const double x = a.asNumber(), y = b.asNumber();            \
      A = Value::number(op);                                      \
    } else {                                                      \
      const Value v = binary(vm, kind, a, b);                     \
      CHECK();                                                    \
      A = v;                                                      \
    }                                                             \
    NEXT(3);                                                      \
  }
#define BITWISE(op)                               \
  {                                               \
    const Value a = B, b = C;                     \
    if (a.isInt() && b.isInt()) {                 \
      const int32_t x = a.asInt(), y = b.asInt(); \
      A = op;                                     \
    } else {                                      \
      const Value v = binary(vm, kind, a, b);     \
      CHECK();                                    \
      A = v;                                      \
    }                                             \
    NEXT(3);                                      \
  }
#define COMPARE(test, ...)                                     \
  {                                                            \
    const Value a = B, b = C;                                  \
    if (a.isInt() && b.isInt()) {                              \
      A = a.asInt() test b.asInt();                            \
    } else if (a.isNumber() && b.isNumber()) {                 \
      A = a.asNumber() test b.asNumber();                      \
    } else {                                                   \
      const Order o = compare(vm, a, b);                       \
      CHECK();                                                 \
      A = (__VA_ARGS__);                                       \
    }                                                          \
    NEXT(3);                                                   \
  }
#define JUMP_NOT(test, ...)                                     \
  {                                                             \
    const Value a = A, b = B;                                   \
    bool holds;                                                 \
    if (a.isInt() && b.isInt()) {                               \
      holds = a.asInt() test b.asInt();                         \
    } else if (a.isNumber() && b.isNumber()) {                  \
      holds = a.asNumber() test b.asNumber();                   \
    } else {                                                    \
      const Order o = compare(vm, a, b);                        \
      CHECK();                                                  \
      holds = (__VA_ARGS__);                                    \
    }                                                           \
    pc = holds ? pc + 3 : frame->code->code.data() + pc[2];     \
    break;                                                      \
  }
#define JUMP_TO(word) pc = frame->code->code.data() + (word)

  if (vm.hasException_) goto exception;
  for (;;) {
    frame->pc = pc;
    switch (static_cast<Op>(pc[0] & 0xFF)) {
      case Op::Move: A = B; NEXT(2);
      case Op::Constant: A = constants[pc[1]]; NEXT(2);
      case Op::Int: A = static_cast<int32_t>(pc[1]); NEXT(2);
      case Op::LoadThis: {
        Value v = frame->thisValue;
        if (!v.isObject() && !frame->code->isStrict && !v.isEmpty()) {
          v = v.isNullish() ? Value(vm.realm_->global) : Value(toObject(vm, v));
          frame->thisValue = v;
        }
        A = v;
        NEXT(1);
      }
      case Op::LoadCallee: A = frame->function; NEXT(1);
      case Op::LoadNewTarget: A = frame->newTarget; NEXT(1);
      case Op::LoadHome: A = frame->function->homeObject ? Value(frame->function->homeObject) : Value(); NEXT(1);
      case Op::LoadGlobalThis: A = vm.realm_->global; NEXT(1);
      case Op::Arguments: A = makeArguments(vm, *frame, pc[2] ? ENV(pc[1]) : nullptr, pc[2] != 0); NEXT(3);
      case Op::Rest: {
        const uint32_t from = std::min(pc[1], frame->argumentCount);
        A = vm.arrayFrom(frame->arguments + from, frame->argumentCount - from);
        NEXT(2);
      }

      case Op::NewEnv:
        A = Value::cell(Environment::make(vm, ENV(pc[1]), static_cast<int32_t>(pc[3]) < 0 ? nullptr : constants[pc[3]].asCell(), pc[2]));
        NEXT(4);
      case Op::CopyEnv: {
        auto* from = static_cast<Environment*>(A.asCell());
        Environment* to = Environment::make(vm, from->parent, from->info, from->count);
        std::copy_n(from->slots(), from->count, to->slots());
        A = Value::cell(to);
        NEXT(1);
      }
      case Op::GetEnv: {
        Environment* e = ENV(pc[1]);
        for (uint32_t i = pc[2]; i > 0; --i) e = e->parent;
        A = e->slots()[pc[3]];
        NEXT(4);
      }
      case Op::GetEnvChecked: {
        Environment* e = ENV(pc[1]);
        for (uint32_t i = pc[2]; i > 0; --i) e = e->parent;
        const Value v = e->slots()[pc[3]];
        if (v.isEmpty()) {
          uninitialised(vm, constants[pc[4]].asString());
          goto exception;
        }
        A = v;
        NEXT(5);
      }
      case Op::PutEnv: {
        Environment* e = ENV(pc[1]);
        for (uint32_t i = pc[2]; i > 0; --i) e = e->parent;
        e->slots()[pc[3]] = A;
        NEXT(4);
      }
      case Op::PutEnvChecked: {
        Environment* e = ENV(pc[1]);
        for (uint32_t i = pc[2]; i > 0; --i) e = e->parent;
        if (e->slots()[pc[3]].isEmpty()) {
          uninitialised(vm, constants[pc[4]].asString());
          goto exception;
        }
        e->slots()[pc[3]] = A;
        NEXT(5);
      }
      case Op::GetImport: {
        Environment* e = ENV(pc[1]);
        for (uint32_t i = pc[2]; i > 0; --i) e = e->parent;
        Value v = e->slots()[pc[3]];
        if (v.isInternal()) {
          const auto* i = static_cast<ImportReference*>(v.asCell());
          v = i->environment->slots()[i->slot];
        }
        if (v.isEmpty()) {
          uninitialised(vm, constants[pc[4]].asString());
          goto exception;
        }
        A = v;
        NEXT(5);
      }
      case Op::CheckTdz:
        if (A.isEmpty()) [[unlikely]] {
          uninitialised(vm, constants[pc[1]].asString());
          goto exception;
        }
        NEXT(2);
      case Op::ThrowConst:
        vm.throwTypeError("'" + constants[pc[1]].asString()->toUtf8() + "' is constant");
        goto exception;

      case Op::GetGlobal: {
        Cache& c = frame->code->caches[pc[2]];
        if (c.kind == Cache::Own && c.shape == vm.realm_->global->shape() && c.epoch == vm.realm_->bindingsVersion) {
          A = vm.realm_->global->slot(c.slot);
        } else if (c.kind == Cache::Binding && frame->function && !c.binding->value.isEmpty()) {
          A = c.binding->value;
        } else {
          const Value v = getGlobal(vm, vm.key(constants[pc[1]].asString()), &c, false);
          CHECK();
          A = v;
        }
        NEXT(3);
      }
      case Op::TypeofGlobal: {
        const Value v = getGlobal(vm, vm.key(constants[pc[1]].asString()), nullptr, true);
        CHECK();
        A = v;
        NEXT(2);
      }
      case Op::PutGlobal: {
        Cache& c = frame->code->caches[pc[2]];
        Object* g = vm.realm_->global;
        if (c.kind == Cache::Own && c.shape == g->shape() && c.epoch == vm.realm_->bindingsVersion) {
          g->slot(c.slot) = A;
          NEXT(3);
        }
        const PropertyKey key = vm.key(constants[pc[1]].asString());
        putGlobal(vm, key, A, frame->code->isStrict);
        CHECK();
        uint8_t attributes = 0;
        const uint32_t slot = key.isIndex() ? PropertyTable::kNotFound : g->findSlot(key, &attributes);
        if (slot != PropertyTable::kNotFound && (attributes & (kAccessor | kWritable)) == kWritable &&
            !vm.realm_->bindings.contains(key.bits())) {
          c.kind = Cache::Own;
          c.shape = g->shape();
          c.slot = slot;
          c.epoch = vm.realm_->bindingsVersion;
          g->shape()->isCached = true;
        }
        NEXT(3);
      }
      case Op::InitGlobal: {
        const auto it = vm.realm_->bindings.find(vm.key(constants[pc[1]].asString()).bits());
        if (it != vm.realm_->bindings.end()) it->second->value = A;
        NEXT(2);
      }
      case Op::DeleteGlobal: {
        const PropertyKey key = vm.key(constants[pc[1]].asString());
        bool ok = !vm.realm_->bindings.contains(key.bits());
        if (ok) {
          ok = vm.realm_->global->deleteProperty(vm, key);
          CHECK();
          if (ok) vm.realm_->varNames.erase(constants[pc[1]].asString());
        }
        A = ok;
        NEXT(2);
      }
      case Op::HasGlobal: {
        const PropertyKey key = vm.key(constants[pc[1]].asString());
        const bool has = vm.realm_->bindings.contains(key.bits()) || vm.realm_->global->hasProperty(vm, key);
        CHECK();
        A = has;
        NEXT(2);
      }
      case Op::CheckedPutGlobal: {
        const PropertyKey key = vm.key(constants[pc[1]].asString());
        if (!C.asBool()) {
          vm.throwReferenceError("'" + key.toUtf8() + "' is not defined");
        } else {
          putGlobal(vm, key, A, true);
        }
        CHECK();
        NEXT(3);
      }
      case Op::DeclareGlobals: declareGlobals(vm, frame->code->declarations[pc[1]]); CHECK(); NEXT(2);
      case Op::DeclareGlobalFunction: declareGlobalFunction(vm, constants[pc[1]].asString(), A, false); CHECK(); NEXT(2);
      case Op::DeclareEval: declareEval(vm, frame->code->declarations[pc[1]], frame->environment); CHECK(); NEXT(2);
      case Op::DeclareEvalFunction: declareEvalFunction(vm, constants[pc[1]].asString(), A, frame->environment); CHECK(); NEXT(2);

      case Op::DynGet:
      case Op::DynTypeof:
      case Op::DynGetThis: {
        const Op op = static_cast<Op>(pc[0] & 0xFF);
        String* name = constants[pc[2]].asString();
        Binding b;
        findBinding(vm, ENV(pc[1]), name, b);
        CHECK();
        const Value v = readBinding(vm, b, name, op == Op::DynTypeof, frame->code->isStrict);
        CHECK();
        A = v;
        if (op == Op::DynGetThis) (&A)[1] = b.isWith ? Value(b.object) : Value();
        NEXT(3);
      }
      case Op::DynResolve: {
        Binding b;
        findBinding(vm, ENV(pc[1]), constants[pc[2]].asString(), b);
        CHECK();
        A = bindingToReference(b);
        NEXT(3);
      }
      case Op::DynPut: putReference(vm, B, constants[pc[2]].asString(), A, frame->code->isStrict); CHECK(); NEXT(3);
      case Op::DynGetFrom: {
        String* name = constants[pc[2] & 0x7FFFFFFF].asString();
        Binding b;
        const bool isReference = pc[2] >> 31;
        if (isReference) {
          b = referenceToBinding(B, name);
        } else {
          findBinding(vm, ENV(pc[1]), name, b);
          CHECK();
        }
        const Value v = readBinding(vm, b, name, false, frame->code->isStrict, !isReference);
        CHECK();
        A = v;
        NEXT(3);
      }
      case Op::DynDelete: {
        Binding b;
        String* name = constants[pc[2]].asString();
        findBinding(vm, ENV(pc[1]), name, b);
        CHECK();
        bool ok = b.kind != Binding::Slot;
        if (b.kind == Binding::Object) ok = b.object->deleteProperty(vm, vm.key(name));
        if (b.kind == Binding::Global) {
          ok = !vm.realm_->bindings.contains(vm.key(name).bits()) && vm.realm_->global->deleteProperty(vm, vm.key(name));
          if (ok) vm.realm_->varNames.erase(name);
        }
        CHECK();
        A = ok;
        NEXT(3);
      }
      case Op::DynInit: {
        Binding b;
        findBinding(vm, ENV(pc[1]), constants[pc[2]].asString(), b);
        CHECK();
        if (b.kind == Binding::Slot) b.environment->slots()[b.entry.slot] = A;
        NEXT(3);
      }
      case Op::With: {
        Object* o = toObject(vm, B);
        CHECK();
        auto* info = vm.heap().make<ScopeInfo>();
        info->kind = ScopeKind::With;
        Environment* e = Environment::make(vm, ENV(pc[2]), info, 1);
        e->slots()[0] = o;
        A = Value::cell(e);
        NEXT(3);
      }

      case Op::GetProperty: {
        const Value base = B;
        Cache& c = frame->code->caches[pc[3]];
        if (base.isObject() && c.shape == base.asObject()->shape()) {
          if (c.kind == Cache::Own) {
            const Value v = base.asObject()->slot(c.slot);
            if (!v.isInternal()) [[likely]] {
              A = v;
              NEXT(4);
            }
          } else if (c.kind == Cache::Prototype && c.epoch == vm.prototypeEpoch_) {
            const Value v = fromSlot(vm, c.holder->slot(c.slot), base);
            CHECK();
            A = v;
            NEXT(4);
          }
        }
        const Value v = getNamed(vm, base, vm.key(constants[pc[2]].asString()), c);
        CHECK();
        A = v;
        NEXT(4);
      }
      case Op::PutProperty: {
        const Value base = A;
        Cache& c = frame->code->caches[pc[3]];
        if (base.isObject() && c.shape == base.asObject()->shape()) {
          if (c.kind == Cache::Own) {
            base.asObject()->slot(c.slot) = C;
            NEXT(4);
          }
          if (c.kind == Cache::Add && c.epoch == vm.prototypeEpoch_) {
            base.asObject()->addSlot(vm, c.next, C);
            NEXT(4);
          }
        }
        putNamed(vm, base, vm.key(constants[pc[1]].asString()), C, c, frame->code->isStrict);
        CHECK();
        NEXT(4);
      }
      case Op::GetIndex: {
        const Value v = getIndexed(vm, B, C);
        CHECK();
        A = v;
        NEXT(3);
      }
      case Op::PutIndex: putIndexed(vm, A, B, C, frame->code->isStrict); CHECK(); NEXT(3);
      case Op::DeleteIndex: {
        Object* o = B.isObject() ? B.asObject() : nullptr;
        if (!o) {
          o = toObject(vm, B);
          CHECK();
        }
        const PropertyKey key = toPropertyKey(vm, C);
        CHECK();
        const bool ok = o->deleteProperty(vm, key);
        CHECK();
        if (!ok && frame->code->isStrict) {
          vm.throwTypeError("cannot delete property '" + key.toUtf8() + "'");
          goto exception;
        }
        A = ok;
        NEXT(3);
      }
      case Op::GetSuper:
      case Op::PutSuper: {
        const bool isGet = static_cast<Op>(pc[0] & 0xFF) == Op::GetSuper;
        const Value base = isGet ? B : A;
        Object* parent = base.isObject() ? base.asObject() : nullptr;
        const PropertyKey key = toPropertyKey(vm, isGet ? C : B);
        CHECK();
        if (!parent) {
          vm.throwTypeError("there is nothing that 'super' could be");
          goto exception;
        }
        if (isGet) {
          const Value v = parent->get(vm, key, D);
          CHECK();
          A = v;
        } else {
          const bool ok = parent->set(vm, key, C, D);
          CHECK();
          if (!ok && frame->code->isStrict) {
            vm.throwTypeError("cannot set property '" + key.toUtf8() + "'");
            goto exception;
          }
        }
        NEXT(4);
      }
      case Op::DeleteSuper: vm.throwReferenceError("cannot delete a property of 'super'"); goto exception;
      case Op::NewPrivateName: A = vm.privateName(constants[pc[1]].asString()); NEXT(2);
      case Op::GetPrivate: {
        const Value v = getPrivate(vm, B, C.asSymbol());
        CHECK();
        A = v;
        NEXT(3);
      }
      case Op::PutPrivate: putPrivate(vm, A, B.asSymbol(), C); CHECK(); NEXT(3);
      case Op::HasPrivate: {
        if (!B.isObject()) {
          vm.throwTypeError("the right side of 'in' is not an object");
          goto exception;
        }
        Value v;
        uint8_t attributes = 0;
        A = B.asObject()->getDirect(C.asSymbol(), v, attributes);
        NEXT(3);
      }
      case Op::DefinePrivate: definePrivate(vm, A, B.asSymbol(), C, kWritable); CHECK(); NEXT(3);
      case Op::DefinePrivateMethod: definePrivate(vm, A, B.asSymbol(), C, pc[3]); CHECK(); NEXT(4);

      case Op::InitProperty: {
        Object* o = A.asObject();
        Cache& c = frame->code->caches[pc[3]];
        if (c.kind == Cache::Add && c.shape == o->shape()) {
          o->addSlot(vm, c.next, C);
          NEXT(4);
        }
        Shape* const before = o->shape();
        o->setDirect(vm, vm.key(constants[pc[1]].asString()), C);
        Shape* const after = o->shape();
        if (after != before && !after->isUnique() && !before->isUnique()) {
          c.kind = Cache::Add;
          c.shape = before;
          c.next = after;
        }
        NEXT(4);
      }
      case Op::InitIndex: {
        const PropertyKey key = toPropertyKey(vm, B);
        CHECK();
        A.asObject()->createDataOrThrow(vm, key, C);
        CHECK();
        NEXT(3);
      }
      case Op::InitMethod: {
        const PropertyKey key = toPropertyKey(vm, B);
        const uint32_t how = pc[3];
        PropertyDescriptor d;
        d.hasEnumerable = d.hasConfigurable = d.configurable = true;
        d.enumerable = how & 4;
        if (how & 1) {
          d.getter = C;
          d.hasGet = true;
        } else if (how & 2) {
          d.setter = C;
          d.hasSet = true;
        } else {
          d.value = C;
          d.hasValue = d.hasWritable = d.writable = true;
        }
        A.asObject()->defineOrThrow(vm, key, d);
        CHECK();
        NEXT(4);
      }
      case Op::InitSpread: {
        const ValueList none(vm);
        copyDataProperties(vm, A.asObject(), B, none);
        CHECK();
        NEXT(2);
      }
      case Op::InitProto:
        if (B.isObject() || B.isNull()) A.asObject()->setPrototype(vm, B.isNull() ? nullptr : B.asObject());
        NEXT(2);
      case Op::ObjectRest: {
        ValueList keys(vm);
        for (uint32_t i = 0; i < pc[2]; ++i) keys.push(r[pc[3] + i]);
        Object* o = vm.object();
        copyDataProperties(vm, o, B, keys);
        CHECK();
        A = o;
        NEXT(4);
      }
      case Op::ArrayPush: static_cast<Array*>(A.asObject())->push(B); NEXT(2);
      case Op::ArrayHole: static_cast<Array*>(A.asObject())->push(Value::empty()); NEXT(1);
      case Op::ArraySpread: {
        auto* a = static_cast<Array*>(A.asObject());
        iterate(vm, B, [&](Value v) {
          a->push(v);
          return (a->length() & 0xFFF) != 0 || vm.checkLimits();
        });
        CHECK();
        NEXT(2);
      }
      case Op::ToPropertyKey: {
        const PropertyKey key = toPropertyKey(vm, B);
        CHECK();
        A = key.toValue(vm);
        NEXT(2);
      }
      case Op::ToKeyOf: {
        // Of something that is read and then written.
        if (B.isNullish()) {
          vm.throwTypeError("cannot read a property of " + describe(B));
          goto exception;
        }
        if (C.isObject()) {
          const PropertyKey key = toPropertyKey(vm, C);
          CHECK();
          A = key.toValue(vm);
        } else {
          A = C;
        }
        NEXT(3);
      }
      case Op::SetFunctionName: {
        const auto* f = as<ScriptFunction>(A);
        const FunctionKind k = f->code->kind;
        setFunctionName(vm, A.asObject(), toPropertyKey(vm, B), k == FunctionKind::Getter ? "get" : k == FunctionKind::Setter ? "set" : nullptr);
        NEXT(2);
      }
      case Op::SetHome: static_cast<ScriptFunction*>(A.asObject())->homeObject = B.asObject(); NEXT(2);
      case Op::NewObject: A = vm.object(); NEXT(1);
      case Op::NewArray: {
        Array* a = vm.array();
        a->elements().reserve(pc[1]);
        A = a;
        NEXT(2);
      }
      case Op::NewRegExp: A = makeRegExp(vm, constants[pc[1]].asString(), constants[pc[2]].asString()); CHECK(); NEXT(3);
      case Op::Closure: A = makeFunction(vm, frame->code->functions[pc[1]], ENV(pc[2])); NEXT(3);
      case Op::Class:
        makeClass(vm, &A, static_cast<int32_t>(pc[1]) < 0 ? nullptr : &B, frame->code->functions[pc[2]], ENV(pc[3]));
        CHECK();
        NEXT(4);
      case Op::SetFields: static_cast<ScriptFunction*>(A.asObject())->fields = static_cast<ScriptFunction*>(B.asObject()); NEXT(2);
      case Op::InitFields: runFields(vm, A, B); CHECK(); NEXT(2);
      case Op::Template: A = templateObject(vm, frame->code, pc[1]); NEXT(2);

      case Op::Add: {
        const Value a = B, b = C;
        int32_t sum = 0;
        if (a.isInt() && b.isInt() && !__builtin_add_overflow(a.asInt(), b.asInt(), &sum)) {
          A = sum;
        } else {
          const Value v = add(vm, a, b);
          CHECK();
          A = v;
        }
        NEXT(3);
      }
      case Op::Sub: {
        constexpr BinaryOp kind = BinaryOp::Sub;
        int32_t n = 0;
        ARITHMETIC(if (a.isInt() && b.isInt() && !__builtin_sub_overflow(a.asInt(), b.asInt(), &n)) { A = n; NEXT(3); }, x - y)
      }
      case Op::Mul: {
        constexpr BinaryOp kind = BinaryOp::Mul;
        int32_t n = 0;
        ARITHMETIC(if (a.isInt() && b.isInt() && !__builtin_mul_overflow(a.asInt(), b.asInt(), &n) && n != 0) { A = n; NEXT(3); }, x * y)
      }
      case Op::Div: {
        constexpr BinaryOp kind = BinaryOp::Div;
        ARITHMETIC(, x / y)
      }
      case Op::Mod: {
        constexpr BinaryOp kind = BinaryOp::Mod;
        ARITHMETIC(if (a.isInt() && b.isInt() && a.asInt() > 0 && b.asInt() > 0) { A = a.asInt() % b.asInt(); NEXT(3); }, modulo(x, y))
      }
      case Op::Exp: {
        constexpr BinaryOp kind = BinaryOp::Exp;
        ARITHMETIC(, power(x, y))
      }
      case Op::BitAnd: {
        constexpr BinaryOp kind = BinaryOp::BitAnd;
        BITWISE(x & y)
      }
      case Op::BitOr: {
        constexpr BinaryOp kind = BinaryOp::BitOr;
        BITWISE(x | y)
      }
      case Op::BitXor: {
        constexpr BinaryOp kind = BinaryOp::BitXor;
        BITWISE(x ^ y)
      }
      case Op::Shl: {
        constexpr BinaryOp kind = BinaryOp::Shl;
        BITWISE(static_cast<int32_t>(static_cast<uint32_t>(x) << (y & 31)))
      }
      case Op::Shr: {
        constexpr BinaryOp kind = BinaryOp::Shr;
        BITWISE(x >> (y & 31))
      }
      case Op::UShr: {
        constexpr BinaryOp kind = BinaryOp::UShr;
        BITWISE(Value::number(static_cast<uint32_t>(x) >> (y & 31)))
      }

      case Op::Equal:
      case Op::NotEqual: {
        const bool is = looseEquals(vm, B, C);
        CHECK();
        A = is == (static_cast<Op>(pc[0] & 0xFF) == Op::Equal);
        NEXT(3);
      }
      case Op::StrictEqual: A = strictEquals(B, C); NEXT(3);
      case Op::StrictNotEqual: A = !strictEquals(B, C); NEXT(3);
      case Op::Less: COMPARE(<, o == Order::Less)
      case Op::LessEqual: COMPARE(<=, o == Order::Less || o == Order::Equal)
      case Op::Greater: COMPARE(>, o == Order::Greater)
      case Op::GreaterEqual: COMPARE(>=, o == Order::Greater || o == Order::Equal)
      case Op::In: {
        if (!C.isObject()) {
          vm.throwTypeError("the right side of 'in' is not an object");
          goto exception;
        }
        const PropertyKey key = toPropertyKey(vm, B);
        CHECK();
        const bool has = C.asObject()->hasProperty(vm, key);
        CHECK();
        A = has;
        NEXT(3);
      }
      case Op::InstanceOf: {
        const bool is = instanceOf(vm, B, C);
        CHECK();
        A = is;
        NEXT(3);
      }
      case Op::Negate: {
        const Value v = toNumeric(vm, B);
        CHECK();
        const Value n = v.isBigInt() ? negateBigInt(vm, v) : Value::number(-v.asNumber());
        CHECK();
        A = n;
        NEXT(2);
      }
      case Op::ToNumber: {
        const double d = toNumber(vm, B);
        CHECK();
        A = Value::number(d);
        NEXT(2);
      }
      case Op::Not: A = !toBoolean(B); NEXT(2);
      case Op::BitNot: {
        const Value v = toNumeric(vm, B);
        CHECK();
        const Value n = v.isBigInt() ? notBigInt(vm, v) : Value(~toInt32(v.asNumber()));
        CHECK();
        A = n;
        NEXT(2);
      }
      case Op::Typeof: A = typeOf(vm, B); NEXT(2);
      case Op::ToNumeric: {
        const Value v = toNumeric(vm, B);
        CHECK();
        A = v;
        NEXT(2);
      }
      case Op::Increment:
      case Op::Decrement: {
        const int32_t by = static_cast<Op>(pc[0] & 0xFF) == Op::Increment ? 1 : -1;
        int32_t n = 0;
        if (B.isInt() && !__builtin_add_overflow(B.asInt(), by, &n)) {
          A = n;
          NEXT(2);
        }
        const Value v = toNumeric(vm, B);
        CHECK();
        const Value next = v.isBigInt() ? addToBigInt(vm, v, by) : Value::number(v.asNumber() + by);
        CHECK();
        A = next;
        NEXT(2);
      }
      case Op::ToString: {
        String* s = toString(vm, B);
        CHECK();
        A = s;
        NEXT(2);
      }

      case Op::Jump: JUMP_TO(pc[1]); break;
      case Op::Loop:
        if (vm.shouldCheck() || ((++vm.loops_ & 0xFFFF) == 0 && vm.heap_.isOverLimit())) {
          if (!vm.checkLimits()) goto exception;
        }
        JUMP_TO(pc[1]);
        break;
      case Op::JumpTrue: toBoolean(A) ? JUMP_TO(pc[1]) : pc += 2; break;
      case Op::JumpFalse: toBoolean(A) ? pc += 2 : JUMP_TO(pc[1]); break;
      case Op::JumpNullish: A.isNullish() ? JUMP_TO(pc[1]) : pc += 2; break;
      case Op::JumpNotNullish: A.isNullish() ? pc += 2 : JUMP_TO(pc[1]); break;
      case Op::JumpUndefined: A.isUndefined() ? JUMP_TO(pc[1]) : pc += 2; break;
      case Op::JumpNotUndefined: A.isUndefined() ? pc += 2 : JUMP_TO(pc[1]); break;
      case Op::JumpEmpty: A.isEmpty() ? JUMP_TO(pc[1]) : pc += 2; break;
      case Op::JumpIfInt: A.asInt() == static_cast<int32_t>(pc[1]) ? JUMP_TO(pc[2]) : pc += 3; break;
      case Op::JumpNotLess: JUMP_NOT(<, o == Order::Less)
      case Op::JumpNotLessEqual: JUMP_NOT(<=, o == Order::Less || o == Order::Equal)
      case Op::JumpNotGreater: JUMP_NOT(>, o == Order::Greater)
      case Op::JumpNotGreaterEqual: JUMP_NOT(>=, o == Order::Greater || o == Order::Equal)

      case Op::Call: {
        Value* const base = &B;
        const uint32_t count = pc[2];
        if (auto* f = as<ScriptFunction>(base[0])) {
          if (vm.shouldCheck() && !vm.checkLimits()) goto exception;
          if (!push(vm, f, base + 2, count, base[1], Value(), base + 2)) goto exception;
          vm.currentFrame().resultRegister = pc[0] >> 8;
          frame->pc = pc + 3;
          RELOAD();
          break;
        }
        const Value v = call(vm, base[0], base[1], base + 2, count);
        CHECK();
        A = v;
        NEXT(3);
      }
      case Op::CallSpread: {
        Value* const base = &B;
        auto* list = static_cast<Array*>(base[2].asObject());
        const Value v = call(vm, base[0], base[1], list->elements().begin(), list->length());
        CHECK();
        A = v;
        NEXT(2);
      }
      case Op::New: {
        Value* const base = &B;
        const uint32_t count = pc[2];
        if (auto* f = as<ScriptFunction>(base[0]); f && f->isConstructor()) {
          if (vm.shouldCheck() && !vm.checkLimits()) goto exception;
          if (!push(vm, f, base + 2, count, Value(), base[1], base + 2)) goto exception;
          vm.currentFrame().resultRegister = pc[0] >> 8;
          frame->pc = pc + 3;
          RELOAD();
          break;
        }
        const Value v = construct(vm, base[0], base + 2, count, base[1]);
        CHECK();
        A = v;
        NEXT(3);
      }
      case Op::NewSpread: {
        Value* const base = &B;
        auto* list = static_cast<Array*>(base[2].asObject());
        const Value v = construct(vm, base[0], list->elements().begin(), list->length(), base[1]);
        CHECK();
        A = v;
        NEXT(2);
      }
      case Op::DirectEval:
      case Op::DirectEvalSpread: {
        Value* const base = &B;
        const bool isSpread = static_cast<Op>(pc[0] & 0xFF) == Op::DirectEvalSpread;
        const Array* list = isSpread ? static_cast<Array*>(base[2].asObject()) : nullptr;
        const Value* values = list ? list->elements().begin() : base + 2;
        const uint32_t count = list ? list->length() : pc[2];
        Value v;
        if (base[0] == Value(vm.intrinsic(Intrinsic::Eval))) {
          v = evaluate(vm, count > 0 ? values[0] : Value(), true, frame->code->isStrict, ENV(pc[3]), frame->thisValue);
        } else {
          v = call(vm, base[0], base[1], values, count);
        }
        CHECK();
        A = v;
        NEXT(4);
      }
      case Op::SuperConstructor: {
        Object* parent = B.asObject()->getPrototype(vm);
        CHECK();
        // Whether it can be called is looked at after the arguments.
        A = parent ? Value(parent) : Value::null();
        NEXT(2);
      }
      case Op::SuperBase: {
        Object* parent = B.isObject() ? B.asObject()->getPrototype(vm) : nullptr;
        CHECK();
        A = parent ? Value(parent) : Value::null();
        NEXT(2);
      }
      case Op::ForwardConstruct: {
        Object* parent = B.asObject()->getPrototype(vm);
        CHECK();
        if (!parent || !parent->isConstructor()) {
          vm.throwTypeError("the parent class is not a constructor");
          goto exception;
        }
        const Value v = construct(vm, parent, frame->arguments, frame->argumentCount, frame->newTarget);
        CHECK();
        A = v;
        NEXT(2);
      }
      case Op::BindThis:
        if (!A.isEmpty()) {
          vm.throwReferenceError("super() has been called twice");
          goto exception;
        }
        A = B;
        NEXT(2);
      case Op::CheckThis:
        if (A.isEmpty()) {
          vm.throwReferenceError("super() has not been called yet");
          goto exception;
        }
        NEXT(1);
      case Op::Import: {
        const Value v = importModule(vm, frame->code->module, frame->code->source->base, B, C);
        CHECK();
        A = v;
        NEXT(3);
      }
      case Op::ImportMeta: A = importMeta(vm, frame->code->module); NEXT(1);

      case Op::CheckDerived:
        if (!A.isObject()) {
          // The errors come from `new`, outside of the function.
          const bool isWrong = !A.isUndefined() || B.isEmpty();
          if (isWrong && frame->function) vm.realm_ = frame->previousRealm;
          if (!A.isUndefined()) {
            vm.throwTypeError("the constructor of a derived class returned something that is not an object");
            goto exception;
          }
          if (B.isEmpty()) {
            vm.throwReferenceError("super() has not been called");
            goto exception;
          }
          A = B;
        }
        NEXT(2);
      case Op::Return: {
        result = A;
        if (Generator* g = frame->generator) {
          g->state = Generator::State::Completed;
          g->registers.clear();
          if (!frame->code->isGenerator) {
            PromiseObject* p = g->promise;
            const bool isResumed = frame->isResumed;
            resolvePromise(vm, p, result);
            result = isResumed ? Value() : Value(p);
          }
        }
        goto leave;
      }
      case Op::Throw: vm.throwValue(A); goto exception;
      case Op::Catch: A = vm.takeException(); NEXT(1);
      case Op::ThrowType: vm.throwTypeError(constants[pc[1]].asString()->toUtf8()); goto exception;
      case Op::ThrowReference: vm.throwReferenceError(constants[pc[1]].asString()->toUtf8()); goto exception;
      case Op::CheckCoercible:
        if (A.isNullish()) {
          vm.throwTypeError("cannot take " + describe(A) + " apart");
          goto exception;
        }
        NEXT(1);
      case Op::CheckObject:
        if (!A.isObject()) {
          vm.throwTypeError("the result of an iterator is not an object");
          goto exception;
        }
        NEXT(1);

      case Op::GetIterator:
      case Op::GetAsyncIterator: {
        const bool isAsync = static_cast<Op>(pc[0] & 0xFF) == Op::GetAsyncIterator;
        const Iterator it = getIterator(vm, B, isAsync ? IteratorKind::Async : IteratorKind::Sync);
        CHECK();
        Value* const out = &A;
        out[0] = it.object;
        out[1] = it.next;
        out[2] = false;
        NEXT(2);
      }
      case Op::IteratorStep: {
        Value* const at = &B;
        Iterator it{at[0], at[1]};
        Value v;
        const bool found = iteratorStep(vm, it, v);
        at[2] = it.isDone;
        CHECK();
        if (found) {
          A = v;
          NEXT(3);
        }
        JUMP_TO(pc[2]);
        break;
      }
      case Op::IteratorValue: {
        Value* const at = &B;
        Value v;
        if (!at[2].asBool()) {
          Iterator it{at[0], at[1]};
          if (!iteratorStep(vm, it, v)) v = Value();
          at[2] = it.isDone;
          CHECK();
        }
        A = v;
        NEXT(2);
      }
      case Op::IteratorRest: {
        Value* const at = &B;
        Array* a = vm.array();
        if (!at[2].asBool()) {
          Iterator it{at[0], at[1]};
          Value v;
          while (iteratorStep(vm, it, v)) {
            a->push(v);
            if ((a->length() & 0xFFF) == 0 && !vm.checkLimits()) break;
          }
          at[2] = true;
          CHECK();
        }
        A = a;
        NEXT(2);
      }
      case Op::IteratorNext: {
        Value* const at = &B;
        const Value v = call(vm, at[1], at[0], {});
        CHECK();
        A = v;
        NEXT(2);
      }
      case Op::IteratorUnwrap: {
        const Value v = B;
        if (!v.isObject()) {
          vm.throwTypeError("the result of an iterator is not an object");
          goto exception;
        }
        const Value done = v.asObject()->get(vm, vm.names.done);
        CHECK();
        if (toBoolean(done)) {
          JUMP_TO(pc[3]);
          break;
        }
        const Value inner = v.asObject()->get(vm, vm.names.value);
        CHECK();
        A = inner;
        NEXT(4);
      }
      case Op::IteratorClose: {
        Value* const at = &A;
        if (!at[2].asBool()) {
          at[2] = true;
          iteratorClose(vm, {at[0], at[1]});
          CHECK();
        }
        NEXT(1);
      }
      case Op::IteratorCloseQuiet: {
        Value* const at = &A;
        if (!at[2].asBool()) {
          at[2] = true;
          iteratorClose(vm, {at[0], at[1]});
          if (vm.isTerminating_) CHECK();
          if (vm.hasException_) vm.takeException();
        }
        NEXT(1);
      }
      case Op::IteratorReturn: {
        Value* const at = &B;
        const Value method = getMethod(vm, at[0], vm.names.return_);
        CHECK();
        const Value v = method.isUndefined() ? Value::empty() : call(vm, method, at[0], {});
        CHECK();
        A = v;
        NEXT(2);
      }
      case Op::Delegate: {
        const Value v = delegate(vm, &B, C, static_cast<ResumeMode>(D.asInt()), frame->code->isAsync);
        CHECK();
        A = v;
        NEXT(4);
      }
      case Op::IteratorDone: {
        Object* o = B.asObject();
        const Value done = o->get(vm, vm.names.done);
        CHECK();
        if (!toBoolean(done)) {
          JUMP_TO(pc[2]);
          break;
        }
        const Value v = o->get(vm, vm.names.value);
        CHECK();
        A = v;
        NEXT(3);
      }
      case Op::ForIn: {
        Object* o = nullptr;
        if (!B.isNullish()) o = toObject(vm, B);
        CHECK();
        A = Value::cell(vm.heap().make<ForInIterator>(o));
        NEXT(2);
      }
      case Op::ForInNext: {
        Value v;
        const bool found = static_cast<ForInIterator*>(B.asCell())->step(vm, v);
        CHECK();
        if (found) {
          A = v;
          NEXT(3);
        }
        JUMP_TO(pc[2]);
        break;
      }

      case Op::StartGenerator: {
        const bool isAsync = frame->code->isAsync;
        Object* prototype = prototypeFromConstructor(vm, frame->function, isAsync ? Intrinsic::AsyncGeneratorPrototype : Intrinsic::GeneratorPrototype);
        CHECK();
        auto* g = vm.heap().make<Generator>(vm.rootShape(prototype), isAsync ? ObjectClass::AsyncGenerator : ObjectClass::Generator);
        frame->pc = pc + 1;
        frame->generator = g;
        g->frame = *frame;
        g->registers.reserve(frame->code->registers);
        for (uint32_t i = 0; i < frame->code->registers; ++i) g->registers.push(r[i]);
        g->state = Generator::State::Start;
        result = g;
        goto leave;
      }
      case Op::StartAsync: {
        auto* g = vm.heap().make<Generator>(vm.rootShape(nullptr), ObjectClass::Generator);
        frame->generator = g;
        g->state = Generator::State::Running;
        g->promise = newPromise(vm);
        NEXT(1);
      }
      case Op::Yield:
      case Op::Await: {
        const bool isYield = static_cast<Op>(pc[0] & 0xFF) == Op::Yield;
        Generator* g = frame->generator;
        const Value v = A;
        if (!isYield) {
          awaitValue(vm, g, v);
          CHECK();
        }
        g->valueRegister = pc[0] >> 8;
        g->hasModeRegister = isYield;
        if (isYield) {
          g->modeRegister = pc[1];
          g->passesThrows = pc[2] != 0;
        }
        frame->pc = pc + (isYield ? 3 : 1);
        g->frame = *frame;
        g->registers.resize(0);
        g->registers.reserve(frame->code->registers);
        for (uint32_t i = 0; i < frame->code->registers; ++i) g->registers.push(r[i]);
        g->state = isYield ? Generator::State::Yielded : Generator::State::Awaiting;
        if (isYield) {
          result = v;
          if (!frame->code->isAsync && !g->passesThrows) result = vm.iterResult(v, false);
        } else {
          result = frame->isResumed || !g->promise ? Value() : Value(g->promise);
        }
        goto leave;
      }
    }
    continue;

  leave: {
    // `result` goes to whoever has called.
    if (frame->isConstruct && !result.isObject()) result = frame->thisValue;
    const bool isEntry = frame->isEntry;
    const uint32_t to = frame->resultRegister;
    vm.realm_ = frame->previousRealm;
    --vm.frameCount_;
    if (isEntry) return result;
    RELOAD();
    r[to] = result;
    continue;
  }

  exception: {
    const auto at = static_cast<uint32_t>(pc - frame->code->code.data());
    const Handler* handler = nullptr;
    if (!vm.isTerminating_) {
      for (const Handler& h : frame->code->handlers) {
        if (at >= h.from && at < h.to) {
          handler = &h;
          break;
        }
      }
    }
    if (handler) {
      // Caught: the site of the throw is not needed any more.
      if (vm.throwSite_) vm.throwSite_.reset();
      JUMP_TO(handler->target);
      continue;
    }
    // Not caught here: this is where it leaves the frame, and the first frame to let it go is where it was thrown.
    if (!vm.throwSite_ && !vm.isTerminating_) vm.noteThrowSite(frame->code, at);
    if (Generator* g = frame->generator) {
      g->state = Generator::State::Completed;
      g->registers.clear();
      if (!frame->code->isGenerator && !vm.isTerminating_) {
        const bool isResumed = frame->isResumed;
        rejectPromise(vm, g->promise, vm.takeException());
        result = isResumed ? Value() : Value(g->promise);
        goto leave;
      }
    }
    const bool isEntry = frame->isEntry;
    vm.realm_ = frame->previousRealm;
    --vm.frameCount_;
    if (isEntry) return {};
    RELOAD();
    // Back at the call, which is what the handlers are looked up for.
    --pc;
    goto exception;
  }
  }
}

}  // namespace twb::js
