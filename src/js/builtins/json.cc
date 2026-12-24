#include <cmath>
#include <map>

#include "js/bigint.h"
#include "js/builtins/builtins.h"
#include "js/numbers.h"

namespace twb::js {
namespace {

// ---- Reading ----

// Where a value came from, for the function that may change the result.
struct Origin {
  Value value;  // kept alive by the list of the reader
  uint32_t from = 0, to = 0;
  std::vector<Origin> elements;
  std::map<uint64_t, Origin> members;  // by the bits of the key
};

class Reader {
 public:
  Reader(VM& vm, String* s, bool wantsSources) : vm_(vm), text_(s->chars()), wantsSources_(wantsSources), alive_(vm) {}

  bool run(Value& out, Origin& source) {
    skipSpace();
    if (!value(out, source)) return false;
    skipSpace();
    return at_ == text_.size || fail();
  }

 private:
  bool fail() {
    if (vm_.hasException()) return false;
    if (at_ >= text_.size) return vm_.throwSyntaxError("the JSON text ends too early");
    return vm_.throwSyntaxError("unexpected '" + text_.sub(at_, 1).toUtf8() + "' at position " + std::to_string(at_) + " of the JSON text");
  }
  char16_t peek() const { return at_ < text_.size ? text_[at_] : u'\0'; }
  void skipSpace() {
    while (at_ < text_.size) {
      const char16_t c = text_[at_];
      if (c != ' ' && c != '\n' && c != '\r' && c != '\t') return;
      ++at_;
    }
  }
  bool word(std::string_view w) {
    for (const char c : w) {
      if (peek() != static_cast<unsigned char>(c) || at_ >= text_.size) return fail();
      ++at_;
    }
    return true;
  }

  bool number(Value& out) {
    const uint32_t from = at_;
    const auto digits = [&] {
      const uint32_t start = at_;
      while (peek() >= '0' && peek() <= '9') ++at_;
      return at_ > start || fail();
    };
    if (peek() == '-') ++at_;
    if (peek() == '0') {
      ++at_;
    } else if (!digits()) {
      return false;
    }
    if (peek() == '.') {
      ++at_;
      if (!digits()) return false;
    }
    if (peek() == 'e' || peek() == 'E') {
      ++at_;
      if (peek() == '+' || peek() == '-') ++at_;
      if (!digits()) return false;
    }
    if (at_ - from < 10) {
      int32_t n = 0;
      uint32_t i = from;
      for (; i < at_ && text_[i] >= '0' && text_[i] <= '9'; ++i) n = n * 10 + (text_[i] - '0');
      if (i == at_) {
        out = n;
        return true;
      }
    }
    out = Value::number(stringToNumber(text_.sub(from, at_ - from)));
    return true;
  }

  String* string() {
    const uint32_t from = ++at_;
    while (at_ < text_.size && text_[at_] != '"' && text_[at_] != '\\' && text_[at_] >= ' ') ++at_;
    if (peek() == '"') return vm_.string(text_.sub(from, at_++ - from));
    StringBuilder b;
    b.add(text_.sub(from, at_ - from));
    for (;;) {
      if (at_ >= text_.size || text_[at_] < ' ') return fail(), nullptr;
      const char16_t c = text_[at_++];
      if (c == '"') return b.finish(vm_);
      if (c != '\\') {
        b.add(c);
        continue;
      }
      switch (peek()) {
        case '"': b.add(u'"'); break;
        case '\\': b.add(u'\\'); break;
        case '/': b.add(u'/'); break;
        case 'b': b.add(u'\b'); break;
        case 'f': b.add(u'\f'); break;
        case 'n': b.add(u'\n'); break;
        case 'r': b.add(u'\r'); break;
        case 't': b.add(u'\t'); break;
        case 'u': {
          uint32_t code = 0;
          for (int i = 0; i < 4; ++i) {
            ++at_;
            const int d = digitValue(peek());
            if (d >= 16) return fail(), nullptr;
            code = code * 16 + static_cast<uint32_t>(d);
          }
          b.add(static_cast<char16_t>(code));
          break;
        }
        default: return fail(), nullptr;
      }
      ++at_;
    }
  }

