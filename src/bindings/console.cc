#include <algorithm>
#include <cmath>

#include "bindings/glue.h"

namespace twb::bindings {

using namespace js;

namespace {

constexpr size_t kMaxItems = 100, kMaxDepth = 3, kMaxText = 10000;

// Looks at objects without running any script.
class Inspector {
 public:
  explicit Inspector(Context& c) : c_(c), vm_(c.vm()) {}

  std::string text(Value v, size_t depth) {
    if (v.isString()) return "\"" + v.asString()->chars().sub(0, std::min<size_t>(v.asString()->length(), kMaxText)).toUtf8() + "\"";
    if (v.isBigInt()) return js::toString(vm_, v)->toUtf8() + "n";
    if (v.isObject()) return object(v.asObject(), depth);
    return describe(v);
  }

 private:
  static std::string stringOf(const Object* o, PropertyKey key) {
    for (; o && !o->isExotic(); o = o->prototype()) {
      Value v;
      uint8_t attributes = 0;
      if (o->getDirect(key, v, attributes)) return v.isString() && !(attributes & kAccessor) ? v.asString()->toUtf8() : "";
    }
    return "";
  }

  std::string object(Object* o, size_t depth) {
    if (o->isWindow()) return "Window";
    if (o->objectClass() == ObjectClass::Host) return host(o);
    if (o->objectClass() == ObjectClass::Proxy) return "Proxy";
    if (o->isCallable()) {
      const std::string name = stringOf(o, vm_.names.name);
      return "function " + (name.empty() ? "(anonymous)" : name);
    }
    if (o->objectClass() == ObjectClass::Error) return error(o);
    if (const auto t = c_.timeOf(o)) {
      if (!std::isfinite(*t)) return "Invalid Date";
      return js::callMethod(vm_, o, vm_.key("toISOString"), {}).isString() ? js::callMethod(vm_, o, vm_.key("toISOString"), {}).asString()->toUtf8() : "Date";
    }
    if (const auto* r = as<RegExpObject>(o)) return "/" + r->source->toUtf8() + "/" + r->flagText->toUtf8();
    if (std::find(path_.begin(), path_.end(), o) != path_.end()) return "[circular]";
    if (const auto* p = as<PromiseObject>(o)) {
      return p->state == PromiseObject::State::Pending ? "Promise {pending}" : "Promise {" + nested(p->result, depth) + "}";
    }
    if (depth >= kMaxDepth) return o->objectClass() == ObjectClass::Array ? "[...]" : "{...}";
    path_.push_back(o);
    const std::string out = contents(o, depth);
    path_.pop_back();
    return out;
  }

  std::string nested(Value v, size_t depth) { return text(v, depth + 1); }

  std::string error(Object* o) {
    const std::string name = stringOf(o, vm_.names.name), message = stringOf(o, vm_.names.message);
    std::string stack = stringOf(o, vm_.names.stack);
    while (stack.ends_with('\n')) stack.pop_back();
    const std::string head = name + (message.empty() ? "" : ": " + message);
    return stack.empty() || stack.starts_with(head) ? (stack.empty() ? head : stack) : head + "\n" + stack;
  }

  std::string host(Object* o) {
    if (o == c_.global()) return "Window";
    auto* w = static_cast<Wrapper*>(o);
    if (w->isA(Id::DOMException)) {
      auto* e = static_cast<DOMException*>(w);
      return e->name + ": " + e->message;
    }
    if (w->isA(Id::Node)) {
      const dom::Node* n = static_cast<NodeWrapper*>(w)->node;
      if (const dom::Element* e = dom::asElement(n)) {
        std::string out = "<" + e->name().str();
        for (const dom::Attribute& a : e->attributes()) out += " " + a.name.str() + "=\"" + a.value + "\"";
        return out + ">";
      }
      if (const dom::Text* t = dom::asText(n)) return "\"" + t->data + "\"";
    }
    return info(w->id).name;
  }

