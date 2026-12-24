#include "js/regexp.h"

#include <cmath>
#include <unordered_map>

#include "js/builtins/builtins.h"
#include "js/numbers.h"

namespace twb::js {
namespace {

using CompiledRef = std::shared_ptr<const regexp::Compiled>;

// Patterns in loops are the same again and again.
CompiledRef compiled(VM& vm, const Chars& source, uint8_t flags) {
  thread_local std::unordered_map<std::u16string, CompiledRef> cache;
  std::u16string key = source.toU16();
  key += static_cast<char16_t>(flags);
  const auto it = cache.find(key);
  if (it != cache.end()) return it->second;
  std::string problem;
  regexp::CompiledPtr made = regexp::compile(source, flags, problem);
  if (!made) return vm.throwSyntaxError("invalid regular expression: " + problem);
  if (cache.size() >= 500) cache.clear();
  return cache[key] = CompiledRef(std::move(made));
}

bool initialize(VM& vm, RegExpObject* r, String* source, String* flags) {
  uint8_t bits = 0;
  if (!regexp::parseFlags(flags->chars(), bits)) return vm.throwSyntaxError("invalid flags '" + flags->toUtf8() + "'");
  CompiledRef c = compiled(vm, source->chars(), bits);
  if (!c) return false;
  r->compiled = std::move(c);
  r->flags = bits;
  r->source = source;
  r->flagText = flags;
  return r->put(vm, vm.names.lastIndex, 0);
}

RegExpObject* allocate(VM& vm, Shape* shape) {
  auto* r = vm.heap().make<RegExpObject>(shape);
  r->realm = vm.realm();
  r->setDirect(vm, vm.names.lastIndex, 0, kWritable);
  return r;
}

Value construct(VM& vm, Args& args) {
  const Value pattern = args[0], flags = args[1];
  TRY(const bool isPattern, isRegExp(vm, pattern));
  if (!args.isConstruct()) {
    args.newTarget = args.callee;
    if (isPattern && flags.isUndefined()) {
      TRY(const Value c, pattern.asObject()->get(vm, vm.names.constructor));
      if (sameValue(c, args.callee)) return pattern;
    }
  }
  Value source = pattern, letters = flags;
  if (const auto* r = as<RegExpObject>(pattern)) {
    source = r->source;
    if (flags.isUndefined()) letters = r->flagText;
  } else if (isPattern) {
    TRY(source, pattern.asObject()->get(vm, vm.names.source));
    if (flags.isUndefined()) {
      TRY(letters, pattern.asObject()->get(vm, vm.names.flags));
    }
  }
  TRY(Shape* shape, shapeForNew(vm, args, Intrinsic::RegExpPrototype));
  RegExpObject* r = allocate(vm, shape);
  TRY(String* s, source.isUndefined() ? vm.emptyString() : toString(vm, source));
  TRY(String* f, letters.isUndefined() ? vm.emptyString() : toString(vm, letters));
  TRY_VOID(initialize(vm, r, s, f));
  return r;
}

// The value of the `lastIndex` property.
double lastIndex(VM& vm, Object* r) {
  TRY(const Value v, r->get(vm, vm.names.lastIndex));
  return toLength(vm, v);
}
bool setLastIndex(VM& vm, Object* r, double n) { return r->put(vm, vm.names.lastIndex, Value::number(n)); }

double advance(const String* s, double index, bool isUnicode) {
  if (!isUnicode || index + 1 >= s->length()) return index + 1;
  auto at = static_cast<size_t>(index);
  s->chars().codePointAt(at);
  return static_cast<double>(at);
}

Value execute(VM& vm, RegExpObject* r, String* s) {
  TRY(double from, lastIndex(vm, r));
  const uint8_t flags = r->flags;
  const bool remembers = flags & (regexp::kGlobal | regexp::kSticky);
  if (!remembers) from = 0;
  if (from > s->length()) {
    TRY_VOID(setLastIndex(vm, r, 0));
    return Value::null();
  }
  // In the middle of a pair stands for the whole pair.
  if ((flags & (regexp::kUnicode | regexp::kUnicodeSets)) && from > 0 && from < s->length()) {
    const auto i = static_cast<uint32_t>(from);
    if (((*s)[i] & 0xFC00) == 0xDC00 && ((*s)[i - 1] & 0xFC00) == 0xD800) --from;
  }
  const CompiledRef c = r->compiled;
  std::vector<int32_t> captures;
  const regexp::Result result = regexp::run(*c, s->chars(), static_cast<size_t>(from), flags & regexp::kSticky, captures,
                                            [&] { return vm.checkLimits(); });
  if (result == regexp::Result::Interrupted) return {};
  if (result == regexp::Result::OutOfMemory) return vm.throwRangeError("the regular expression needs too much memory");
  if (result == regexp::Result::NoMatch) {
    if (remembers) {
      TRY_VOID(setLastIndex(vm, r, 0));
    }
    return Value::null();
  }
  if (remembers) {
    TRY_VOID(setLastIndex(vm, r, captures[1]));
  }
  const uint32_t n = regexp::groupCount(*c);
  const bool hasIndices = flags & regexp::kHasIndices;
  Array *out = vm.array(), *indices = hasIndices ? vm.array() : nullptr;
  for (uint32_t i = 0; i < n; ++i) {
    const int32_t a = captures[2 * i], b = captures[2 * i + 1];
    const bool found = a >= 0 && b >= 0;
    out->push(found ? Value(vm.substring(s, static_cast<uint32_t>(a), static_cast<uint32_t>(b))) : Value());
    if (indices) indices->push(found ? Value(vm.arrayFrom({a, b})) : Value());
  }
  out->setDirect(vm, vm.names.index, captures[0]);
  out->setDirect(vm, vm.names.input, s);
  Value groups, groupIndices;
  if (!regexp::groupNames(*c).empty()) {
    Object *g = vm.objectWith(nullptr), *gi = indices ? vm.objectWith(nullptr) : nullptr;
    groups = g;
    if (gi) groupIndices = gi;
    for (const regexp::Group& group : regexp::groupNames(*c)) {
      const PropertyKey key = vm.key(vm.intern(Chars(std::u16string_view(group.name))));
      // Of groups with the same name, at most one has matched.
      Value before;
      uint8_t attributes = 0;
      if (g->getDirect(key, before, attributes) && !before.isUndefined()) continue;
      g->setDirect(vm, key, out->elements()[group.index]);
      if (gi) gi->setDirect(vm, key, indices->elements()[group.index]);
    }
  }
  out->setDirect(vm, vm.names.groups, groups);
  if (indices) {
    indices->setDirect(vm, vm.names.groups, groupIndices);
    out->setDirect(vm, vm.names.indices, indices);
  }
  return out;
}

// By the `exec` property, which may be something else.
Value run(VM& vm, Object* r, String* s) {
  TRY(const Value exec, r->get(vm, vm.names.exec));
  auto* own = as<RegExpObject>(r);
  if (isCallable(exec) && !(own && exec == Value(vm.intrinsic(Intrinsic::RegExpExec)))) {
    TRY(const Value result, call(vm, exec, r, {s}));
    if (!result.isObject() && !result.isNull()) return vm.throwTypeError("the result of exec() has to be an object or null");
    return result;
  }
  if (!own) return vm.throwTypeError("'this' is not a regular expression");
  return execute(vm, own, s);
}

Object* self(VM& vm, const Args& args) {
  if (!args.thisValue.isObject()) return vm.throwTypeError("'this' is not an object");
  return args.thisValue.asObject();
}

String* flagsOf(VM& vm, Object* r) {
  TRY(const Value v, r->get(vm, vm.names.flags));
  return toString(vm, v);
}
bool contains(const String* flags, char16_t c) {
  const Chars all = flags->chars();
  for (uint32_t i = 0; i < all.size; ++i) {
    if (all[i] == c) return true;
  }
  return false;
}

template <uint8_t Flag>
Value flagGetter(VM& vm, Args& args) {
  if (const auto* r = as<RegExpObject>(args.thisValue)) return (r->flags & Flag) != 0;
  if (args.thisValue == Value(vm.intrinsic(Intrinsic::RegExpPrototype))) return {};
  return vm.throwTypeError("'this' is not a regular expression");
}

Value sourceGetter(VM& vm, Args& args) {
  if (args.thisValue == Value(vm.intrinsic(Intrinsic::RegExpPrototype))) return vm.string(Chars("(?:)"));
  TRY(const auto* r, thisAs<RegExpObject>(vm, args, "a regular expression"));
  const Chars s = r->source->chars();
  if (s.size == 0) return vm.string(Chars("(?:)"));
  // So that it can stand between slashes.
  StringBuilder b;
  bool inClass = false;
  for (uint32_t i = 0; i < s.size; ++i) {
    char16_t c = s[i];
    bool isEscaped = false;
    if (c == '\\' && i + 1 < s.size) {
      isEscaped = true;
      c = s[++i];
    }
    const char* line = c == '\n' ? "\\n" : c == '\r' ? "\\r" : c == 0x2028 ? "\\u2028" : c == 0x2029 ? "\\u2029" : nullptr;
    if (line) {
      b.add(Chars(line));
      continue;
    }
    if (isEscaped || (c == '/' && !inClass)) b.add(u'\\');
    if (!isEscaped && c == '[') inClass = true;
    if (!isEscaped && c == ']') inClass = false;
    b.add(c);
  }
  return b.finish(vm);
}

// ---- What the methods of strings call ----

Value match(VM& vm, Args& args) {
  TRY(Object* r, self(vm, args));
  TRY(String* s, toString(vm, args[0]));
  TRY(const String* flags, flagsOf(vm, r));
  if (!contains(flags, 'g')) return run(vm, r, s);
  const bool isUnicode = contains(flags, 'u') || contains(flags, 'v');
  TRY_VOID(setLastIndex(vm, r, 0));
  Array* out = vm.array();
  for (;;) {
    TRY(const Value result, run(vm, r, s));
    if (result.isNull()) return out->length() ? Value(out) : Value::null();
    TRY(const Value first, result.asObject()->get(vm, PropertyKey(0u)));
    TRY(const String* text, toString(vm, first));
    out->push(text);
    if (text->empty()) {
      TRY(const double at, lastIndex(vm, r));
      TRY_VOID(setLastIndex(vm, r, advance(s, at, isUnicode)));
    }
    if (!vm.checkLimits()) return {};
  }
}

Value replace(VM& vm, Args& args) {
  TRY(Object* r, self(vm, args));
  TRY(String* s, toString(vm, args[0]));
  const bool isFunction = isCallable(args[1]);
  String* with = nullptr;
  if (!isFunction) {
    TRY(with, toString(vm, args[1]));
  }
  TRY(const String* flags, flagsOf(vm, r));
  const bool isGlobal = contains(flags, 'g'), isUnicode = contains(flags, 'u') || contains(flags, 'v');
  if (isGlobal) {
    TRY_VOID(setLastIndex(vm, r, 0));
  }
  ValueList results(vm);
  for (;;) {
    TRY(const Value result, run(vm, r, s));
    if (result.isNull()) break;
    results.push(result);
    if (!isGlobal) break;
    TRY(const Value first, result.asObject()->get(vm, PropertyKey(0u)));
    TRY(const String* text, toString(vm, first));
    if (text->empty()) {
      TRY(const double at, lastIndex(vm, r));
      TRY_VOID(setLastIndex(vm, r, advance(s, at, isUnicode)));
    }
    if (!vm.checkLimits()) return {};
  }
  StringBuilder b;
  size_t done = 0;
  for (size_t i = 0; i < results.size(); ++i) {
    Object* result = results[i].asObject();
    TRY(const double length, lengthOf(vm, result));
    TRY(const Value first, result->get(vm, PropertyKey(0u)));
    TRY(String* matched, toString(vm, first));
    TRY(const Value index, result->get(vm, vm.names.index));
    TRY(double position, toIntegerOrInfinity(vm, index));
    position = std::clamp<double>(position, 0, s->length());
    ValueList captures(vm);
    for (double k = 1; k < length; ++k) {
      TRY(Value v, result->get(vm, keyFromNumber(vm, k)));
      if (!v.isUndefined()) {
        TRY(const String* text, toString(vm, v));
        v = text;
      }
      captures.push(v);
    }
    TRY(Value groups, result->get(vm, vm.names.groups));
    StringBuilder part;
    if (isFunction) {
      ValueList values(vm);
      values.push(matched);
      for (const Value v : captures) values.push(v);
      values.push(Value::number(position));
      values.push(s);
      if (!groups.isUndefined()) values.push(groups);
      TRY(const Value v, call(vm, args[1], Value(), values.data(), values.size()));
      TRY(const String* text, toString(vm, v));
      part.add(text);
    } else {
      if (!groups.isUndefined()) {
        TRY(groups, Value(toObject(vm, groups)));
      }
      TRY_VOID(addSubstitution(vm, part, matched, s, position, captures, groups, with));
    }
    if (position >= static_cast<double>(done)) {
      b.add(s->chars().sub(done, static_cast<size_t>(position) - done));
      TRY(const String* text, part.finish(vm));
      b.add(text);
      done = static_cast<size_t>(position) + matched->length();
    }
    if (b.size() > String::kMaxLength) return b.finish(vm);
  }
  if (done < s->length()) b.add(s->chars().sub(done));
  return b.finish(vm);
}

Value split(VM& vm, Args& args) {
  TRY(Object* r, self(vm, args));
  TRY(String* s, toString(vm, args[0]));
  TRY(const Value c, speciesConstructor(vm, r, vm.intrinsic(Intrinsic::RegExp)));
  TRY(String* flags, flagsOf(vm, r));
  const bool isUnicode = contains(flags, 'u') || contains(flags, 'v');
  if (!contains(flags, 'y')) {
    TRY(flags, vm.concat(flags, vm.character(u'y')));
  }
  TRY(const Value made, js::construct(vm, c, {r, flags}));
  Object* splitter = made.asObject();
  uint32_t limit = UINT32_MAX;
  if (!args[1].isUndefined()) {
    TRY(limit, toUint32(vm, args[1]));
  }
  Array* out = vm.array();
  if (limit == 0) return out;
  if (s->empty()) {
    TRY(const Value result, run(vm, splitter, s));
    if (result.isNull()) out->push(s);
    return out;
  }
  double p = 0, q = 0;
  while (q < s->length()) {
    if (!vm.checkLimits()) return {};
    TRY_VOID(setLastIndex(vm, splitter, q));
    TRY(const Value result, run(vm, splitter, s));
    if (result.isNull()) {
      q = advance(s, q, isUnicode);
      continue;
    }
    TRY(double e, lastIndex(vm, splitter));
    e = std::min<double>(e, s->length());
    if (e == p) {
      q = advance(s, q, isUnicode);
      continue;
    }
    out->push(vm.substring(s, static_cast<uint32_t>(p), static_cast<uint32_t>(q)));
    if (out->length() == limit) return out;
    p = e;
    TRY(const double n, lengthOf(vm, result.asObject()));
    for (double i = 1; i < n; ++i) {
      TRY(const Value v, result.asObject()->get(vm, keyFromNumber(vm, i)));
      out->push(v);
      if (out->length() == limit) return out;
    }
    q = p;
  }
  out->push(vm.substring(s, static_cast<uint32_t>(p), s->length()));
  return out;
}

Value search(VM& vm, Args& args) {
  TRY(Object* r, self(vm, args));
  TRY(String* s, toString(vm, args[0]));
  TRY(const Value before, r->get(vm, vm.names.lastIndex));
  if (!sameValue(before, 0)) {
    TRY_VOID(setLastIndex(vm, r, 0));
  }
  TRY(const Value result, run(vm, r, s));
  TRY(const Value after, r->get(vm, vm.names.lastIndex));
  if (!sameValue(after, before)) {
    TRY_VOID(r->put(vm, vm.names.lastIndex, before));
  }
  return result.isNull() ? Value(-1) : result.asObject()->get(vm, vm.names.index);
}

class RegExpStringIterator final : public Object {
 public:
  static constexpr ObjectClass kClass = ObjectClass::RegExpStringIterator;
  RegExpStringIterator(Shape* shape, Object* r, String* s, bool g, bool u)
      : Object(shape, kClass), pattern(r), string(s), isGlobal(g), isUnicode(u) {}
  void trace(Tracer& t) override {
    Object::trace(t);
    t.visit(pattern);
    t.visit(string);
  }
  Object* const pattern;
  String* const string;
  const bool isGlobal, isUnicode;
  bool isDone = false;
};

Value matchAll(VM& vm, Args& args) {
  TRY(Object* r, self(vm, args));
  TRY(String* s, toString(vm, args[0]));
  TRY(const Value c, speciesConstructor(vm, r, vm.intrinsic(Intrinsic::RegExp)));
  TRY(const String* flags, flagsOf(vm, r));
  TRY(const Value matcher, js::construct(vm, c, {r, flags}));
  TRY(const double at, lastIndex(vm, r));
  TRY_VOID(setLastIndex(vm, matcher.asObject(), at));
  return vm.heap().make<RegExpStringIterator>(vm.rootShape(vm.intrinsic(Intrinsic::RegExpStringIteratorPrototype)), matcher.asObject(), s,
                                              contains(flags, 'g'), contains(flags, 'u') || contains(flags, 'v'));
}

Value matchAllNext(VM& vm, Args& args) {
  TRY(auto* it, thisAs<RegExpStringIterator>(vm, args, "from matchAll()"));
  if (it->isDone) return vm.iterResult(Value(), true);
  const Value result = run(vm, it->pattern, it->string);
  if (vm.hasException()) {
    it->isDone = true;
    return {};
  }
  if (result.isNull()) {
    it->isDone = true;
    return vm.iterResult(Value(), true);
  }
  if (!it->isGlobal) {
    it->isDone = true;
  } else {
    TRY(const Value first, result.asObject()->get(vm, PropertyKey(0u)));
    TRY(const String* text, toString(vm, first));
    if (text->empty()) {
      TRY(const double at, lastIndex(vm, it->pattern));
      TRY_VOID(setLastIndex(vm, it->pattern, advance(it->string, at, it->isUnicode)));
    }
  }
  return vm.iterResult(result, false);
}

// A text as a pattern that matches just that.
Value escape(VM& vm, Args& args) {
  if (!args[0].isString()) return vm.throwTypeError(describe(args[0]) + " is not a string");
  const Chars s = args[0].asString()->chars();
  StringBuilder b;
  constexpr char kHex[] = "0123456789abcdef";
  const auto hex = [&](uint32_t c) {
    b.add(Chars(c < 256 ? "\\x" : "\\u"));
    for (int shift = c < 256 ? 4 : 12; shift >= 0; shift -= 4) b.add(static_cast<char16_t>(kHex[c >> shift & 15]));
  };
  for (size_t i = 0; i < s.size;) {
    const bool isFirst = i == 0;
    const char32_t c = s.codePointAt(i);
    const bool isAscii = c < 128;
    const char ch = isAscii ? static_cast<char>(c) : '\0';
    if (isFirst && isAscii && std::isalnum(static_cast<unsigned char>(ch))) {
      hex(c);
    } else if (ch && std::string_view("^$\\.*+?()[]{}|/").find(ch) != std::string_view::npos) {
      b.add(u'\\');
      b.add(static_cast<char16_t>(c));
    } else if (const size_t k = std::string_view("\t\n\v\f\r").find(ch); ch && k != std::string_view::npos) {
      b.add(u'\\');
      b.add(static_cast<char16_t>("tnvfr"[k]));
    } else if ((ch && std::string_view(",-=<>#&!%:;@~'`\"").find(ch) != std::string_view::npos) || (c >= 0xD800 && c < 0xE000) ||
               (c < 0x10000 && isSpace(static_cast<char16_t>(c)))) {
      hex(c);
    } else {
      b.addCodePoint(c);
    }
  }
  return b.finish(vm);
}

}  // namespace

RegExpObject* makeRegExp(VM& vm, String* source, String* flags) {
  RegExpObject* r = allocate(vm, vm.rootShape(vm.intrinsic(Intrinsic::RegExpPrototype)));
  TRY_VOID(initialize(vm, r, source, flags));
  return r;
}

void setupRegExp(VM& v) {
  Realm* const realm = v.realm();
  Object* p = makeIntrinsic(v, Intrinsic::RegExpPrototype);
  NativeFunction* c = defineConstructor(v, "RegExp", construct, 2, Intrinsic::RegExpPrototype);
  realm->set(Intrinsic::RegExp, c);
  defineSpecies(v, c);
  defineFunctions(v, c, {{"escape", escape, 1}});
  defineFunctions(v, p, {
      {"compile", [](VM& vm, Args& args) -> Value {
         TRY(auto* r, thisAs<RegExpObject>(vm, args, "a regular expression"));
         if (r->realm != vm.realm()) return vm.throwTypeError("the regular expression is from elsewhere");
         Value source = args[0], flags = args[1];
         if (const auto* other = as<RegExpObject>(source)) {
           if (!flags.isUndefined()) return vm.throwTypeError("the pattern has flags already");
           source = other->source;
           flags = other->flagText;
         }
         TRY(String* s, source.isUndefined() ? vm.emptyString() : toString(vm, source));
         TRY(String* f, flags.isUndefined() ? vm.emptyString() : toString(vm, flags));
         TRY_VOID(initialize(vm, r, s, f));
         return r;
       }, 2},
      {"exec", [](VM& vm, Args& args) -> Value {
         TRY(auto* r, thisAs<RegExpObject>(vm, args, "a regular expression"));
         TRY(String* s, toString(vm, args[0]));
         return execute(vm, r, s);
       }, 1},
      {"test", [](VM& vm, Args& args) -> Value {
         TRY(Object* r, self(vm, args));
         TRY(String* s, toString(vm, args[0]));
         TRY(const Value result, run(vm, r, s));
         return !result.isNull();
       }, 1},
      {"toString", [](VM& vm, Args& args) -> Value {
         TRY(Object* r, self(vm, args));
         TRY(const Value source, r->get(vm, vm.names.source));
         TRY(const String* s, toString(vm, source));
         TRY(const Value flags, r->get(vm, vm.names.flags));
         TRY(const String* f, toString(vm, flags));
         StringBuilder b;
         b.add(u'/');
         b.add(s);
         b.add(u'/');
         b.add(f);
         return b.finish(vm);
       }, 0},
      {"@@match", match, 1},
      {"@@matchAll", matchAll, 1},
      {"@@replace", replace, 2},
      {"@@search", search, 1},
      {"@@split", split, 2},
  });
  realm->set(Intrinsic::RegExpExec, p->get(v, v.names.exec).asObject());
  defineGetter(v, p, "dotAll", flagGetter<regexp::kDotAll>);
  defineGetter(v, p, "global", flagGetter<regexp::kGlobal>);
  defineGetter(v, p, "hasIndices", flagGetter<regexp::kHasIndices>);
  defineGetter(v, p, "ignoreCase", flagGetter<regexp::kIgnoreCase>);
  defineGetter(v, p, "multiline", flagGetter<regexp::kMultiline>);
  defineGetter(v, p, "sticky", flagGetter<regexp::kSticky>);
  defineGetter(v, p, "unicode", flagGetter<regexp::kUnicode>);
  defineGetter(v, p, "unicodeSets", flagGetter<regexp::kUnicodeSets>);
  defineGetter(v, p, "source", sourceGetter);
  defineGetter(v, p, "flags", [](VM& vm, Args& args) -> Value {
    TRY(Object* r, self(vm, args));
    StringBuilder b;
    const std::pair<PropertyKey, char16_t> all[] = {
        {vm.names.hasIndices, 'd'}, {vm.names.global, 'g'}, {vm.names.ignoreCase, 'i'}, {vm.names.multiline, 'm'},
        {vm.names.dotAll, 's'}, {vm.names.unicode, 'u'}, {vm.names.unicodeSets, 'v'}, {vm.names.sticky, 'y'}};
    for (const auto& [name, letter] : all) {
      TRY(const Value flag, r->get(vm, name));
      if (toBoolean(flag)) b.add(letter);
    }
    return b.finish(vm);
  });
  Object* iterator = makeIntrinsic(v, Intrinsic::RegExpStringIteratorPrototype, v.intrinsic(Intrinsic::IteratorPrototype));
  defineFunctions(v, iterator, {{"next", matchAllNext, 0}});
  defineTag(v, iterator, "RegExp String Iterator");
}

}  // namespace twb::js