  bool value(Value& out, Origin& source) {
    if (!vm_.checkStack()) return false;
    source.from = at_;
    switch (peek()) {
      case '{': {
        ++at_;
        Object* o = vm_.object();
        out = o;
        skipSpace();
        if (peek() == '}') {
          ++at_;
          break;
        }
        for (;;) {
          skipSpace();
          if (peek() != '"') return fail();
          String* name = string();
          if (!name) return false;
          const PropertyKey key = vm_.key(name);
          skipSpace();
          if (peek() != ':') return fail();
          ++at_;
          skipSpace();
          Value v;
          Origin child;
          if (!value(v, child)) return false;
          if (vm_.names.__proto__ == key) {
            o->createData(vm_, key, v);
          } else {
            o->setDirect(vm_, key, v);
          }
          if (wantsSources_) {
            if (key.cell()) alive_.push(Value::cell(key.cell()));
            source.members[key.bits()] = std::move(child);
          }
          skipSpace();
          if (peek() == '}') break;
          if (peek() != ',') return fail();
          ++at_;
        }
        ++at_;
        break;
      }
      case '[': {
        ++at_;
        Array* a = vm_.array();
        out = a;
        skipSpace();
        if (peek() == ']') {
          ++at_;
          break;
        }
        for (;;) {
          skipSpace();
          Value v;
          Origin child;
          if (!value(v, child)) return false;
          a->push(v);
          if (wantsSources_) source.elements.push_back(std::move(child));
          skipSpace();
          if (peek() == ']') break;
          if (peek() != ',') return fail();
          ++at_;
        }
        ++at_;
        break;
      }
      case '"': {
        String* s = string();
        if (!s) return false;
        out = s;
        break;
      }
      case 't':
        if (!word("true")) return false;
        out = true;
        break;
      case 'f':
        if (!word("false")) return false;
        out = false;
        break;
      case 'n':
        if (!word("null")) return false;
        out = Value::null();
        break;
      default:
        if (at_ >= text_.size) return fail();
        if (!number(out)) return false;
    }
    source.to = at_;
    source.value = out;
    if (wantsSources_) alive_.push(out);
    return true;
  }

  VM& vm_;
  const Chars text_;
  uint32_t at_ = 0;
  const bool wantsSources_;
  ValueList alive_;
};

// The names that are there now, whatever happens to them later.
bool enumerableKeys(VM& vm, Object* o, ValueList& out) {
  ValueList all(vm);
  TRY_VOID((o->ownKeys(vm, all), 0));
  for (const Value k : all) {
    if (!k.isString()) continue;
    PropertyDescriptor d;
    TRY(const bool found, o->getOwnProperty(vm, vm.key(k.asString()), d));
    if (found && d.enumerable) out.push(k);
  }
  return true;
}

Value revive(VM& vm, Object* holder, PropertyKey key, Value reviver, String* text, const Origin* source) {
  if (!vm.checkStack()) return {};
  TRY(const Value v, holder->get(vm, key));
  if (source && !sameValue(source->value, v)) source = nullptr;
  Object* context = vm.object();
  if (v.isObject()) {
    Object* o = v.asObject();
    const auto change = [&](PropertyKey k, const Origin* child) -> bool {
      TRY(const Value changed, revive(vm, o, k, reviver, text, child));
      TRY_VOID(changed.isUndefined() ? o->deleteProperty(vm, k) : o->createData(vm, k, changed));
      return true;
    };
    TRY(const bool array, isArray(vm, v));
    if (array) {
      TRY(const double n, lengthOf(vm, o));
      for (double i = 0; i < n; ++i) {
        const Origin* child = source && i < static_cast<double>(source->elements.size()) ? &source->elements[static_cast<size_t>(i)] : nullptr;
        TRY_VOID(change(keyFromNumber(vm, i), child));
      }
    } else {
      ValueList keys(vm);
      TRY_VOID(enumerableKeys(vm, o, keys));
      for (const Value k : keys) {
        const PropertyKey name = vm.key(k.asString());
        const Origin* child = nullptr;
        if (source) {
          const auto it = source->members.find(name.bits());
          if (it != source->members.end()) child = &it->second;
        }
        TRY_VOID(change(name, child));
      }
    }
  } else if (source) {
    context->setDirect(vm, vm.names.source, vm.substring(text, source->from, source->to));
  }
  return call(vm, reviver, holder, {key.toValue(vm), v, context});
}

Value parse(VM& vm, Args& args) {
  TRY(String* text, toString(vm, args[0]));
  const bool hasReviver = isCallable(args[1]);
  Reader reader(vm, text, hasReviver);
  Value v;
  Origin source;
  if (!reader.run(v, source)) return {};
  if (!hasReviver) return v;
  Object* root = vm.object();
  root->setDirect(vm, vm.names.empty, v);
  return revive(vm, root, vm.names.empty, args[1], text, &source);
}

// ---- Writing ----

class RawJson final : public Object {
 public:
  static constexpr ObjectClass kClass = ObjectClass::RawJson;
  explicit RawJson(Shape* shape) : Object(shape, kClass) {}
};

void quote(StringBuilder& b, const Chars& s) {
  constexpr char kHex[] = "0123456789abcdef";
  b.add(u'"');
  for (uint32_t i = 0; i < s.size; ++i) {
    const char16_t c = s[i];
    switch (c) {
      case '"': b.add(Chars("\\\"")); continue;
      case '\\': b.add(Chars("\\\\")); continue;
      case '\b': b.add(Chars("\\b")); continue;
      case '\f': b.add(Chars("\\f")); continue;
      case '\n': b.add(Chars("\\n")); continue;
      case '\r': b.add(Chars("\\r")); continue;
      case '\t': b.add(Chars("\\t")); continue;
      default: break;
    }
    const bool isPair = (c & 0xFC00) == 0xD800 && i + 1 < s.size && (s[i + 1] & 0xFC00) == 0xDC00;
    if (isPair) {
      b.add(c);
      b.add(s[++i]);
    } else if (c < ' ' || (c & 0xF800) == 0xD800) {
      b.add(Chars("\\u"));
      for (int shift = 12; shift >= 0; shift -= 4) b.add(static_cast<char16_t>(kHex[c >> shift & 15]));
    } else {
      b.add(c);
    }
  }
  b.add(u'"');
}

class Writer {
 public:
  Writer(VM& v) : vm(v), keys(v) {}

