#include "js/builtins/builtins.h"
#include "js/bytecode.h"
#include "js/interpreter.h"
#include "js/module.h"
#include "js/parser.h"
#include "js/vm.h"

// Global objects, and running text in them.
namespace twb::js {

Realm* VM::createRealm() {
  Realm* const before = realm_;
  auto* r = heap_.make<Realm>();
  realm_ = r;
  Object* objectPrototype = heap_.make<Object>(rootShape(nullptr));
  objectPrototype->setFixedPrototype();
  r->set(Intrinsic::ObjectPrototype, objectPrototype);
  r->objectShape = rootShape(objectPrototype);
  r->functionShape = r->objectShape;
  auto* functionPrototype =
      heap_.make<NativeFunction>(r->objectShape, [](VM&, Args&) -> Value { return {}; }, r, false);
  r->set(Intrinsic::FunctionPrototype, functionPrototype);
  r->functionShape = rootShape(functionPrototype);
  functionPrototype->setDirect(*this, names.length, 0, kConfigurable);
  functionPrototype->setDirect(*this, names.name, empty_, kConfigurable);
  auto* arrayPrototype = heap_.make<Array>(r->objectShape);
  r->set(Intrinsic::ArrayPrototype, arrayPrototype);
  r->arrayShape = rootShape(arrayPrototype);
  {
    Object* sample = object();
    sample->setDirect(*this, names.value, Value());
    sample->setDirect(*this, names.done, false);
    r->iterResultShape = sample->shape();
  }
  r->global = heap_.make<GlobalObject>(r->objectShape, r);
  r->global->setDirect(*this, names.globalThis, r->global, kHidden);

  setupObject(*this);
  setupFunction(*this);
  setupError(*this);
  setupSymbol(*this);
  setupIterators(*this);
  setupArray(*this);
  setupString(*this);
  setupNumber(*this);
  setupMath(*this);
  setupJson(*this);
  setupCollections(*this);
  setupPromise(*this);
  setupGenerators(*this);
  setupProxy(*this);
  setupRegExp(*this);
  setupDate(*this);
  setupBuffers(*this);
  setupGlobals(*this);
  setupIntl(*this);
  realm_ = before ? before : r;
  return r;
}

namespace {

Thrown syntaxError(VM& vm, const ParseError& e, const std::string& name) {
  return vm.throwSyntaxError(e.message + " (" + name + ":" + std::to_string(e.line) + ":" + std::to_string(e.column) + ")");
}

// What import() is relative to in code that comes from a string.
std::string baseOfCaller(VM& vm) {
  const Frame* const f = vm.topFrame();
  return f && f->code ? f->code->source->base : "";
}

bool isMutedCaller(VM& vm) {
  const Frame* const f = vm.topFrame();
  return f && f->code && f->code->source->isMuted;
}

}  // namespace

Value VM::runScript(std::u16string text, const std::string& name, bool isMuted) {
  Cell* const code = compileScript(std::move(text), name, isMuted);
  return code ? runCompiled(code) : Value();
}

Cell* VM::compileScript(std::u16string text, const std::string& name, bool isMuted) {
  auto* source = heap_.make<Source>(std::move(text), name);
  source->isMuted = isMuted;
  ParseError error;
  const auto program = parseProgram(*this, source->text, ProgramKind::Script, {}, error);
  if (!program) return throwSyntaxErrorAt(error.message, name, error.line, error.column), nullptr;
  CodeBlock* const code = compile(*this, *program, source, nullptr, nullptr, nullptr);
  return hasException_ ? nullptr : code;
}

Value VM::runCompiled(Cell* script) { return runCode(static_cast<CodeBlock*>(script), nullptr, realm_->global); }

Thrown VM::throwSyntaxErrorAt(const std::string& message, const std::string& name, uint32_t line, uint32_t column) {
  const std::string place = name + ":" + std::to_string(line) + ":" + std::to_string(column);
  Object* const e = makeError(ErrorType::SyntaxError, message + " (" + place + ")");
  const std::string rest = stackTrace();
  if (e) e->setDirect(*this, names.stack, string("    at " + place + (rest.empty() ? "" : "\n") + rest), kHidden);
  return throwValue(e);
}

Value VM::runScriptUtf8(std::string_view text, const std::string& name) { return runScript(fromUtf8(text), name); }

Value evaluate(VM& vm, Value text, bool isDirect, bool isStrictCaller, Environment* env, Value thisValue) {
  const String* const code_ = text.isString() ? text.asString() : vm.host().codeOf(vm, text);
  if (!code_) return text;
  std::u16string source = code_->toU16();
  if (!vm.host().allowsCode(vm, {source, false, !text.isString()})) return {};
  EvalContext context;
  context.isDirect = isDirect;
  context.isStrict = isDirect && isStrictCaller;
  bool hasFunction = false;
  for (Environment* e = isDirect ? env : nullptr; e; e = e->parent) {
    const auto* info = static_cast<ScopeInfo*>(e->info);
    if (!info) continue;
    for (const auto& [name, entry] : info->names) {
      if (name->length() > 0 && (*name)[0] == '#') context.privateNames.push_back(name);
    }
    if (info->isFunction && !hasFunction) {
      hasFunction = true;
      context.allowNewTarget = true;
      context.allowSuperProperty = info->functionKind != FunctionKind::Normal;
      context.allowSuperCall = info->functionKind == FunctionKind::DerivedConstructor;
      context.forbidArguments = info->functionKind == FunctionKind::FieldInit;
    }
  }
  auto* const all = vm.heap().make<Source>(std::move(source), "eval", baseOfCaller(vm));
  all->isMuted = isMutedCaller(vm);
  ParseError error;
  const auto program = parseProgram(vm, all->text, ProgramKind::Eval, context, error);
  if (!program) return syntaxError(vm, error, "eval");
  TRY(CodeBlock* code, compile(vm, *program, all, nullptr, nullptr, nullptr));
  return vm.runCode(code, isDirect ? env : nullptr, thisValue);
}

Value functionFromText(VM& vm, Args& args, bool isAsync, bool isGenerator) {
  const uint32_t count = args.count > 0 ? args.count - 1 : 0;
  StringBuilder parameters;
  bool isTrusted = args.count > 0;
  const auto textOf = [&](Value v) -> String* {
    if (String* code = vm.host().codeOf(vm, v)) return code;
    isTrusted = false;
    return toString(vm, v);
  };
  for (uint32_t i = 0; i < count; ++i) {
    TRY(const String* s, textOf(args[i]));
    if (i > 0) parameters.add(u',');
    parameters.add(s);
  }
  String* body = vm.emptyString();
  if (args.count > 0) {
    TRY(body, textOf(args[count]));
  }
  TRY(const String* list, parameters.finish(vm));
  const std::u16string parameterText = list->toU16(), bodyText = u"\n" + body->toU16() + u"\n";
  std::u16string text = isAsync ? u"async function" : u"function";
  if (isGenerator) text += u'*';
  text += u" anonymous(" + parameterText + u"\n) {" + bodyText + u"}";
  if (!vm.host().allowsCode(vm, {text, true, isTrusted})) return {};
  auto* source = vm.heap().make<Source>(std::move(text), "anonymous", baseOfCaller(vm));
  source->isMuted = isMutedCaller(vm);
  ParseError error;
  const auto program = parseFunction(vm, source->text, parameterText, bodyText, isAsync, isGenerator, error);
  if (!program) return syntaxError(vm, error, "anonymous");
  TRY(CodeBlock* code, compile(vm, *program, source, nullptr, nullptr, nullptr));
  TRY(const Value f, vm.runCode(code, nullptr, Value()));
  const Intrinsic prototype = isAsync ? isGenerator ? Intrinsic::AsyncGeneratorFunctionPrototype : Intrinsic::AsyncFunctionPrototype
                              : isGenerator ? Intrinsic::GeneratorFunctionPrototype
                                            : Intrinsic::FunctionPrototype;
  if (args.isConstruct() && args.newTarget != Value(args.callee)) {
    TRY(Object* p, prototypeFromConstructor(vm, args.newTarget, prototype));
    f.asObject()->setPrototype(vm, p);
  }
  return f;
}

Object* templateObject(VM& vm, CodeBlock* code, uint32_t constant) {
  // The first time there is a list of cooked and raw strings; then the object.
  Value& c = code->constants[constant];
  auto* list = static_cast<Array*>(c.asObject());
  if (!list->isFlagExtensible()) return list;
  Array *cooked = vm.array(), *raw = vm.array();
  for (uint32_t i = 0; i < list->length(); i += 2) {
    cooked->push(list->elements()[i]);
    raw->push(list->elements()[i + 1]);
  }
  setIntegrity(vm, raw, true);
  cooked->setDirect(vm, vm.names.raw, raw, kNone);
  setIntegrity(vm, cooked, true);
  c = cooked;
  return cooked;
}

// ---- Arguments ----

Object* makeArguments(VM& vm, const Frame& frame, Environment* env, bool isMapped) {
  auto* o = vm.heap().make<ArgumentsObject>(vm.realm()->objectShape);
  for (uint32_t i = 0; i < frame.argumentCount; ++i) o->elements().push(frame.arguments[i]);
  o->setDirect(vm, vm.names.length, Value::number(frame.argumentCount), kHidden);
  if (isMapped) {
    // The parameters get their values right after this, from the same place.
    o->setDirect(vm, vm.names.callee, frame.function, kHidden);
    o->map(env, frame.code->mappedSlots, frame.argumentCount);
  } else {
    const Value thrower = vm.intrinsic(Intrinsic::ThrowTypeError);
    o->setDirect(vm, vm.names.callee, Value::cell(vm.heap().make<Accessor>(thrower, thrower)), kAccessor);
  }
  o->setDirect(vm, vm.symbols.iterator, vm.intrinsic(Intrinsic::ArrayValues), kHidden);
  return o;
}

bool ArgumentsObject::getOwnProperty(VM& vm, PropertyKey key, PropertyDescriptor& out) {
  if (!Object::getOwnProperty(vm, key, out)) return false;
  if (const Value* v = mapped(key)) out.value = *v;
  return true;
}

bool ArgumentsObject::defineOwnProperty(VM& vm, PropertyKey key, const PropertyDescriptor& d) {
  Value* v = mapped(key);
  PropertyDescriptor change = d;
  if (v && d.hasWritable && !d.writable && !d.hasValue && !d.isAccessor()) {
    change.value = *v;
    change.hasValue = true;
  }
  // Leaves the mapping out of the comparison with the old value.
  if (v) {
    Value stored;
    uint8_t attributes = 0;
    if (getDirect(key, stored, attributes)) setElement(vm, key.index(), *v, attributes);
  }
  std::vector<int32_t> mapping;
  std::swap(mapping, slots);
  const bool ok = Object::defineOwnProperty(vm, key, change);
  std::swap(mapping, slots);
  if (!ok) return false;
  if (!v) return true;
  if (d.isAccessor()) {
    slots[key.index()] = -1;
    return true;
  }
  if (d.hasValue) *v = d.value;
  if (d.hasWritable && !d.writable) slots[key.index()] = -1;
  return true;
}

Value ArgumentsObject::get(VM& vm, PropertyKey key, Value receiver) {
  if (const Value* v = mapped(key)) return *v;
  Value stored;
  uint8_t attributes = 0;
  if (getDirect(key, stored, attributes) && !(attributes & kAccessor)) return stored;
  return Object::get(vm, key, receiver);
}

bool ArgumentsObject::set(VM& vm, PropertyKey key, Value value, Value receiver) {
  if (receiver == Value(this)) {
    if (Value* v = mapped(key)) *v = value;
  }
  PropertyDescriptor own;
  const bool found = getOwnProperty(vm, key, own);
  return ordinarySetWithOwn(vm, key, value, receiver, found, own);
}

bool ArgumentsObject::deleteProperty(VM& vm, PropertyKey key) {
  if (!Object::deleteProperty(vm, key)) return false;
  if (mapped(key)) slots[key.index()] = -1;
  return true;
}

}  // namespace twb::js