  std::string contents(Object* o, size_t depth) {
    if (const auto* t = as<TypedArray>(o)) {
      std::string out = "[";
      for (size_t i = 0; i < std::min(t->length(), kMaxItems); ++i) out += (i ? ", " : "") + text(t->read(vm_, i), depth);
      return "TypedArray(" + std::to_string(t->length()) + ") " + out + (t->length() > kMaxItems ? ", ...]" : "]");
    }
    if (const auto* m = as<MapObject>(o); m || o->objectClass() == ObjectClass::Set) {
      const bool isSet = o->objectClass() == ObjectClass::Set;
      const HashTable& table = static_cast<MapObject*>(o)->table;
      std::string out;
      size_t n = 0;
      for (const auto& e : table.entries) {
        if (e.key.isEmpty()) continue;
        if (n++ == kMaxItems) {
          out += ", ...";
          break;
        }
        out += (out.empty() ? "" : ", ") + nested(e.key, depth) + (isSet ? "" : " => " + nested(e.value, depth));
      }
      return (isSet ? "Set(" : "Map(") + std::to_string(table.size) + ") {" + out + "}";
    }
    const bool isArray = o->objectClass() == ObjectClass::Array;
    std::string out;
    size_t n = 0;
    ValueList keys(vm_);
    Object::ordinaryOwnKeys(vm_, *o, keys);
    for (const Value key : keys) {
      const PropertyKey k = toPropertyKey(vm_, key);
      PropertyDescriptor d;
      if (!o->getOwnProperty(vm_, k, d) || !d.enumerable) continue;
      if (n++ == kMaxItems) {
        out += ", ...";
        break;
      }
      if (!out.empty()) out += ", ";
      if (!isArray || !k.isIndex()) out += k.toUtf8() + ": ";
      out += d.isAccessor() ? "[getter]" : nested(d.value, depth);
    }
    if (isArray) return "[" + out + "]";
    std::string name;
    if (o->prototype() && o->prototype() != vm_.intrinsic(Intrinsic::ObjectPrototype)) {
      Value constructor;
      uint8_t attributes = 0;
      if (o->prototype()->getDirect(vm_.names.constructor, constructor, attributes) && constructor.isObject() && !(attributes & kAccessor)) {
        name = stringOf(constructor.asObject(), vm_.names.name);
      }
    }
    return (name.empty() ? "" : name + " ") + "{" + out + "}";
  }