  // Returns false after an exception. `isNothing` if there is no text for it.
  bool write(Object* holder, PropertyKey key, Value v, bool& isNothing) {
    isNothing = false;
    if (v.isObject() || v.isBigInt()) {
      TRY(const Value f, getValue(vm, v, vm.names.toJSON));
      if (isCallable(f)) {
        TRY(v, call(vm, f, v, {key.toValue(vm)}));
      }
    }
    if (!replacer.isUndefined()) {
      if (!holder) {
        holder = vm.object();
        holder->setDirect(vm, vm.names.empty, v);
      }
      TRY(v, call(vm, replacer, holder, {key.toValue(vm), v}));
    }
    if (v.isObject()) {
      Object* o = v.asObject();
      switch (o->objectClass()) {
        case ObjectClass::Number: {
          TRY(const double d, toNumber(vm, v));
          v = Value::number(d);
          break;
        }
        case ObjectClass::String: {
          TRY(const String* s, toString(vm, v));
          v = s;
          break;
        }
        case ObjectClass::Boolean:
        case ObjectClass::BigInt: v = static_cast<PrimitiveObject*>(o)->value; break;
        case ObjectClass::RawJson: {
          TRY(const Value raw, o->get(vm, vm.names.rawJSON));
          out.add(raw.asString());
          return true;
        }
        default: break;
      }
    }
    if (v.isNull()) {
      out.add(Chars("null"));
    } else if (v.isBool()) {
      out.add(Chars(v.asBool() ? "true" : "false"));
    } else if (v.isString()) {
      quote(out, v.asString()->chars());
    } else if (v.isNumber()) {
      const double d = v.asNumber();
      if (std::isfinite(d)) {
        const std::string s = numberToString(d);
        out.add(Chars(std::string_view(s)));
      } else {
        out.add(Chars("null"));
      }
    } else if (v.isBigInt()) {
      return vm.throwTypeError("a BigInt has no form in JSON");
    } else if (v.isObject() && !isCallable(v)) {
      return writeObject(v.asObject());
    } else {
      isNothing = true;
    }
    return true;
  }

  VM& vm;
  Value replacer;
  bool hasKeys = false;
  ValueList keys;  // the only ones to write
  std::u16string gap;
  StringBuilder out;

 private:
  void newLine() {
    if (gap.empty()) return;
    out.add(u'\n');
    out.add(Chars(std::u16string_view(indent_)));
  }

