#pragma once

#include <string>
#include <string_view>
#include <vector>

#include "base/atom.h"
#include "bindings/interfaces.h"
#include "js/builtins/builtins.h"

// The JavaScript objects of the web platform: what they have in common.
namespace twb::bindings {

// ---- What the generated tables consist of ----

struct Member {
  enum Kind : uint8_t {
    Attribute,
    Operation,
    Handler,  // such as onclick
    Items,    // the iteration methods of a list
    Pairs,    // those of a map
  } kind;
  const char* name;
  js::NativeCode code, setter;
  uint8_t length;
  uint8_t flags;
  void (*pairs)(Context&, void* self, js::ValueList& keys, js::ValueList& values);
};
enum MemberFlags : uint8_t { kStatic = 1, kUnforgeable = 2, kOnlyIterator = 4, kSetlike = 8, kNotInWorker = 16, kOnlyWithServiceWorkers = 32,
                            kOnlyWithCaches = 64 };
struct Constant {
  const char* name;
  double value;
};
enum InterfaceFlags : uint16_t { kGlobal = 1, kNoObject = 2, kNamespace = 4, kInWorker = 8, kOnlyInWorker = 16, kWithServiceWorkers = 32, kOnlyInServiceWorker = 64,
                                 kNotInServiceWorker = 128,  // a dedicated worker's, which a service worker does not have
                                 kWithCaches = 256 };        // where the page has the caches (a secure context)
struct Interface {
  const char* name;
  uint16_t id, last;  // those derived from it have the numbers between
  uint16_t parent;
  const Member* members;
  size_t memberCount;
  const Constant* constants;
  size_t constantCount;
  js::NativeCode construct;
  uint8_t constructLength;
  uint16_t flags;
};
extern const Interface kInterfaces[];
extern const size_t kInterfaceCount;

inline const Interface& info(Id id) { return kInterfaces[static_cast<size_t>(id)]; }

// ---- Objects ----

// What all objects made here are. Created with Context::make() only.
class SvgAnimated;
class Wrapper : public js::Object {
 public:
  static constexpr js::ObjectClass kClass = js::ObjectClass::Host;
  Wrapper(js::Shape* shape, Id i) : Object(shape, kClass), id(i) {}
  bool isA(Id other) const {
    const auto n = static_cast<uint16_t>(id);
    return n >= info(other).id && n <= info(other).last;
  }
  // For those that are part of what an attribute of SVG says: what they are in, and at
  // the end the object for the attribute.
  virtual Wrapper* around() const { return nullptr; }
  virtual SvgAnimated* attribute() { return nullptr; }
  const Id id;
};

// An object with nothing of its own, whose functions get all from the context.
class Plain : public Wrapper {
 public:
  using Wrapper::Wrapper;
};

// An object with properties that are not stored as such: a list with indices, a
// map with names, or both.
class Exotic : public Wrapper {
 public:
  Exotic(js::Shape* shape, Id i) : Wrapper(shape, i) { flags_ |= kExoticIndex; }

  bool getOwnProperty(js::VM& vm, js::PropertyKey key, js::PropertyDescriptor& out) override;
  bool defineOwnProperty(js::VM& vm, js::PropertyKey key, const js::PropertyDescriptor& d) override;
  bool set(js::VM& vm, js::PropertyKey key, js::Value value, js::Value receiver) override;
  js::Value get(js::VM& vm, js::PropertyKey key, js::Value receiver) override;
  bool deleteProperty(js::VM& vm, js::PropertyKey key) override;
  void ownKeys(js::VM& vm, js::ValueList& out) override;
  bool preventExtensions(js::VM&) override { return false; }
  using Object::get;

  virtual bool hasIndices() const { return true; }
  virtual uint32_t size(Context&) { return 0; }
  virtual js::Value at(Context&, uint32_t) { return {}; }
  virtual bool setAt(Context&, uint32_t, js::Value) { return false; }
  // Value::empty() if there is none.
  virtual js::Value named(Context&, js::String*) { return js::Value::empty(); }
  virtual bool canSetNames() const { return false; }
  // Setting one makes a property of the object that this is a prototype of.
  virtual bool canHideNames() const { return false; }
  virtual void setNamed(Context&, js::String*, js::Value) {}
  virtual void removeNamed(Context&, js::String*) {}
  virtual bool canRemoveNames() const { return canSetNames(); }
  virtual void names(Context&, js::ValueList&) {}
  virtual bool areNamesEnumerable() const { return true; }
  // Names come before what the prototypes have.
  virtual bool overridesBuiltIns() const { return false; }

 private:
  js::Value lookUp(Context& c, js::PropertyKey key, bool& isIndex);
};

class AbortSignal;

struct Listener {
  Atom type;
  js::Value callback;     // undefined for a handler that was not compiled yet
  bool isCapture = false, isOnce = false, isPassive = false;
  bool isHandler = false;  // set through an attribute
  bool isRemoved = false;
  std::string source;      // of a handler from the document
};

class EventTarget : public Wrapper {
 public:
  using Wrapper::Wrapper;
  void trace(js::Tracer& t) override;

  bool hasListeners(const Atom& type) const;
  Listener* handler(const Atom& type);
  void addListener(Listener l);
  void removeListener(const Atom& type, js::Value callback, bool isCapture);
  // Null removes it. Those that are replaced keep their place.
  void setHandler(const Atom& type, js::Value callback, std::string source = {});
  void removeAllListeners();

  std::vector<Listener> listeners;
  int dispatching = 0;  // so that positions stay the same
};

// What events for a window are sent to, or for a worker. Scripts have the global object,
// or a WindowProxy, for it.
class WindowTarget final : public EventTarget {
 public:
  WindowTarget(js::Shape* shape, Id i, Context& c) : EventTarget(shape, i), context(c) {}
  void trace(js::Tracer& t) override;
  Context& context;
};

// Stands for a node. There is one at most for each.
class NodeWrapper final : public EventTarget {
 public:
  NodeWrapper(js::Shape* shape, Id i, dom::Node& n);
  ~NodeWrapper() override;
  void trace(js::Tracer& t) override;
  // What can be got to from a node, for those that know it without its wrapper.
  static void traceFrom(js::Tracer& t, dom::Node& node);

  dom::Node* const node;
  // Objects that always are the same, such as `style`; by name.
  std::vector<std::pair<const char*, js::Object*>> parts;
};

}  // namespace twb::bindings
