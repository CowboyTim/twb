#pragma once

#include <cmath>
#include <optional>
#include <string>

#include "bindings/context.h"
#include "bindings/objects.h"
#include "bindings/sanitizer.h"
#include "bindings/trusted.h"

// What the generated functions use, and those written by hand for the same
// purpose: conversions between JavaScript and C++.
namespace twb::bindings {

using js::Args;
using js::Value;
using js::VM;

// ---- From JavaScript; all but native() may throw ----

inline bool toBool(VM&, Value v) { return js::toBoolean(v); }
// The event that a handler such as "onclick" is for.
std::string handlerEvent(std::string_view name);

int32_t toLong(VM& vm, Value v);
int32_t toLongInRange(VM& vm, Value v);  // throws for what is none
inline uint32_t toUnsignedLong(VM& vm, Value v) { return static_cast<uint32_t>(toLong(vm, v)); }
int32_t toShort(VM& vm, Value v);
uint32_t toUnsignedShort(VM& vm, Value v);
uint32_t toOctet(VM& vm, Value v);
double toDouble(VM& vm, Value v);
double toFinite(VM& vm, Value v);
float toFloat(VM& vm, Value v);  // throws if it is too large, or no number
double toLongLong(VM& vm, Value v);
void scroll(Context& c, const dom::Element* e, Value x, Value y, bool isRelative);  // null: the page
std::string toText(VM& vm, Value v);
std::string toByteText(VM& vm, Value v);

// The dom::Node or Wrapper of an object of this interface, or null. All classes
// derive from one other only, so the address is the same for each of them.
void* native(Context& c, Value v, Id id);
void* nativeThis(Context& c, Args& args, Id id);
template <typename T>
T* objectOf(Context& c, Value v, Id id) { return static_cast<T*>(native(c, v, id)); }

inline std::span<const Value> rest(const Args& args, size_t from) {
  return args.count > from ? std::span<const Value>(args.values + from, args.count - from) : std::span<const Value>();
}

// ---- To JavaScript ----

inline Value toJs(Context&, Value v) { return v; }
inline Value toJs(Context&, bool b) { return b; }
inline Value toJs(Context&, int32_t i) { return i; }
inline Value toJs(Context&, uint32_t u) { return Value::number(u); }
inline Value toJs(Context&, double d) { return Value::number(d); }
inline Value toJs(Context&, float f) { return Value::number(static_cast<double>(f)); }
inline Value toJs(Context& c, const std::string& s) { return c.vm().string(s); }
inline Value toJs(Context&, const js::Object* o) { return o ? Value(o) : Value::null(); }
Value toJs(Context& c, const dom::Node* n);
Value toJs(Context& c, const Wrapper* w);
// A class that is not defined here would become a boolean.
Value toJs(Context&, const void*) = delete;
template <typename T>
Value toJs(Context& c, const std::optional<T>& o) { return o ? toJs(c, *o) : Value::null(); }

// ---- Around a call ----

inline Value done(Context& c, Value v = {}) {
  if (c.vm().hasException()) return {};
  c.afterOperation();
  return v;
}
Value illegal(VM& vm, const char* interface, const char* member);
Value tooFew(VM& vm, const char* name, int required);
Value needsNew(VM& vm, const char* name);
// A rejected promise for the exception that has been thrown.
Value rejected(VM& vm);
// Gives the new object the prototype of the class that was asked for.
Value constructed(Context& c, Args& args, Value object);
void replaceProperty(Context& c, Args& args, const char* name);

// ---- Attributes that say what the document says ----

std::string reflectUrl(Context& c, const dom::Element& e, std::string_view name);
std::string reflectOneOf(const dom::Element& e, std::string_view name, std::string_view values,
                         std::string_view missing, std::string_view invalid);
inline std::optional<std::string> textOrNull(const std::string* s) { return s ? std::optional(*s) : std::nullopt; }
int32_t reflectNumber(const dom::Element& e, std::string_view name, int32_t other, bool isSigned);

// ---- For the functions behind them ----

// For functions that return nothing.
inline void typeError(Context& c, const std::string& message) { c.vm().throwTypeError(message); }
inline void domError(Context& c, const char* name, const std::string& message) { c.throwDom(name, message); }

// A property of a dictionary; undefined if it is not there or `v` is no object.
Value member(VM& vm, Value v, const char* name);
std::string text(Context& c, Value v);  // never throws
// Adds a value to an array, or a property to an object.
inline void put(Context& c, js::Object* o, const char* name, Value v) { o->setDirect(c.vm(), c.vm().key(name), v); }
// An array of strings.
js::Array* toArray(Context& c, const std::vector<std::string>& texts);

// Offsets between UTF-16, which scripts count in, and bytes.
size_t utf16Length(std::string_view utf8);
size_t toByteOffset(std::string_view utf8, size_t utf16);
inline size_t toUtf16Offset(std::string_view utf8, size_t bytes) { return utf16Length(utf8.substr(0, bytes)); }

}  // namespace twb::bindings