  bool writeObject(Object* o) {
    if (!vm.checkStack() || !vm.checkLimits()) return false;
    for (const Object* s : stack_) {
      if (s == o) return vm.throwTypeError("the object contains itself");
    }
    if (out.size() > String::kMaxLength) return vm.throwRangeError("invalid string length");
    stack_.push_back(o);
    const size_t before = indent_.size();
    indent_ += gap;
    TRY(const bool array, isArray(vm, o));
    bool isFirst = true;
    out.add(array ? u'[' : u'{');
    if (array) {
      TRY(const double n, lengthOf(vm, o));
      for (double i = 0; i < n; ++i) {
        if (!isFirst) out.add(u',');
        isFirst = false;
        newLine();
        const PropertyKey key = keyFromNumber(vm, i);
        TRY(const Value v, o->get(vm, key));
        bool isNothing = false;
        TRY_VOID(write(o, key, v, isNothing));
        if (isNothing) out.add(Chars("null"));
        if (out.size() > String::kMaxLength) return vm.throwRangeError("invalid string length");
      }
    } else {
      ValueList own(vm);
      if (!hasKeys) {
        TRY_VOID(enumerableKeys(vm, o, own));
      }
      for (const Value k : hasKeys ? keys : own) {
        const PropertyKey key = vm.key(k.asString());
        TRY(const Value v, o->get(vm, key));
        // Whether there is anything to write is known only afterwards.
        StringBuilder outer;
        std::swap(outer, out);
        bool isNothing = false;
        const bool ok = write(o, key, v, isNothing);
        std::swap(outer, out);
        if (!ok || vm.hasException()) return false;
        if (isNothing) continue;
        if (!isFirst) out.add(u',');
        isFirst = false;
        newLine();
        quote(out, k.asString()->chars());
        out.add(u':');
        if (!gap.empty()) out.add(u' ');
        TRY(const String* s, outer.finish(vm));
        out.add(s);
      }
    }
    indent_.resize(before);
    if (!isFirst) newLine();
    out.add(array ? u']' : u'}');
    stack_.pop_back();
    return true;
  }

  std::u16string indent_;
  std::vector<const Object*> stack_;
};

Value stringify(VM& vm, Args& args) {
  Writer w(vm);
  if (isCallable(args[1])) {
    w.replacer = args[1];
  } else if (args[1].isObject()) {
    TRY(w.hasKeys, isArray(vm, args[1]));
    if (w.hasKeys) {
      std::unordered_set<uint64_t> seen;
      Object* list = args[1].asObject();
      TRY(const double n, lengthOf(vm, list));
      for (double i = 0; i < n; ++i) {
        TRY(const Value v, list->get(vm, keyFromNumber(vm, i)));
        const bool isName = v.isString() || v.isNumber() ||
                            (v.isObject() && (v.asObject()->objectClass() == ObjectClass::String || v.asObject()->objectClass() == ObjectClass::Number));
        if (!isName) continue;
        TRY(String* s, toString(vm, v));
        const PropertyKey key = vm.key(s);
        if (seen.insert(key.bits()).second) w.keys.push(key.isIndex() ? Value(s) : key.toValue(vm));
      }
    }
  }
  Value space = args[2];
  if (space.isObject()) {
    if (space.asObject()->objectClass() == ObjectClass::Number) {
      TRY(const double d, toNumber(vm, space));
      space = Value::number(d);
    } else if (space.asObject()->objectClass() == ObjectClass::String) {
      TRY(const String* s, toString(vm, space));
      space = s;
    }
  }
  if (space.isNumber()) {
    TRY(const double n, toIntegerOrInfinity(vm, space));
    w.gap.assign(static_cast<size_t>(std::clamp(n, 0.0, 10.0)), u' ');
  } else if (space.isString()) {
    w.gap = space.asString()->chars().sub(0, 10).toU16();
  }
  bool isNothing = false;
  TRY_VOID(w.write(nullptr, vm.names.empty, args[0], isNothing));
  if (isNothing) return {};
  return w.out.finish(vm);
}

}  // namespace

void setupJson(VM& v) {
  Object* o = v.object();
  v.realm()->global->setDirect(v, v.key("JSON"), o, kHidden);
  defineFunctions(v, o, {
      {"isRawJSON", [](VM&, Args& args) -> Value { return is<RawJson>(args[0]); }, 1},
      {"parse", parse, 2},
      {"rawJSON", [](VM& vm, Args& args) -> Value {
         TRY(String* s, toString(vm, args[0]));
         const Chars c = s->chars();
         const auto isBlank = [](char16_t x) { return x == '\t' || x == '\n' || x == '\r' || x == ' '; };
         if (c.size == 0 || isBlank(c[0]) || isBlank(c[c.size - 1])) return vm.throwSyntaxError("the text starts or ends with a space, or is empty");
         if (c[0] == '{' || c[0] == '[') return vm.throwSyntaxError("the text has to be of a primitive value");
         Reader reader(vm, s, false);
         Value value;
         Origin source;
         if (!reader.run(value, source)) return {};
         auto* raw = vm.heap().make<RawJson>(vm.rootShape(nullptr));
         raw->setDirect(vm, vm.names.rawJSON, s);
         setIntegrity(vm, raw, true);
         return raw;
       }, 1},
      {"stringify", stringify, 3},
  });
  defineTag(v, o, "JSON");
}

}  // namespace twb::js
