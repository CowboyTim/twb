#include "bindings/glue.h"

#include <algorithm>
#include <charconv>

#include "base/strings.h"

namespace twb::bindings {

using namespace js;

// ---- Conversions ----

int32_t toLong(VM& vm, Value v) { return v.isInt() ? v.asInt() : toInt32(vm, v); }
int32_t toLongInRange(VM& vm, Value v) {
  TRY(const double d, toNumber(vm, v));
  if (!std::isfinite(d) || std::trunc(d) < -2147483648.0 || std::trunc(d) > 2147483647.0) return vm.throwTypeError("the number is out of range"), 0;
  return static_cast<int32_t>(d);
}
int32_t toShort(VM& vm, Value v) { return static_cast<int16_t>(toLong(vm, v)); }
uint32_t toUnsignedShort(VM& vm, Value v) { return static_cast<uint16_t>(toLong(vm, v)); }
uint32_t toOctet(VM& vm, Value v) { return static_cast<uint8_t>(toLong(vm, v)); }
double toDouble(VM& vm, Value v) { return toNumber(vm, v); }

double toFinite(VM& vm, Value v) {
  TRY(const double d, toNumber(vm, v));
  if (!std::isfinite(d)) return vm.throwTypeError("the number is not finite");
  return d;
}

float toFloat(VM& vm, Value v) {
  TRY(const double d, toFinite(vm, v));
  const auto f = static_cast<float>(d);
  if (!std::isfinite(f)) return vm.throwTypeError("the number is too large");
  return f;
}

double toLongLong(VM& vm, Value v) {
  TRY(const double d, toNumber(vm, v));
  return std::isfinite(d) ? std::trunc(d) : 0;
}

std::string toText(VM& vm, Value v) {
  TRY(const String* s, js::toString(vm, v));
  return s->toUtf8();
}

std::string toByteText(VM& vm, Value v) {
  TRY(const String* s, js::toString(vm, v));
  const Chars c = s->chars();
  std::string out;
  for (uint32_t i = 0; i < c.size; ++i) {
    if (c[i] > 255) return vm.throwTypeError("the text has characters that do not fit in a byte");
    out += static_cast<char>(c[i]);
  }
  // Header values are kept as UTF-8, like all other text.
  return Chars(out.data(), static_cast<uint32_t>(out.size()), false).toUtf8();
}

void* native(Context& c, Value v, Id id) {
  if (!v.isObject()) return nullptr;
  Object* o = v.asObject();
  if (o->isWindow()) {
    Context* const w = info(id).id <= info(Id::Window).id && info(id).last >= info(Id::Window).id ? contextOf(*o) : nullptr;
    return w && c.isSameOrigin(*w) ? &w->window() : nullptr;
  }
  if (o->objectClass() != ObjectClass::Host) return nullptr;
  auto* w = static_cast<Wrapper*>(o);
  if (!w->isA(id)) return nullptr;
  if (w->isA(Id::Node) && id != Id::EventTarget) return static_cast<NodeWrapper*>(w)->node;
  return w;
}

void* nativeThis(Context& c, Args& args, Id id) {
  // Functions of the window may be called without it.
  return native(c, args.thisValue.isNullish() ? Value(c.global()) : args.thisValue, id);
}

Value toJs(Context& c, const dom::Node* n) { return n ? Value(c.wrap(const_cast<dom::Node&>(*n))) : Value::null(); }

Value toJs(Context& c, const Wrapper* w) {
  if (!w) return Value::null();
  return w->id == Id::Window ? c.windowOf(static_cast<const WindowTarget*>(w)->context.frame()) : Value(w);
}

// ---- Around a call ----

Value illegal(VM& vm, const char* interface, const char* name) {
  return vm.throwTypeError(std::string("'") + name + "' was called on something that is no " + interface);
}

Value tooFew(VM& vm, const char* name, int required) {
  return vm.throwTypeError(std::string("'") + name + "' needs at least " + std::to_string(required) + " argument" + (required == 1 ? "" : "s"));
}

Value needsNew(VM& vm, const char* name) { return vm.throwTypeError(std::string("'") + name + "' needs 'new'"); }

Value rejected(VM& vm) {
  if (vm.isTerminating()) return {};
  const Value error = vm.takeException();
  PromiseObject* p = newPromise(vm);
  rejectPromise(vm, p, error);
  return p;
}

Value constructed(Context& c, Args& args, Value object) {
  VM& vm = c.vm();
  if (args.newTarget == Value(args.callee) || !args.newTarget.isObject() || !object.isObject()) return object;
  TRY(const Value p, args.newTarget.asObject()->get(vm, vm.names.prototype));
  if (p.isObject()) object.asObject()->setPrototype(vm, p.asObject());
  return object;
}

void replaceProperty(Context& c, Args& args, const char* name) {
  Object* o = args.thisValue.isObject() ? args.thisValue.asObject() : c.global();
  o->defineOwnProperty(c.vm(), c.vm().key(name), PropertyDescriptor::data(args[0], kDefault));
}

// ---- Reflection ----

std::string reflectUrl(Context& c, const dom::Element& e, std::string_view name) {
  const std::string* v = e.attribute(name);
  if (!v) return "";
  const auto u = c.resolve(*v);
  return u ? u->href() : *v;
}

std::string reflectOneOf(const dom::Element& e, std::string_view name, std::string_view values,
                         std::string_view missing, std::string_view invalid) {
  const std::string* v = e.attribute(name);
  if (!v) return std::string(missing);
  for (size_t at = 0; at <= values.size();) {
    const size_t end = std::min(values.find('|', at), values.size());
    if (equalsIgnoreAsciiCase(values.substr(at, end - at), *v)) return std::string(values.substr(at, end - at));
    at = end + 1;
  }
  return std::string(invalid);
}

int32_t reflectNumber(const dom::Element& e, std::string_view name, int32_t other, bool isSigned) {
  std::string_view s = e.attributeOrEmpty(name);
  while (!s.empty() && dom::isHtmlSpace(s[0])) s.remove_prefix(1);
  if (s.starts_with('+')) s.remove_prefix(1);
  int32_t n = 0;
  if (std::from_chars(s.data(), s.data() + s.size(), n).ec != std::errc()) return other;
  return n < 0 && (!isSigned || other == -1) ? other : n;
}

// ---- Helpers ----

Value member(VM& vm, Value v, const char* name) { return v.isObject() ? v.asObject()->get(vm, vm.key(name)) : Value(); }

std::string text(Context& c, Value v) {
  VM& vm = c.vm();
  if (v.isSymbol()) return describe(v);
  std::string s = toText(vm, v);
  if (vm.hasException()) {
    if (!vm.isTerminating()) vm.takeException();
    return "[object]";
  }
  return s;
}

Array* toArray(Context& c, const std::vector<std::string>& texts) {
  Array* a = c.vm().array();
  for (const std::string& s : texts) a->push(c.vm().string(s));
  return a;
}

size_t utf16Length(std::string_view s) {
  size_t n = 0;
  for (const char ch : s) {
    const auto b = static_cast<uint8_t>(ch);
    n += ((b & 0xC0) != 0x80 ? 1u : 0u) + (b >= 0xF0 ? 1u : 0u);
  }
  return n;
}

size_t toByteOffset(std::string_view s, size_t utf16) {
  size_t at = 0;
  while (at < s.size() && utf16 > 0) {
    const auto b = static_cast<uint8_t>(s[at]);
    const size_t units = b >= 0xF0 ? 2 : 1;
    if (utf16 < units) break;  // within a character: before it
    utf16 -= units;
    at += b >= 0xF0 ? 4 : b >= 0xE0 ? 3 : b >= 0xC0 ? 2 : 1;
  }
  return std::min(at, s.size());
}

}  // namespace twb::bindings
