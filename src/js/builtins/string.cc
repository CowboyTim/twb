#include <unicode/ucol.h>
#include <unicode/unorm2.h>
#include <unicode/ustring.h>

#include <cmath>

#include "js/builtins/builtins.h"
#include "js/builtins/intl.h"
#include "js/numbers.h"

namespace twb::js {

bool addSubstitution(VM& vm, StringBuilder& out, String* matched, String* s, double position, const ValueList& captures,
                     Value groups, String* text) {
  const Chars t = text->chars();
  const size_t m = captures.size();
  for (uint32_t i = 0; i < t.size; ++i) {
    if (t[i] != '$' || i + 1 >= t.size) {
      out.add(t[i]);
      continue;
    }
    const char16_t c = t[i + 1];
    if (c == '$') {
      out.add(u'$');
      ++i;
    } else if (c == '&') {
      out.add(matched);
      ++i;
    } else if (c == '`') {
      out.add(s->chars().sub(0, static_cast<size_t>(position)));
      ++i;
    } else if (c == '\'') {
      const double end = std::min<double>(position + matched->length(), s->length());
      out.add(s->chars().sub(static_cast<size_t>(end)));
      ++i;
    } else if (c >= '0' && c <= '9') {
      size_t n = c - u'0', digits = 1;
      if (i + 2 < t.size && t[i + 2] >= '0' && t[i + 2] <= '9') {
        const size_t two = n * 10 + (t[i + 2] - u'0');
        if (two >= 1 && two <= m) {
          n = two;
          digits = 2;
        }
      }
      if (n >= 1 && n <= m) {
        if (captures[n - 1].isString()) out.add(captures[n - 1].asString());
        i += static_cast<uint32_t>(digits);
      } else {
        out.add(u'$');
      }
    } else if (c == '<' && !groups.isUndefined()) {
      uint32_t end = i + 2;
      while (end < t.size && t[end] != '>') ++end;
      if (end == t.size) {
        out.add(u'$');
        continue;
      }
      TRY(const Value v, getValue(vm, groups, vm.key(vm.string(t.sub(i + 2, end - i - 2)))));
      if (!v.isUndefined()) {
        TRY(const String* group, toString(vm, v));
        out.add(group);
      }
      i = end;
    } else {
      out.add(u'$');
    }
  }
  return true;
}

namespace {

// `this` as a string.
String* self(VM& vm, const Args& args) {
  if (args.thisValue.isString()) return args.thisValue.asString();
  if (args.thisValue.isNullish()) return vm.throwTypeError("'this' is " + describe(args.thisValue));
  return toString(vm, args.thisValue);
}

Value stringValue(VM& vm, Args& args) {
  if (args.thisValue.isString()) return args.thisValue;
  if (args.thisValue.isObject() && args.thisValue.asObject()->objectClass() == ObjectClass::String) {
    return static_cast<PrimitiveObject*>(args.thisValue.asObject())->value;
  }
  return vm.throwTypeError("'this' is not a string");
}

// A string to look for, which must not be a regular expression.
String* needle(VM& vm, Value v) {
  TRY(const bool isPattern, isRegExp(vm, v));
  if (isPattern) return vm.throwTypeError("the argument must not be a regular expression");
  return toString(vm, v);
}

bool isAscii(const Chars& c) {
  if (c.isWide) return false;
  return std::all_of(c.narrow(), c.narrow() + c.size, [](uint8_t b) { return b < 128; });
}

template <bool IsUpper>
Value changeCaseIn(VM& vm, Args& args) {
  TRY(String* s, self(vm, args));
  return intl::changeCaseIn(vm, s, args[0], IsUpper);
}

template <bool IsUpper>
Value changeCase(VM& vm, Args& args) {
  TRY(String* s, self(vm, args));
  const Chars c = s->chars();
  if (isAscii(c)) {
    constexpr char kFrom = IsUpper ? 'a' : 'A';
    const auto changes = [](uint8_t b) { return b >= kFrom && b < kFrom + 26; };
    if (std::none_of(c.narrow(), c.narrow() + c.size, changes)) return s;
    std::string out(reinterpret_cast<const char*>(c.narrow()), c.size);
    for (char& b : out) {
      if (changes(static_cast<uint8_t>(b))) b ^= 32;
    }
    return vm.string(Chars(std::string_view(out)));
  }
  const std::u16string text = s->toU16();
  std::u16string out(text.size() + 16, u'\0');
  for (;;) {
    UErrorCode status = U_ZERO_ERROR;
    const auto convert = IsUpper ? u_strToUpper : u_strToLower;
    const int32_t n = convert(out.data(), static_cast<int32_t>(out.size()), text.data(), static_cast<int32_t>(text.size()), "", &status);
    out.resize(static_cast<size_t>(std::max(n, 0)));
    if (status != U_BUFFER_OVERFLOW_ERROR) return vm.string(Chars(std::u16string_view(out)));
  }
}

template <bool AtStart>
Value pad(VM& vm, Args& args) {
  TRY(String* s, self(vm, args));
  TRY(const double length, toLength(vm, args[0]));
  if (length <= s->length()) return s;
  String* filler = vm.character(u' ');
  if (!args[1].isUndefined()) {
    TRY(filler, toString(vm, args[1]));
  }
  if (filler->empty()) return s;
  if (length > String::kMaxLength) return vm.throwRangeError("invalid string length");
  StringBuilder b;
  if (!AtStart) b.add(s);
  const auto missing = static_cast<size_t>(length) - s->length();
  for (size_t n = 0; n < missing; n += filler->length()) b.add(filler->chars().sub(0, missing - n));
  if (AtStart) b.add(s);
  return b.finish(vm);
}

template <bool Start, bool End>
Value trimmed(VM& vm, Args& args) {
  TRY(String* s, self(vm, args));
  const Chars all = s->chars(), rest = trim(all, Start, End);
  const auto from = static_cast<uint32_t>((static_cast<const char*>(rest.data) - static_cast<const char*>(all.data)) >> all.isWide);
  return vm.substring(s, from, from + rest.size);
}

// Passes on to the method of a pattern, if the argument has one. Returns whether it did.
bool delegated(VM& vm, Value pattern, Symbol* method, std::initializer_list<Value> args, Value& out) {
  if (!pattern.isObject()) return false;
  TRY(const Value f, getMethod(vm, pattern, method));
  if (f.isUndefined()) return false;
  out = call(vm, f, pattern, args);
  return true;
}

bool checkThis(VM& vm, const Args& args) {
  return !args.thisValue.isNullish() || vm.throwTypeError("'this' is " + describe(args.thisValue));
}

// match(), matchAll() and search() make a regular expression otherwise.
Value withPattern(VM& vm, Args& args, Symbol* method, const char* flags) {
  TRY_VOID(checkThis(vm, args));
  if (flags && args[0].isObject()) {
    TRY(const bool isPattern, isRegExp(vm, args[0]));
    if (isPattern) {
      TRY(const Value own, args[0].asObject()->get(vm, vm.names.flags));
      if (own.isNullish()) return vm.throwTypeError("the pattern has no flags");
      TRY(const String* s, toString(vm, own));
      if (s->chars().find(Chars("g")) == SIZE_MAX) return vm.throwTypeError("matchAll() needs a pattern with the g flag");
    }
  }
  Value out;
  TRY(const bool isDone, delegated(vm, args[0], method, {args.thisValue}, out));
  if (isDone) return out;
  TRY(String* s, self(vm, args));
  String* source = vm.emptyString();
  if (!args[0].isUndefined()) {
    TRY(source, toString(vm, args[0]));
  }
  TRY(Object* pattern, makeRegExp(vm, source, flags ? vm.string(Chars(flags)) : vm.emptyString()));
  return callMethod(vm, pattern, method, {s});
}

template <bool IsAll>
Value replace(VM& vm, Args& args) {
  TRY_VOID(checkThis(vm, args));
  if (args[0].isObject()) {
    if (IsAll) {
      TRY(const bool isPattern, isRegExp(vm, args[0]));
      if (isPattern) {
        TRY(const Value own, args[0].asObject()->get(vm, vm.names.flags));
        if (own.isNullish()) return vm.throwTypeError("the pattern has no flags");
        TRY(const String* flags, toString(vm, own));
        if (flags->chars().find(Chars("g")) == SIZE_MAX) return vm.throwTypeError("replaceAll() needs a pattern with the g flag");
      }
    }
    Value out;
    TRY(const bool isDone, delegated(vm, args[0], vm.symbols.replace, {args.thisValue, args[1]}, out));
    if (isDone) return out;
  }
  TRY(String* s, self(vm, args));
  TRY(String* what, toString(vm, args[0]));
  const bool isFunction = isCallable(args[1]);
  String* with = nullptr;
  if (!isFunction) {
    TRY(with, toString(vm, args[1]));
  }
  StringBuilder b;
  const ValueList none(vm);
  size_t from = 0;
  size_t at = s->chars().find(what->chars());
  if (at == SIZE_MAX) return s;
  while (at != SIZE_MAX) {
    b.add(s->chars().sub(from, at - from));
    if (isFunction) {
      TRY(const Value v, call(vm, args[1], Value(), {what, Value::number(at), s}));
      TRY(const String* text, toString(vm, v));
      b.add(text);
    } else {
      TRY_VOID(addSubstitution(vm, b, what, s, static_cast<double>(at), none, Value(), with));
    }
    if (b.size() > String::kMaxLength) return b.finish(vm);
    from = at + what->length();
    const size_t next = from + (what->empty() ? 1 : 0);
    at = IsAll && next <= s->length() ? s->chars().find(what->chars(), next) : SIZE_MAX;
  }
  b.add(s->chars().sub(from));
  return b.finish(vm);
}

Value split(VM& vm, Args& args) {
  TRY_VOID(checkThis(vm, args));
  Value out;
  TRY(const bool isDone, delegated(vm, args[0], vm.symbols.split, {args.thisValue, args[1]}, out));
  if (isDone) return out;
  TRY(String* s, self(vm, args));
  uint32_t limit = UINT32_MAX;
  if (!args[1].isUndefined()) {
    TRY(limit, toUint32(vm, args[1]));
  }
  TRY(const String* separator, toString(vm, args[0]));
  if (limit == 0) return vm.array();
  if (args[0].isUndefined()) return vm.arrayFrom({s});
  Array* list = vm.array();
  if (s->empty()) {
    if (!separator->empty()) list->push(s);
    return list;
  }
  if (separator->empty()) {
    for (uint32_t i = 0; i < std::min(s->length(), limit); ++i) {
      list->push(vm.character((*s)[i]));
      if ((i & 0xFFFF) == 0 && !vm.checkLimits()) return {};
    }
    return list;
  }
  size_t from = 0;
  for (size_t at = s->chars().find(separator->chars()); at != SIZE_MAX; at = s->chars().find(separator->chars(), from)) {
    list->push(vm.substring(s, static_cast<uint32_t>(from), static_cast<uint32_t>(at)));
    if (list->length() >= limit) return list;
    if ((list->length() & 0xFFFF) == 0 && !vm.checkLimits()) return {};
    from = at + separator->length();
  }
  list->push(vm.substring(s, static_cast<uint32_t>(from), s->length()));
  return list;
}

Value normalize(VM& vm, Args& args) {
  TRY(String* s, self(vm, args));
  std::string form = "NFC";
  if (!args[0].isUndefined()) {
    TRY(const String* f, toString(vm, args[0]));
    form = f->toUtf8();
  }
  UErrorCode status = U_ZERO_ERROR;
  const UNormalizer2* n = nullptr;
  if (form == "NFC") n = unorm2_getNFCInstance(&status);
  if (form == "NFD") n = unorm2_getNFDInstance(&status);
  if (form == "NFKC") n = unorm2_getNFKCInstance(&status);
  if (form == "NFKD") n = unorm2_getNFKDInstance(&status);
  if (!n) return vm.throwRangeError("the form has to be NFC, NFD, NFKC or NFKD");
  if (isAscii(s->chars())) return s;
  const std::u16string text = s->toU16();
  std::u16string out(text.size() * 2 + 16, u'\0');
  for (;;) {
    status = U_ZERO_ERROR;
    const int32_t size = unorm2_normalize(n, text.data(), static_cast<int32_t>(text.size()), out.data(), static_cast<int32_t>(out.size()), &status);
    out.resize(static_cast<size_t>(std::max(size, 0)));
    if (status != U_BUFFER_OVERFLOW_ERROR) return vm.string(Chars(std::u16string_view(out)));
  }
}

Value localeCompare(VM& vm, Args& args) {
  TRY(String* s, self(vm, args));
  TRY(String* other, toString(vm, args[0]));
  if (!args[1].isUndefined() || !args[2].isUndefined()) return intl::compareIn(vm, s, other, args[1], args[2]);
  struct Closer {
    void operator()(UCollator* c) const { ucol_close(c); }
  };
  thread_local const std::unique_ptr<UCollator, Closer> collator([] {
    UErrorCode status = U_ZERO_ERROR;
    UCollator* c = ucol_open("", &status);
    // So that different ways to write the same character are equal.
    if (c) ucol_setAttribute(c, UCOL_NORMALIZATION_MODE, UCOL_ON, &status);
    return c;
  }());
  const std::u16string a = s->toU16(), b = other->toU16();
  if (!collator) return a < b ? -1 : a > b;
  return static_cast<int32_t>(ucol_strcoll(collator.get(), a.data(), static_cast<int32_t>(a.size()), b.data(), static_cast<int32_t>(b.size())));
}

// anchor(), bold() and the like.
struct Markup {
  const char *name, *tag, *attribute;
};
constexpr Markup kMarkup[] = {
    {"anchor", "a", "name"}, {"big", "big", ""}, {"blink", "blink", ""}, {"bold", "b", ""}, {"fixed", "tt", ""},
    {"fontcolor", "font", "color"}, {"fontsize", "font", "size"}, {"italics", "i", ""}, {"link", "a", "href"},
    {"small", "small", ""}, {"strike", "strike", ""}, {"sub", "sub", ""}, {"sup", "sup", ""}};

Value markup(VM& vm, Args& args) {
  const Markup& m = kMarkup[captured(args, 0).asInt()];
  TRY(const String* s, self(vm, args));
  StringBuilder b;
  b.add(u'<');
  b.add(Chars(m.tag));
  if (*m.attribute) {
    TRY(const String* v, toString(vm, args[0]));
    b.add(u' ');
    b.add(Chars(m.attribute));
    b.add(Chars("=\""));
    const Chars c = v->chars();
    for (uint32_t i = 0; i < c.size; ++i) c[i] == '"' ? b.add(Chars("&quot;")) : b.add(c[i]);
    b.add(u'"');
  }
  b.add(u'>');
  b.add(s);
  b.add(Chars("</"));
  b.add(Chars(m.tag));
  b.add(u'>');
  return b.finish(vm);
}

class StringIterator final : public Object {
 public:
  static constexpr ObjectClass kClass = ObjectClass::StringIterator;
  StringIterator(Shape* shape, String* s) : Object(shape, kClass), string(s) {}
  void trace(Tracer& t) override {
    Object::trace(t);
    t.visit(string);
  }
  String* const string;
  size_t at = 0;
};

Value codeUnit(VM& vm, Args& args, bool asCode) {
  TRY(String* s, self(vm, args));
  TRY(const double i, toIntegerOrInfinity(vm, args[0]));
  if (i < 0 || i >= s->length()) return asCode ? Value::nan() : Value(vm.emptyString());
  const char16_t c = (*s)[static_cast<size_t>(i)];
  return asCode ? Value(int32_t{c}) : Value(vm.character(c));
}

}  // namespace

void setupString(VM& v) {
  Realm* const realm = v.realm();
  Object* p = v.heap().make<PrimitiveObject>(realm->objectShape, ObjectClass::String, v.emptyString());
  realm->set(Intrinsic::StringPrototype, p);
  NativeFunction* c = defineConstructor(v, "String", [](VM& vm, Args& args) -> Value {
    String* s = vm.emptyString();
    if (args.count > 0) {
      if (!args.isConstruct() && args[0].isSymbol()) return callMethod(vm, args[0], vm.names.toString, {});
      TRY(s, toString(vm, args[0]));
    }
    if (!args.isConstruct()) return s;
    TRY(Shape* shape, shapeForNew(vm, args, Intrinsic::StringPrototype));
    return vm.heap().make<PrimitiveObject>(shape, ObjectClass::String, s);
  }, 1, Intrinsic::StringPrototype);
  defineFunctions(v, c, {
      {"fromCharCode", [](VM& vm, Args& args) -> Value {
         StringBuilder b;
         for (uint32_t i = 0; i < args.count; ++i) {
           TRY(const uint32_t n, toUint32(vm, args[i]));
           b.add(static_cast<char16_t>(n));
         }
         return b.finish(vm);
       }, 1},
      {"fromCodePoint", [](VM& vm, Args& args) -> Value {
         StringBuilder b;
         for (uint32_t i = 0; i < args.count; ++i) {
           TRY(const double n, toNumber(vm, args[i]));
           if (n != std::trunc(n) || !(n >= 0 && n <= 0x10FFFF)) return vm.throwRangeError(numberToString(n) + " is not a code point");
           b.addCodePoint(static_cast<char32_t>(n));
         }
         return b.finish(vm);
       }, 1},
      {"raw", [](VM& vm, Args& args) -> Value {
         TRY(Object* cooked, toObject(vm, args[0]));
         TRY(const Value raw, cooked->get(vm, vm.names.raw));
         TRY(Object* strings, toObject(vm, raw));
         TRY(const double n, lengthOf(vm, strings));
         StringBuilder b;
         for (double i = 0; i < n; ++i) {
           TRY(const Value part, strings->get(vm, keyFromNumber(vm, i)));
           TRY(const String* s, toString(vm, part));
           b.add(s);
           if (i + 1 < n && i + 1 < args.count) {
             TRY(const String* between, toString(vm, args[static_cast<size_t>(i) + 1]));
             b.add(between);
           }
           if (b.size() > String::kMaxLength) break;
         }
         return b.finish(vm);
       }, 1},
  });
  defineFunctions(v, p, {
      {"at", [](VM& vm, Args& args) -> Value {
         TRY(String* s, self(vm, args));
         TRY(double i, toIntegerOrInfinity(vm, args[0]));
         if (i < 0) i += s->length();
         return i < 0 || i >= s->length() ? Value() : Value(vm.character((*s)[static_cast<size_t>(i)]));
       }, 1},
      {"charAt", [](VM& vm, Args& args) -> Value { return codeUnit(vm, args, false); }, 1},
      {"charCodeAt", [](VM& vm, Args& args) -> Value { return codeUnit(vm, args, true); }, 1},
      {"codePointAt", [](VM& vm, Args& args) -> Value {
         TRY(const String* s, self(vm, args));
         TRY(const double i, toIntegerOrInfinity(vm, args[0]));
         if (i < 0 || i >= s->length()) return {};
         auto at = static_cast<size_t>(i);
         return static_cast<int32_t>(s->chars().codePointAt(at));
       }, 1},
      {"concat", [](VM& vm, Args& args) -> Value {
         TRY(String* s, self(vm, args));
         for (uint32_t i = 0; i < args.count; ++i) {
           TRY(String* next, toString(vm, args[i]));
           TRY(s, vm.concat(s, next));
         }
         return s;
       }, 1},
      {"endsWith", [](VM& vm, Args& args) -> Value {
         TRY(const String* s, self(vm, args));
         TRY(const String* what, needle(vm, args[0]));
         double end = s->length();
         if (!args[1].isUndefined()) {
           TRY(const double n, toIntegerOrInfinity(vm, args[1]));
           end = std::clamp(n, 0.0, end);
         }
         if (what->length() > end) return false;
         return s->chars().sub(static_cast<size_t>(end) - what->length(), what->length()) == what->chars();
       }, 1},
      {"includes", [](VM& vm, Args& args) -> Value {
         TRY(const String* s, self(vm, args));
         TRY(const String* what, needle(vm, args[0]));
         TRY(const double from, toIntegerOrInfinity(vm, args[1]));
         return s->chars().find(what->chars(), static_cast<size_t>(std::clamp<double>(from, 0, s->length()))) != SIZE_MAX;
       }, 1},
      {"indexOf", [](VM& vm, Args& args) -> Value {
         TRY(const String* s, self(vm, args));
         TRY(const String* what, toString(vm, args[0]));
         TRY(const double from, toIntegerOrInfinity(vm, args[1]));
         const size_t at = s->chars().find(what->chars(), static_cast<size_t>(std::clamp<double>(from, 0, s->length())));
         return at == SIZE_MAX ? Value(-1) : Value::number(at);
       }, 1},
      {"isWellFormed", [](VM& vm, Args& args) -> Value {
         TRY(const String* s, self(vm, args));
         const Chars all = s->chars();
         for (size_t i = 0; i < all.size && all.isWide;) {
           const char32_t code = all.codePointAt(i);
           if (code >= 0xD800 && code < 0xE000) return false;
         }
         return true;
       }, 0},
      {"lastIndexOf", [](VM& vm, Args& args) -> Value {
         TRY(const String* s, self(vm, args));
         TRY(const String* what, toString(vm, args[0]));
         TRY(double from, toNumber(vm, args[1]));
         from = from != from ? INFINITY : std::trunc(from);
         const size_t at = s->chars().findLast(what->chars(), static_cast<size_t>(std::clamp<double>(from, 0, s->length())));
         return at == SIZE_MAX ? Value(-1) : Value::number(at);
       }, 1},
      {"localeCompare", localeCompare, 1},
      {"match", [](VM& vm, Args& args) -> Value { return withPattern(vm, args, vm.symbols.match, nullptr); }, 1},
      {"matchAll", [](VM& vm, Args& args) -> Value { return withPattern(vm, args, vm.symbols.matchAll, "g"); }, 1},
      {"normalize", normalize, 0},
      {"padEnd", pad<false>, 1},
      {"padStart", pad<true>, 1},
      {"repeat", [](VM& vm, Args& args) -> Value {
         TRY(const String* s, self(vm, args));
         TRY(const double n, toIntegerOrInfinity(vm, args[0]));
         if (n < 0 || std::isinf(n)) return vm.throwRangeError("the count has to be a positive number");
         if (s->empty() || n == 0) return vm.emptyString();
         if (n * s->length() > String::kMaxLength) return vm.throwRangeError("invalid string length");
         StringBuilder b;
         for (double i = 0; i < n; ++i) b.add(s);
         return b.finish(vm);
       }, 1},
      {"replace", replace<false>, 2},
      {"replaceAll", replace<true>, 2},
      {"search", [](VM& vm, Args& args) -> Value { return withPattern(vm, args, vm.symbols.search, nullptr); }, 1},
      {"slice", [](VM& vm, Args& args) -> Value {
         TRY(String* s, self(vm, args));
         TRY(const double from, toRelativeIndex(vm, args[0], s->length(), 0));
         TRY(const double to, toRelativeIndex(vm, args[1], s->length(), s->length()));
         return vm.substring(s, static_cast<uint32_t>(from), static_cast<uint32_t>(to));
       }, 2},
      {"split", split, 2},
      {"startsWith", [](VM& vm, Args& args) -> Value {
         TRY(const String* s, self(vm, args));
         TRY(const String* what, needle(vm, args[0]));
         TRY(const double n, toIntegerOrInfinity(vm, args[1]));
         const double from = std::clamp<double>(n, 0, s->length());
         if (from + what->length() > s->length()) return false;
         return s->chars().sub(static_cast<size_t>(from), what->length()) == what->chars();
       }, 1},
      {"substr", [](VM& vm, Args& args) -> Value {
         TRY(String* s, self(vm, args));
         TRY(const double from, toRelativeIndex(vm, args[0], s->length(), 0));
         double n = s->length();
         if (!args[1].isUndefined()) {
           TRY(n, toIntegerOrInfinity(vm, args[1]));
         }
         const double to = std::min<double>(from + std::max(n, 0.0), s->length());
         return vm.substring(s, static_cast<uint32_t>(from), static_cast<uint32_t>(to));
       }, 2},
      {"substring", [](VM& vm, Args& args) -> Value {
         TRY(String* s, self(vm, args));
         TRY(double from, toIntegerOrInfinity(vm, args[0]));
         double to = s->length();
         if (!args[1].isUndefined()) {
           TRY(to, toIntegerOrInfinity(vm, args[1]));
         }
         from = std::clamp<double>(from, 0, s->length());
         to = std::clamp<double>(to, 0, s->length());
         return vm.substring(s, static_cast<uint32_t>(std::min(from, to)), static_cast<uint32_t>(std::max(from, to)));
       }, 2},
      {"toLocaleLowerCase", changeCaseIn<false>, 0},
      {"toLocaleUpperCase", changeCaseIn<true>, 0},
      {"toLowerCase", changeCase<false>, 0},
      {"toString", stringValue, 0},
      {"toUpperCase", changeCase<true>, 0},
      {"toWellFormed", [](VM& vm, Args& args) -> Value {
         TRY(const String* s, self(vm, args));
         StringBuilder b;
         const Chars all = s->chars();
         for (size_t i = 0; i < all.size;) {
           const char32_t code = all.codePointAt(i);
           b.addCodePoint(code >= 0xD800 && code < 0xE000 ? 0xFFFD : code);
         }
         return b.finish(vm);
       }, 0},
      {"trim", trimmed<true, true>, 0},
      {"trimEnd", trimmed<false, true>, 0},
      {"trimStart", trimmed<true, false>, 0},
      {"valueOf", stringValue, 0},
      {"@@iterator", [](VM& vm, Args& args) -> Value {
         TRY(String* s, self(vm, args));
         return vm.heap().make<StringIterator>(vm.rootShape(vm.intrinsic(Intrinsic::StringIteratorPrototype)), s);
       }, 0},
  });
  // Older names of the same functions.
  p->setDirect(v, v.key("trimLeft"), p->get(v, v.key("trimStart")), kHidden);
  p->setDirect(v, v.key("trimRight"), p->get(v, v.key("trimEnd")), kHidden);
  for (int32_t i = 0; i < static_cast<int32_t>(std::size(kMarkup)); ++i) {
    NativeFunction* f = makeNative(v, markup, v.key(kMarkup[i].name), *kMarkup[i].attribute ? 1 : 0);
    f->data[0] = i;
    p->setDirect(v, v.key(kMarkup[i].name), f, kHidden);
  }

  Object* iterator = makeIntrinsic(v, Intrinsic::StringIteratorPrototype, v.intrinsic(Intrinsic::IteratorPrototype));
  defineFunctions(v, iterator, {{"next", [](VM& vm, Args& args) -> Value {
    TRY(auto* it, thisAs<StringIterator>(vm, args, "a string iterator"));
    if (it->at >= it->string->length()) return vm.iterResult(Value(), true);
    return vm.iterResult(vm.codePoint(it->string->chars().codePointAt(it->at)), false);
  }, 0}});
  defineTag(v, iterator, "String Iterator");
}

}  // namespace twb::js