  Context& c_;
  VM& vm_;
  std::vector<Object*> path_;
};

std::string plain(Context& c, Value v) { return v.isString() ? v.asString()->toUtf8() : inspect(c, v); }

// With %s and so on in the first argument.
std::string formatted(Context& c, const Args& args, uint32_t from = 0) {
  std::string out;
  uint32_t next = from;
  if (args[from].isString() && args.count > from + 1) {
    const std::string format = args[next++].asString()->toUtf8();
    for (size_t i = 0; i < format.size(); ++i) {
      const char what = format[i] == '%' && i + 1 < format.size() ? format[i + 1] : 0;
      if (what == '%') {
        out += '%';
        ++i;
      } else if (what && std::string_view("sdifoOc").find(what) != std::string_view::npos && next < args.count) {
        const Value v = args[next++];
        ++i;
        if (what == 'c') continue;  // a style
        if ((what == 'd' || what == 'i') && v.isNumber()) {
          out += describe(Value::number(std::trunc(v.asNumber())));
        } else {
          out += plain(c, v);
        }
      } else {
        out += format[i];
      }
    }
    if (next < args.count) out += ' ';
  }
  for (uint32_t i = next; i < args.count; ++i) out += (i > next ? " " : "") + plain(c, args[i]);
  return out;
}

void write(Context& c, const char* level, const std::string& text) {
  c.client().console(level, std::string(2 * std::min<size_t>(c.groupDepth, 20), ' ') + text);
}

std::string label(Context& c, const Args& args) { return args[0].isUndefined() ? "default" : text(c, args[0]); }

template <char Level>
Value log(VM& vm, Args& args) {
  Context& c = Context::of(vm);
  write(c, Level == 'e' ? "error" : Level == 'w' ? "warn" : Level == 'd' ? "debug" : Level == 'i' ? "info" : "log", formatted(c, args));
  return {};
}

std::string elapsed(Context& c, const std::string& name) {
  const auto it = c.stopwatches.find(name);
  if (it == c.stopwatches.end()) return "";
  return name + ": " + describe(Value::number(std::round((c.now() - it->second) * 10) / 10)) + " ms";
}

}  // namespace

std::string inspect(Context& c, Value v) {
  std::string s = Inspector(c).text(v, 0);
  if (c.vm().hasException() && !c.vm().isTerminating()) c.vm().takeException();
  return s;
}

void installConsole(Context& c) {
  VM& v = c.vm();
  Object* o = v.object();
  defineTag(v, o, "console");
  defineFunctions(v, o, {
    {"log", log<'l'>, 0},
    {"info", log<'i'>, 0},
    {"warn", log<'w'>, 0},
    {"error", log<'e'>, 0},
    {"debug", log<'d'>, 0},
    {"dir", log<'l'>, 0},
    {"dirxml", log<'l'>, 0},
    {"table", log<'l'>, 0},
    {"trace", [](VM& vm, Args& args) -> Value {
       Context& ctx = Context::of(vm);
       write(ctx, "log", "Trace: " + formatted(ctx, args) + "\n" + vm.stackTrace());
       return {};
     }, 0},
    {"assert", [](VM& vm, Args& args) -> Value {
       if (toBoolean(args[0])) return {};
       Context& ctx = Context::of(vm);
       const std::string more = args.count > 1 ? formatted(ctx, args, 1) : "";
       write(ctx, "error", "Assertion failed" + (more.empty() ? "" : ": " + more));
       return {};
     }, 0},
    {"count", [](VM& vm, Args& args) -> Value {
       Context& ctx = Context::of(vm);
       const std::string name = label(ctx, args);
       write(ctx, "log", name + ": " + std::to_string(++ctx.counts[name]));
       return {};
     }, 0},
    {"countReset", [](VM& vm, Args& args) -> Value {
       Context& ctx = Context::of(vm);
       ctx.counts.erase(label(ctx, args));
       return {};
     }, 0},
    {"time", [](VM& vm, Args& args) -> Value {
       Context& ctx = Context::of(vm);
       ctx.stopwatches.emplace(label(ctx, args), ctx.now());
       return {};
     }, 0},
    {"timeLog", [](VM& vm, Args& args) -> Value {
       Context& ctx = Context::of(vm);
       const std::string s = elapsed(ctx, label(ctx, args));
       if (!s.empty()) write(ctx, "log", s + (args.count > 1 ? " " + formatted(ctx, args, 1) : ""));
       return {};
     }, 0},
    {"timeEnd", [](VM& vm, Args& args) -> Value {
       Context& ctx = Context::of(vm);
       const std::string name = label(ctx, args), s = elapsed(ctx, name);
       if (!s.empty()) write(ctx, "log", s);
       ctx.stopwatches.erase(name);
       return {};
     }, 0},
    {"group", [](VM& vm, Args& args) -> Value {
       Context& ctx = Context::of(vm);
       if (args.count > 0) write(ctx, "log", formatted(ctx, args));
       ++ctx.groupDepth;
       return {};
     }, 0},
    {"groupCollapsed", [](VM& vm, Args& args) -> Value {
       Context& ctx = Context::of(vm);
       if (args.count > 0) write(ctx, "log", formatted(ctx, args));
       ++ctx.groupDepth;
       return {};
     }, 0},
    {"groupEnd", [](VM& vm, Args&) -> Value {
       Context& ctx = Context::of(vm);
       if (ctx.groupDepth > 0) --ctx.groupDepth;
       return {};
     }, 0},
    {"clear", [](VM&, Args&) -> Value { return {}; }, 0},
  });
  c.global()->setDirect(v, v.key("console"), o, kHidden);
}

}  // namespace twb::bindings
