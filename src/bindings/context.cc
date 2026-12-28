#include "bindings/context.h"

#include <algorithm>
#include <cmath>
#include <ctime>

#include "base/log.h"
#include "base/strings.h"
#include "bindings/caches.h"
#include "bindings/custom_elements.h"
#include "bindings/editor.h"
#include "bindings/glue.h"
#include "bindings/messages.h"
#include "bindings/mutation.h"
#include "bindings/objects.h"
#include "bindings/observers.h"
#include "bindings/scripts.h"
#include "bindings/service_worker.h"
#include "bindings/streams.h"
#include "csp/sandbox.h"
#include "dom/forms.h"

namespace twb::bindings {

using namespace js;

namespace {

constexpr auto kFrameTime = std::chrono::milliseconds(16);

Value constructNothing(VM& vm, Args&) { return vm.throwTypeError("this cannot be constructed"); }

Atom handlerType(const Args& args) {
  return Atom(captured(args, 0).asString()->toUtf8());
}

// Whose handler it is: <body> has some of the window.
EventTarget* handlerTarget(Context& c, Args& args, const Atom& type) {
  auto* t = static_cast<EventTarget*>(nativeThis(c, args, Id::EventTarget));
  if (t && t->isA(Id::HTMLBodyElement) && isForwardedToWindow(type.str())) return &c.window();
  return t;
}

const Member* pairsMember(const Args& args) {
  const Interface& i = kInterfaces[captured(args, 0).asInt()];
  for (size_t k = 0; k < i.memberCount; ++k) {
    if (i.members[k].kind == Member::Pairs) return &i.members[k];
  }
  return nullptr;
}

bool readPairs(Context& c, Args& args, ValueList& keys, ValueList& values) {
  void* self = nativeThis(c, args, static_cast<Id>(captured(args, 0).asInt()));
  if (!self) return illegal(c.vm(), kInterfaces[captured(args, 0).asInt()].name, "entries"), false;
  pairsMember(args)->pairs(c, self, keys, values);
  return !c.vm().hasException();
}

template <ArrayIterator::Kind K>
Value iteratePairs(VM& vm, Args& args) {
  ValueList keys(vm), values(vm);
  if (!readPairs(Context::of(vm), args, keys, values)) return {};
  Array* a = vm.array();
  for (size_t i = 0; i < keys.size(); ++i) {
    a->push(K == ArrayIterator::Keys ? keys[i] : K == ArrayIterator::Values ? values[i] : Value(vm.arrayFrom({keys[i], values[i]})));
  }
  return makeArrayIterator(vm, a, ArrayIterator::Values);
}

Value forEachPair(VM& vm, Args& args) {
  ValueList keys(vm), values(vm);
  if (!readPairs(Context::of(vm), args, keys, values)) return {};
  if (!isCallable(args[0])) return vm.throwTypeError("argument 1 is not a function");
  for (size_t i = 0; i < keys.size(); ++i) {
    TRY_VOID(call(vm, args[0], args[1], {values[i], keys[i], args.thisValue}));
  }
  return {};
}

// Frames, and elements of the document whose id or name a script may use like a
// variable.
class WindowProperties final : public Exotic {
 public:
  WindowProperties(Shape* shape, Id i, Context& c) : Exotic(shape, i), c_(c) {}
  bool areNamesEnumerable() const override { return false; }
  bool canHideNames() const override { return true; }
  uint32_t size(Context&) override { return static_cast<uint32_t>(c_.frame().visibleChildren().size()); }
  Value at(Context&, uint32_t i) override { return c_.windowOf(*c_.frame().visibleChildren()[i]); }
  Value named(Context&, String* name) override {
    Context& c = c_;
    if (name->empty()) return Value::empty();
    const std::string s = name->toUtf8();
    if (Frame* f = c.frame().visibleChild(s)) return c.windowOf(*f);
    if (const dom::Element* e = c.document().elementById(s)) return toJs(c, e);
    if (names_ != c.document().version()) {
      names_ = c.document().version();
      byName_.clear();
      for (dom::Node* n = &c.document(); n; n = n->next(&c.document())) {
        dom::Element* e = dom::asElement(n);
        if (!e || !(e->isHtml("form") || e->isHtml("img") || e->isHtml("embed") || e->isHtml("object"))) continue;
        if (const std::string* own = e->attribute("name")) byName_.emplace(*own, e);
      }
    }
    const auto it = byName_.find(s);
    return it == byName_.end() ? Value::empty() : toJs(c, it->second);
  }

 private:
  Context& c_;
  uint64_t names_ = UINT64_MAX;
  std::unordered_map<std::string, dom::Element*> byName_;
};

// Controls as properties of their form, and forms as those of the document. This
// stands among the prototypes, behind that of the interface itself.
class NamedElements final : public Wrapper {
 public:
  NamedElements(Shape* shape, Id i) : Wrapper(shape, i) { flags_ |= kExoticIndex; }
  Value get(VM& vm, PropertyKey key, Value receiver) override {
    Context& c = Context::of(vm);
    dom::Node* self = key.isSymbol() ? nullptr : objectOf<dom::Node>(c, receiver, Id::Node);
    if (!self) return Object::get(vm, key, receiver);
    if (dom::Element* e = dom::asElement(self); e && e->isHtml("form")) {
      Collection* controls = HTMLFormElement_elements(c, *e);
      if (key.isIndex()) return key.index() < controls->size(c) ? controls->at(c, key.index()) : Value();
      const Value v = controls->named(c, key.string());
      if (!v.isEmpty()) return v;
    } else if (e && e->isHtml("select") && key.isIndex()) {
      Collection* options = HTMLSelectElement_options(c, *e);
      return key.index() < options->size(c) ? options->at(c, key.index()) : Value();
    } else if (self->type() == dom::NodeType::Document && key.isString()) {
      const std::string name = key.string()->toUtf8();
      for (dom::Node* n = self; n; n = n->next(self)) {
        const dom::Element* found = dom::asElement(n);
        if (found && (found->isHtml("form") || found->isHtml("img")) && found->attributeOrEmpty("name") == name) return toJs(c, found);
      }
    }
    return Object::get(vm, key, receiver);
  }
  using Object::get;
  // The options of a <select> can be replaced this way too.
  bool set(VM& vm, PropertyKey key, Value value, Value receiver) override {
    Context& c = Context::of(vm);
    dom::Element* e = key.isIndex() ? objectOf<dom::Element>(c, receiver, Id::HTMLSelectElement) : nullptr;
    if (!e) return Object::set(vm, key, value, receiver);
    HTMLSelectElement_options(c, *e)->setAt(c, key.index(), value);
    c.world().afterOperation();
    return !vm.hasException();
  }
  using Object::set;
};

}  // namespace

// Keeps what the context needs.
class Context::Roots final : public Cell {
 public:
  explicit Roots(Context& c) : Cell(CellKind::Other), c_(c) {}
  ~Roots() override { c_.isCollected_ = true; }
  void trace(Tracer& t) override { c_.trace(t); }

 private:
  Context& c_;
};

double wallTime() {
  timespec now{};
  ::clock_gettime(CLOCK_REALTIME, &now);
  return std::floor(static_cast<double>(now.tv_sec) * 1e3 + static_cast<double>(now.tv_nsec) / 1e6);
}

Context::Context(Client& client, dom::Document& document, const url::Url& url, Settings settings)
    : client_(&client), document_(document), url_(url), origin_(std::move(settings.origin)), base_(std::move(settings.base)),
      sandbox_(settings.sandbox), runsScripts_(!(sandbox_ & csp::kNoScripts)), isWorker_(settings.isWorker), isShared_(settings.isShared), isServiceWorker_(settings.isServiceWorker),
      frame_(settings.frame ? std::move(settings.frame) : std::make_shared<Frame>()),
      keptWorld_(settings.world ? std::move(settings.world) : std::make_shared<World>()), world_(*keptWorld_), vm_(world_.vm_) {
  timeOrigin = wallTime();
  watchers_ = std::make_unique<Watchers>();
  customReactions_ = std::make_unique<CustomReactions>(*this);
  scripts_ = std::make_unique<Scripts>(*this);
  Realm* const before = vm_.realm();
  realm_ = vm_.createRealm();
  realm_->host = this;
  static_cast<GlobalObject*>(realm_->global)->window = frame_.get();
  auto* const roots = vm_.heap().make<Roots>(*this);
  realm_->hostCell = roots;
  roots_ = std::make_unique<Handle<Roots>>(vm_, roots);
  world_.live_.push_back(this);
  vm_.enterRealm(realm_);
  install();
  document_.observer = this;
  wrap(document_);
  document_.selection().onChange = [this] { selectionChanged(); };
  if (before) vm_.enterRealm(before);
  frame_->setContext(this);
}

namespace {
// No message comes to a document that is gone.
void closeAll(const std::set<MessagePort*>& ports) {
  for (MessagePort* p : ports) {
    p->release();
  }
}
}  // namespace

Context::~Context() {
  closeAll(*ports);
  alive_.reset();
  cancelFetches();
  if (!isRetired_) release();
  forgetAll(document_);
  for (const auto& d : documents_) forgetAll(*d);
  document_.observer = nullptr;
  document_.selection().onChange = nullptr;
  for (const auto& d : documents_) d->observer = nullptr;
  if (frame_->knownContext() == this) frame_->setContext(nullptr);
}

void Context::cancelFetches() {
  for (const auto& [id, f] : fetches_) {
    if (!f->isKeptAlive) client_->cancelFetch(f->id);
  }
  for (const auto& [id, w] : std::exchange(workers_, {})) client_->stopWorker(id);
  // What they hold goes now, while the heap is still there.
  sharedFailures_.clear();
  world_.blobs->removeOf(this);
}

void Context::release() {
  std::erase(world_.live_, this);
  if (vm_.realm() == realm_ && !world_.live_.empty()) vm_.enterRealm(world_.live_[0]->realm_);
  tasks_.clear();
  fetches_.clear();
  sockets_.clear();
  scripts_ = nullptr;
  roots_ = nullptr;
}

void Context::retire(std::unique_ptr<Context> c, std::unique_ptr<dom::Document> document) {
  World& world = c->world_;
  TWB_CHECK(world.depth_ == 0);
  if (world.live_.size() == 1) {
    // Nobody else is left. The document has to go after what refers to it.
    c = nullptr;
    return;
  }
  Context& x = *c;
  TWB_CHECK(document.get() == &x.document_);
  closeAll(*x.ports);
  x.alive_ = std::make_shared<int>(0);  // what was planned does not happen
  x.cancelFetches();
  if (x.caches_) x.caches_->end();  // releases the caches while the client is still there
  // A document that is gone keeps its eval policy, as a script of it may still call Function() (HTML: EnsureCSPDoesNotBlockStringCompilation).
  x.evalWhenRetired_ = x.client_->allowsEvalSilently();
  x.client_ = &nullClient();
  x.isRetired_ = true;
  x.ownDocument_ = std::move(document);
  x.fetches_.clear();
  x.sockets_.clear();
  x.timers_.clear();
  x.frames_.clear();
  x.tasks_.clear();
  x.rejections_.clear();
  std::erase_if(x.observers().registrations, [&](const auto& r) { return &r.node->node->document() == &x.document_; });
  x.roots_ = nullptr;
  std::erase(world.live_, &x);
  if (x.vm_.realm() == x.realm_) x.vm_.enterRealm(world.live_[0]->realm_);
  world.gone_.push_back(std::move(c));
  x.keptWorld_ = nullptr;  // not the last one
}

Value Context::windowOf(Frame& other) { return &other == frame_.get() ? Value(global()) : Value(world_.proxy(other)); }

void Context::install() {
  prototypes_.resize(kInterfaceCount);
  const bool hasServiceWorkers = client().hasServiceWorkerContainer();
  const bool hasCaches = client().hasCaches();
  std::vector<Object*> constructors(kInterfaceCount);
  std::unordered_map<std::string_view, std::pair<Object*, Object*>> handlers;
  Object* const global = realm_->global;
  const auto accessor = [&](Object* o, const char* name, Value get, Value set, uint8_t attributes) {
    o->setDirect(vm_, vm_.key(name), Value::cell(vm_.heap().make<Accessor>(get, set)), static_cast<uint8_t>(attributes | kAccessor));
  };
  for (size_t n = 1; n < kInterfaceCount; ++n) {
    const Interface& i = kInterfaces[n];
    const Id id = static_cast<Id>(n);
    Object* parent = i.parent ? prototypes_[i.parent] : vm_.intrinsic(Intrinsic::ObjectPrototype);
    if (id == Id::DOMException) parent = vm_.intrinsic(Intrinsic::ErrorPrototype);
    // Each global scope puts its members on the global object, so only the one of this worker may be there.
    const bool isOtherScope = (id == Id::DedicatedWorkerGlobalScope && (isShared_ || isServiceWorker_)) || (id == Id::SharedWorkerGlobalScope && !isShared_);
    // Service workers are not there where the page may not have them, so that pages can tell.
    const bool isServiceWorkerOnly = (!hasServiceWorkers && (i.flags & kWithServiceWorkers)) || ((i.flags & kOnlyInServiceWorker) && !isServiceWorker_);
    // What only dedicated workers have, such as Worker and XMLHttpRequest, is not in a service worker.
    const bool isNotInServiceWorker = (i.flags & kNotInServiceWorker) && isServiceWorker_;
    // Where the page is not in a secure context, there is no Cache API at all.
    const bool isWithoutCaches = (i.flags & kWithCaches) && !hasCaches;
    if (isOtherScope || isServiceWorkerOnly || isNotInServiceWorker || isWithoutCaches || (isWorker_ ? !(i.flags & (kInWorker | kOnlyInWorker)) : (i.flags & kOnlyInWorker) != 0)) {
      prototypes_[n] = vm_.objectWith(parent);  // for the platform itself
      continue;
    }
    if (id == Id::Window) {
      auto* names = vm_.heap().make<WindowProperties>(vm_.rootShape(parent), Id::EventTarget, *this);
      defineTag(vm_, names, "WindowProperties");
      parent = names;
    }
    if (id == Id::Document || id == Id::HTMLFormElement || id == Id::HTMLSelectElement) parent = vm_.heap().make<NamedElements>(vm_.rootShape(parent), Id::EventTarget);
    Object* const p = prototypes_[n] = vm_.objectWith(parent);
    NativeFunction* f = makeNative(vm_, i.construct ? i.construct : constructNothing, vm_.key(i.name), i.constructLength, true,
                                   i.parent ? constructors[i.parent] : nullptr);
    constructors[n] = f;
    f->setDirect(vm_, vm_.names.prototype, p, kNone);
    p->setDirect(vm_, vm_.names.constructor, f, kHidden);
    defineTag(vm_, p, i.name);
    // A namespace has only functions, and is no function itself.
    Object* const statics = i.flags & kNamespace ? vm_.objectWith(vm_.intrinsic(Intrinsic::ObjectPrototype)) : f;
    if (i.flags & kNamespace) defineTag(vm_, statics, i.name);
    if (!(i.flags & kNoObject)) global->setDirect(vm_, vm_.key(i.name), statics, kHidden);
    for (size_t k = 0; k < i.constantCount; ++k) {
      for (Object* o : {static_cast<Object*>(f), p}) {
        o->setDirect(vm_, vm_.key(i.constants[k].name), Value::number(i.constants[k].value), kEnumerable);
      }
    }
    for (size_t k = 0; k < i.memberCount; ++k) {
      const Member& m = i.members[k];
      if (isWorker_ && m.flags & kNotInWorker) continue;
      if (!hasServiceWorkers && (m.flags & kOnlyWithServiceWorkers)) continue;
      if (!hasCaches && (m.flags & kOnlyWithCaches)) continue;
      // What cannot be changed would have to be on each object. Only those of the
      // window, of which there is one, are.
      Object* const o = m.flags & kStatic ? statics : i.flags & kGlobal ? global : p;
      const uint8_t configurable = m.flags & kUnforgeable ? 0 : kConfigurable;
      switch (m.kind) {
        case Member::Attribute: {
          const PropertyKey name = vm_.key(m.name);
          const Value set = m.setter ? Value(makeNative(vm_, m.setter, name, 1, false, nullptr, "set")) : Value();
          accessor(o, m.name, makeNative(vm_, m.code, name, 0, false, nullptr, "get"), set, kEnumerable | configurable);
          break;
        }
        case Member::Operation: {
          const PropertyKey name = vm_.key(m.name);
          o->setDirect(vm_, name, makeNative(vm_, m.code, name, m.length),
                       static_cast<uint8_t>(kEnumerable | configurable | (configurable ? kWritable : 0)));
          break;
        }
        case Member::Handler: {
          handlerNames_.insert(m.name);
          auto& [get, set] = handlers[m.name];
          if (!get) {
            String* type = vm_.string(handlerEvent(m.name));
            get = makeClosure(vm_, [](VM& vm, Args& args) -> Value {
              Context& c = Context::of(vm);
              const Atom type_ = handlerType(args);
              EventTarget* t = handlerTarget(c, args, type_);
              if (!t) return Value::null();
              Listener* l = t->handler(type_);
              if (!l) return Value::null();
              return l->callback.isUndefined() ? c.compileHandler(*t, *l) : l->callback;
            }, 0, {type});
            set = makeClosure(vm_, [](VM& vm, Args& args) -> Value {
              Context& c = Context::of(vm);
              const Atom type_ = handlerType(args);
              EventTarget* t = handlerTarget(c, args, type_);
              if (!t) return vm.throwTypeError("'this' is no event target");
              t->setHandler(type_, args[0].isObject() ? args[0] : Value::null());
              if (t->isA(Id::MessagePort) && type_ == "message") static_cast<MessagePort*>(t)->start();
              // Setting onmessage starts the messages of a service worker container, as startMessages() does.
              if (t->isA(Id::ServiceWorkerContainer) && type_ == "message") c.serviceWorkers().startMessages();
              return {};
            }, 1, {type});
          }
          accessor(o, m.name, get, set, kEnumerable | kConfigurable);
          break;
        }
        case Member::Items: {
          Object* array = vm_.intrinsic(Intrinsic::ArrayPrototype);
          o->setDirect(vm_, vm_.symbols.iterator, vm_.intrinsic(Intrinsic::ArrayValues), kHidden);
          if (m.flags & kOnlyIterator) break;
          o->setDirect(vm_, vm_.key("values"), vm_.intrinsic(Intrinsic::ArrayValues), kDefault);
          for (const char* name : {"keys", "entries", "forEach"}) {
            o->setDirect(vm_, vm_.key(name), array->get(vm_, vm_.key(name)), kDefault);
          }
          break;
        }
        case Member::Pairs: {
          const Value which = static_cast<int32_t>(n);
          Object* entries = makeClosure(vm_, iteratePairs<ArrayIterator::Entries>, 0, {which});
          setFunctionName(vm_, entries, vm_.key("entries"));
          Object* values = makeClosure(vm_, iteratePairs<ArrayIterator::Values>, 0, {which});
          setFunctionName(vm_, values, vm_.key("values"));
          o->setDirect(vm_, vm_.symbols.iterator, m.flags & kSetlike ? values : entries, kHidden);
          o->setDirect(vm_, vm_.key("entries"), entries, kDefault);
          o->setDirect(vm_, vm_.key("keys"), makeClosure(vm_, iteratePairs<ArrayIterator::Keys>, 0, {which}), kDefault);
          o->setDirect(vm_, vm_.key("values"), values, kDefault);
          o->setDirect(vm_, vm_.key("forEach"), makeClosure(vm_, forEachPair, 1, {which}), kDefault);
          break;
        }
      }
    }
  }
  const Id own = !isWorker_ ? Id::Window : isServiceWorker_ ? Id::ServiceWorkerGlobalScope : isShared_ ? Id::SharedWorkerGlobalScope : Id::DedicatedWorkerGlobalScope;
  global->setPrototype(vm_, prototype(own));
  installStreams(*this, prototype(Id::ReadableStream));
  // What the platform uses itself.
  const Value json = global->get(vm_, vm_.key("JSON"));
  singles_["JSON.parse"] = member(vm_, json, "parse").asObject();
  singles_["JSON.stringify"] = member(vm_, json, "stringify").asObject();
  singles_["Date"] = global->get(vm_, vm_.key("Date")).asObject();
  singles_["getTime"] = member(vm_, vm_.intrinsic(Intrinsic::DatePrototype), "getTime").asObject();
  window_ = make<WindowTarget>(own, *this);
  global->setDirect(vm_, vm_.key("webkitURL"), constructors[static_cast<size_t>(Id::URL)], kHidden);
  installConsole(*this);
  if (isWorker_) return;

  // Constructors with a name of their own.
  const auto element = [&](const char* name, NativeCode code, int length, Id id) {
    NativeFunction* f = makeNative(vm_, code, vm_.key(name), length, true);
    f->setDirect(vm_, vm_.names.prototype, prototype(id), kNone);
    global->setDirect(vm_, vm_.key(name), f, kHidden);
  };
  element("Image", [](VM& vm, Args& args) -> Value {
    if (!args.isConstruct()) return needsNew(vm, "Image");
    Context& c = Context::of(vm);
    dom::Element& e = c.document().createElement("img");
    const char* const names[] = {"width", "height"};
    for (size_t i = 0; i < 2; ++i) {
      if (args[i].isUndefined()) continue;
      TRY(const uint32_t n, toUnsignedLong(vm, args[i]));
      e.setAttribute(Atom(names[i]), std::to_string(n));
    }
    return c.wrap(e);
  }, 0, Id::HTMLImageElement);
  element("Audio", [](VM& vm, Args& args) -> Value {
    if (!args.isConstruct()) return needsNew(vm, "Audio");
    Context& c = Context::of(vm);
    dom::Element& e = c.document().createElement("audio");
    if (!args[0].isUndefined()) {
      TRY(const std::string src, toText(vm, args[0]));
      e.setAttribute(Atom("src"), src);
    }
    return c.wrap(e);
  }, 0, Id::HTMLAudioElement);
  element("Option", [](VM& vm, Args& args) -> Value {
    if (!args.isConstruct()) return needsNew(vm, "Option");
    Context& c = Context::of(vm);
    dom::Element& e = c.document().createElement("option");
    if (!args[0].isUndefined()) {
      TRY(const std::string s, toText(vm, args[0]));
      if (!s.empty()) e.append(c.document().createText(s));
    }
    if (!args[1].isUndefined()) {
      TRY(const std::string s, toText(vm, args[1]));
      e.setAttribute(Atom("value"), s);
    }
    if (toBoolean(args[2])) e.setAttribute(Atom("selected"), "");
    if (toBoolean(args[3])) {
      e.control().isChecked = e.control().hasChecked = true;
    }
    return c.wrap(e);
  }, 0, Id::HTMLOptionElement);
  global->setDirect(vm_, vm_.key("WebKitCSSMatrix"), constructors[static_cast<size_t>(Id::DOMMatrix)], kHidden);
  for (const auto& [old, now] : {std::pair("SVGPoint", Id::DOMPoint), std::pair("SVGRect", Id::DOMRect), std::pair("SVGMatrix", Id::DOMMatrix)}) {
    global->setDirect(vm_, vm_.key(old), constructors[static_cast<size_t>(now)], kHidden);
  }
}

void Context::trace(Tracer& t) {
  t.visit(realm_);
  t.visit(window_);
  t.visitAll(prototypes_);
  for (const auto& [name, o] : singles_) t.visit(o);
  t.visit(static_cast<NodeWrapper*>(document_.wrapper));
  t.visit(currentEvent);
  for (const auto& [id, timer] : timers_) {
    t.visit(timer.callback);
    t.visitAll(timer.args);
  }
  for (const auto& [id, f] : frames_) t.visit(f);
  t.visit(worker.port);
  t.visitAll(linkedCanvases_);
  t.visitAll(rejections_);
  t.visitAll(selectedControls_);
  watchers_->trace(t);
  if (serviceWorkers_) serviceWorkers_->trace(t);
  if (caches_) caches_->trace(t);
  for (MessagePort* p : *ports) {
    if (p->isAwaited()) t.visit(p);
  }
  for (BroadcastChannel* b : *world_.broadcasts) {
    if (&b->context == this && !b->listeners.empty()) t.visit(b);
  }
  customReactions_->trace(t);
  t.visitAll(reported_);
  traceAnimations(t);
  world_.trace(t);
  scripts_->trace(t);
}

// ---- Objects ----

url::Url Context::baseUrl() const {
  const url::Url& other = base_ ? *base_ : url_;
  for (dom::Node* n = &document_; n; n = n->next(&document_)) {
    const dom::Element* e = dom::asElement(n);
    if (e && e->isHtml("body")) break;
    const std::string* href = e && e->isHtml("base") ? e->attribute("href") : nullptr;
    if (!href) continue;
    const auto base = url::Url::parse(*href, &other);
    if (base && base->isHttp() && client_->allowsBase(*base)) return *base;
    break;
  }
  return other;
}

std::optional<url::Url> Context::resolve(std::string_view url) const {
  const url::Url base = baseUrl();
  return url::Url::parse(url, &base);
}

NodeWrapper* Context::wrap(dom::Node& node) {
  if (node.wrapper) return static_cast<NodeWrapper*>(node.wrapper);
  if (Context& owner = of(node); &owner != this) return owner.wrap(node);
  Id id = Id::Node;
  switch (node.type()) {
    case dom::NodeType::Document: id = static_cast<dom::Document&>(node).isHtml ? Id::HTMLDocument : static_cast<dom::Document&>(node).isXmlDocument ? Id::XMLDocument : Id::Document; break;
    case dom::NodeType::DocumentType: id = Id::DocumentType; break;
    case dom::NodeType::DocumentFragment: id = dom::asShadowRoot(&node) ? Id::ShadowRoot : Id::DocumentFragment; break;
    case dom::NodeType::Element: id = interfaceOf(static_cast<dom::Element&>(node)); break;
    case dom::NodeType::Text: id = static_cast<dom::Text&>(node).isCData ? Id::CDATASection : Id::Text; break;
    case dom::NodeType::Comment: id = Id::Comment; break;
    case dom::NodeType::ProcessingInstruction: id = Id::ProcessingInstruction; break;
  }
  // A document has to be there before its nodes, which keep it.
  if (&node != &node.document()) wrap(node.document());
  auto* w = make<NodeWrapper>(id, node);
  if (const dom::Element* e = dom::asElement(&node); e && &node.document() == &document_) {
    for (const dom::Attribute& a : e->attributes()) {
      const std::string& name = a.name.str();
      if (!name.starts_with("on")) continue;
      EventTarget& t = id == Id::HTMLBodyElement && isForwardedToWindow(name.substr(2)) ? static_cast<EventTarget&>(*window_) : *w;
      if (&t == w) t.setHandler(Atom(handlerEvent(name)), {}, a.value);
    }
  }
  return w;
}

Object* Context::domException(const char* name, const std::string& message) {
  auto* e = make<DOMException>(Id::DOMException, std::string(name), message);
  vm_.attachStack(e);
  return e;
}

Thrown Context::throwDom(const char* name, const std::string& message) { return vm_.throwValue(domException(name, message)); }

dom::Document& Context::createDocument() {
  documents_.push_back(std::make_unique<dom::Document>());
  dom::Document& d = *documents_.back();
  d.observer = this;
  d.url = "about:blank";
  return d;
}

void Context::sweep(std::span<dom::Node* const> kept, const std::function<void(dom::Node&)>& onFree) {
  std::vector<dom::Node*> all(kept.begin(), kept.end());
  scripts_->keep(all);
  if (editMemory_) editMemory_->keep(all);
  document_.sweep(all, [&](dom::Node& n) {
    forget(n);
    onFree(n);
  });
  // All wrappers of nodes keep that of their document.
  if (written_ && !written_->document->wrapper) written_.reset();
  std::erase_if(documents_, [this](const auto& d) {
    if (!d->wrapper) forgetAll(*d);
    return !d->wrapper;
  });
  for (const auto& d : documents_) {
    const bool isOpen = written_ && written_->document == d.get();
    d->sweep(isOpen ? written_->parser.nodes() : std::vector<dom::Node*>(), [this](dom::Node& n) { forget(n); });
  }
}

void Context::forget(dom::Node& n) {
  if (n.type() != dom::NodeType::Element && !dom::asShadowRoot(&n)) return;
  const auto from = [&](Context& c) {
    c.customReactions_->forget(n);
    if (auto* f = dom::asShadowRoot(&n)) c.adopting_.erase(f);
  };
  for (Context* c : world_.live_) from(*c);
  for (const auto& c : world_.gone_) {
    if (c) from(*c);
  }
}
void Context::forgetAll(const dom::Document& d) {
  const auto from = [&](Context& c) {
    c.customReactions_->forgetAll(d);
    std::erase_if(c.adopting_, [&](const dom::DocumentFragment* f) { return &f->document() == &d; });
  };
  for (Context* c : world_.live_) from(*c);
  for (const auto& c : world_.gone_) {
    if (c) from(*c);
  }
}

void Context::openDocument(dom::Document& d) {
  closeDocument(d);
  d.replaceChildren(nullptr);
  d.quirksMode = dom::QuirksMode::None;
  written_ = std::make_unique<Written>(d);
}
void Context::closeDocument(dom::Document& d) {
  if (!written_ || written_->document != &d) return;
  written_->parser.finish();
  written_.reset();
}
void Context::writeDocument(dom::Document& d, const std::string& html) {
  if (!written_ || written_->document != &d) openDocument(d);
  written_->parser.write(html);
}

// ---- Running ----

void Context::post(std::function<void()> task) { postAfter(std::chrono::milliseconds(0), std::move(task)); }

bool Context::isFullyActive() const {
  if (isWorker_) return true;
  if (frame_->isClosed() || frame_->knownContext() != this) return false;
  // Each frame must be in the document that the frame around it shows now: a document that has been replaced
  // may still hold its frames for a while, but they are not active any more.
  const Frame* child = frame_.get();
  for (const Frame* parent = child->parent(); parent; child = parent, parent = parent->parent()) {
    const Context* shown = parent->knownContext();
    if (parent->isClosed() || !shown) return false;
    if (child->element() && &child->element()->document() != &shown->document_) return false;
  }
  return true;
}

void Context::postAfter(std::chrono::milliseconds delay, std::function<void()> task) {
  const uint64_t id = ++lastTask_;
  tasks_[id] = std::move(task);
  client_->runAfter(delay, [this, id, alive = std::weak_ptr<int>(alive_)] {
    if (alive.expired()) return;
    const auto it = tasks_.find(id);
    const std::function<void()> run = std::move(it->second);
    tasks_.erase(it);
    const Entry entry(*this);
    run();
  });
}

uint32_t Context::fetch(FetchRequest request, FetchHandler handler) {
  const uint32_t id = ++lastFetch_;
  const auto f = std::make_shared<Fetch>();
  f->handler = std::move(handler);
  f->isKeptAlive = request.isKeptAlive;
  fetches_[id] = f;
  // The handler may cancel its own fetch, but has to last until it returns.
  const auto find = [this, id, alive = std::weak_ptr<int>(alive_)]() -> std::shared_ptr<Fetch> {
    if (alive.expired()) return nullptr;
    const auto it = fetches_.find(id);
    return it == fetches_.end() ? nullptr : it->second;
  };
  FetchHandler outer;
  outer.onStart = [this, find](const ResponseHead& head) {
    if (const auto known = find()) {
      const Entry entry(*this);
      known->handler.onStart(head);
    }
  };
  outer.onData = [this, find](std::span<const uint8_t> data) {
    if (const auto known = find()) {
      const Entry entry(*this);
      known->handler.onData(data);
    }
  };
  outer.onEnd = [this, find, id](const std::string& error) {
    if (const auto known = find()) {
      fetches_.erase(id);
      const Entry entry(*this);
      known->handler.onEnd(error);
    }
  };
  f->id = client_->fetch(std::move(request), std::move(outer));
  return id;
}

void Context::cancelFetch(uint32_t id) {
  const auto it = fetches_.find(id);
  if (it == fetches_.end()) return;
  const std::shared_ptr<Fetch> f = it->second;
  fetches_.erase(it);
  client_->cancelFetch(f->id);
}

uint32_t Context::openSocket(SocketRequest request, SocketHandler handler) {
  const auto known = std::make_shared<SocketHandler>(std::move(handler));
  sockets_.push_back(known);
  // It refers to objects of this engine, so others must not keep it.
  const auto with = [this, weak = std::weak_ptr(known)](const auto& use) {
    const auto h = weak.lock();
    if (!h) return;
    const Entry entry(*this);
    use(*h);
  };
  return client_->openSocket(std::move(request), {.onOpen = [with](const std::string& protocol) { with([&](SocketHandler& h) { h.onOpen(protocol); }); },
                                                  .onMessage = [with](bool isText, bool isLast, std::span<const uint8_t> piece) {
                                                    with([&](SocketHandler& h) { h.onMessage(isText, isLast, piece); });
                                                  },
                                                  .onSent = [with](uint64_t bytes) { with([&](SocketHandler& h) { h.onSent(bytes); }); },
                                                  .onClosed = [this, with](uint16_t code, const std::string& reason, bool isClean) {
                                                    with([&](SocketHandler& h) {
                                                      std::erase_if(sockets_, [&](const auto& s) { return s.get() == &h; });
                                                      h.onClosed(code, reason, isClean);
                                                    });
                                                  }});
}

uint32_t Context::startWorker(WorkerSetup setup, WorkerHandler handler) {
  const auto known = std::make_shared<WorkerHandler>(std::move(handler));
  // As with those of a socket.
  const auto with = [this, weak = std::weak_ptr(known)](const auto& use) {
    const auto h = weak.lock();
    if (!h) return;
    const Entry entry(*this);
    use(*h);
  };
  const auto forget = [this, weak = std::weak_ptr(known)] {
    std::erase_if(workers_, [&](const auto& w) { return w.second == weak.lock(); });
  };
  const uint32_t id = client_->startWorker(std::move(setup), {.onFailed = [with, forget] { with([&](WorkerHandler& h) { forget(); h.onFailed(); }); },
                                                              .onError = [with](const ScriptError& e) { with([&](WorkerHandler& h) { h.onError(e); }); },
                                                              .onEnd = [with, forget] { with([&](WorkerHandler& h) { forget(); h.onEnd(); }); }});
  if (id != 0) workers_.emplace_back(id, known);
  return id;
}

std::function<void()> Context::keepShared(std::function<void()> f) {
  auto kept = std::make_shared<std::function<void()>>(std::move(f));
  sharedFailures_.push_back(kept);
  return [weak = std::weak_ptr(kept)] {
    if (const auto k = weak.lock()) (*k)();
  };
}

void Context::stopWorker(uint32_t id) {
  if (std::erase_if(workers_, [&](const auto& w) { return w.first == id; })) client_->stopWorker(id);
}

Value Context::callback(Value function, Value thisValue, std::span<const Value> args) {
  Value result;
  {
    const Entry entry(*this);
    result = js::call(vm_, function, thisValue, args.data(), args.size());
    if (vm_.hasException()) {
      reportException();
      result = Value::empty();
    }
  }
  // What waits for promises comes before the next listener, unless a script has led to this.
  // Timers that are set there are not nested in this one.
  const int nesting = std::exchange(timerNesting_, 0);
  world_.checkpointBetweenScripts();
  timerNesting_ = nesting;
  return result;
}

void Context::reportException() {
  if (!vm_.hasException()) return;
  if (vm_.isTerminating()) {
    vm_.takeException();
    vm_.resetTermination();
    return client_->console("error", "a script was ended, as it used too much memory");
  }
  report(vm_.takeException());
}

void Context::reportMuted() {
  vm_.clearThrowSite();
  const ScriptError e{.message = "Script error."};
  if (vm_.hasException() || tell(e, Value::null())) return;
  client_->scriptFailed(e);
  client_->console("error", "Uncaught Script error.");
}

void Context::report(Value error, bool isRejection) {
  VM& vm = vm_;
  // Where the error was thrown decides: a muted script's error is hidden, also when a function of it is called later.
  if (!isRejection && vm.throwSite() && vm.throwSite()->isMuted) return reportMuted();
  const std::string message = inspect(*this, error);
  if (!isRejection) {
    // tell() leaves out what the listeners themselves throw.
    const ScriptError e = describe(error);
    vm.clearThrowSite();
    if (vm.hasException() || tell(e, error)) return;
    client_->scriptFailed(e);
  }
  client_->console("error", (isRejection ? "Uncaught (in promise) " : "Uncaught ") + message);
}

bool Context::tell(const ScriptError& e, Value error) {
  if (std::exchange(isReporting, true)) return false;
  VM& vm = vm_;
  const bool wantsMore = dispatch(*event(Id::ErrorEvent, "error", false, true,
                                         {{"message", vm.string(e.message)}, {"filename", vm.string(e.file)}, {"lineno", e.line}, {"colno", e.column}, {"error", error}}),
                                  *window_);
  isReporting = false;
  return !wantsMore;
}

namespace {
// Where the first line of a stack is, as in "at name (https://…:12:34)".
std::tuple<std::string, int, int> placeIn(const std::string& trace) {
  std::string line = trace.substr(0, trace.find('\n'));
  if (line.ends_with(')')) line = line.substr(line.rfind('(') + 1, line.size() - line.rfind('(') - 2);
  if (const size_t at = line.find("at "); at != std::string::npos && line.starts_with(' ')) line.erase(0, at + 3);
  const size_t second = line.rfind(':');
  const size_t first = second == std::string::npos || second == 0 ? std::string::npos : line.rfind(':', second - 1);
  if (first == std::string::npos) return {};
  const auto number = [](const std::string& s) { return static_cast<int>(std::strtol(s.c_str(), nullptr, 10)); };
  return {line.substr(0, first), number(line.substr(first + 1)), number(line.substr(second + 1))};
}
}  // namespace

std::tuple<std::string, int, int> Context::position() const { return placeIn(vm_.stackTrace()); }

ScriptError Context::describe(Value error) {
  ScriptError e{.message = "Uncaught " + text(*this, error), .file = url_.href()};
  // Not with a getter, which would run now.
  PropertyDescriptor stack;
  Object* const o = error.isObject() ? error.asObject() : nullptr;
  // What is not an Error has no stack: its place is where the VM saw it thrown, if it knows that.
  const auto fromThrow = [&] {
    if (const auto* site = vm_.throwSite()) {
      e.file = site->file;
      e.line = static_cast<int>(site->line);
      e.column = static_cast<int>(site->column);
      vm_.clearThrowSite();
    }
    return e;
  };
  if (!o || (o->objectClass() != ObjectClass::Error && !native(*this, error, Id::DOMException)) || !o->getOwnProperty(vm_, vm_.names.stack, stack) || !stack.value.isString()) return fromThrow();
  auto [file, line, column] = placeIn(stack.value.asString()->toUtf8());
  if (file.empty()) return fromThrow();
  e.file = std::move(file);
  e.line = line;
  e.column = column;
  return e;
}

String* Context::codeOf(Value v) {
  const auto* t = objectOf<TrustedText>(*this, v, Id::TrustedScript);
  return t ? vm_.string(t->text) : nullptr;
}

bool Context::allowsCode(const Host::TextCode& code) {
  VM& vm = vm_;
  if (!runsScripts_) return vm.throwError(ErrorType::EvalError, "scripts are not allowed in this frame"), false;
  // Handlers in attributes have a rule of their own.
  if (isCompilingHandler_) return true;
  const std::string text = Chars(std::u16string_view(code.text)).toUtf8();
  if (!code.isTrusted) {
    const std::string checked = checkUntrusted(*this, text, TrustedKind::Script, code.isFunction ? "Function" : "eval");
    if (vm.isTerminating()) return false;
    const bool isRefused = vm.hasException();
    if (isRefused) vm.takeException();
    // What was checked is not what would run, if the policy has changed it.
    if (isRefused || checked != text) return vm.throwError(ErrorType::EvalError, "this text is not trusted to be code"), false;
  }
  if (isRetired_ ? evalWhenRetired_ : client_->allowsEval(text)) return true;
  return vm.throwError(ErrorType::EvalError, "code from text is not allowed here"), false;
}

void Context::reportRejections() {
  if ((rejections_.empty() && reported_.empty()) || isReportingScheduled_) return;
  isReportingScheduled_ = true;
  post([this] {
    isReportingScheduled_ = false;
    ValueList list(vm_);
    for (PromiseObject* p : std::exchange(rejections_, {})) list.push(p);
    for (const Value v : list) {
      auto* p = static_cast<PromiseObject*>(v.asObject());
      if (p->isHandled) continue;
      Event* e = event(Id::PromiseRejectionEvent, "unhandledrejection", false, true, {{"promise", p}, {"reason", p->result}});
      if (dispatch(*e, *window_)) report(p->result, true);
    }
  });
}

void Context::work() {
  needsWork_ = false;
  scripts_->runInserted();
  customReactions_->run();
}

// ---- Timers ----

double Context::now() const {
  // Coarse, to make measuring what others do harder.
  const auto us = std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now() - start_).count();
  return static_cast<double>(us / 100) / 10;
}

int32_t Context::setTimer(Timer timer) {
  timer.nesting = timerNesting_ + 1;
  if (timer.nesting > 5) timer.delay = std::max(timer.delay, std::chrono::milliseconds(4));
  const int32_t id = ++lastTimer_;
  const auto delay = timer.delay;
  timers_[id] = std::move(timer);
  postAfter(delay, [this, id] { timerFired(id); });
  return id;
}

void Context::timerFired(int32_t id) {
  const auto it = timers_.find(id);
  if (it == timers_.end()) return;
  const int before = std::exchange(timerNesting_, it->second.nesting);
  const Value function = it->second.callback;
  ValueList args(vm_);
  args.vector() = it->second.args;
  const bool isRepeated = it->second.isRepeated;
  if (!isRepeated) timers_.erase(it);
  if (isCallable(function)) {
    callback(function, realm_->global, std::span<const Value>(args.data(), args.size()));
  } else {
    vm_.runScript(function.asString()->toU16(), url_.href());
    reportException();
  }
  timerNesting_ = before;
  if (!isRepeated) return;
  const auto again = timers_.find(id);
  if (again == timers_.end()) return;
  Timer& t = again->second;
  if (++t.nesting > 5) t.delay = std::max(t.delay, std::chrono::milliseconds(4));
  postAfter(t.delay, [this, id] { timerFired(id); });
}

uint32_t Context::requestFrame(Value f) {
  frames_[++lastFrame_] = f;
  if (!isFrameTimerRunning_) {
    isFrameTimerRunning_ = true;
    const auto due = lastFrameTime_ + kFrameTime - std::chrono::steady_clock::now();
    postAfter(std::max(std::chrono::milliseconds(0), std::chrono::duration_cast<std::chrono::milliseconds>(due)), [this] {
      isFrameTimerRunning_ = false;
      if (!frames_.empty()) client_->scheduleFrame();
    });
  }
  return lastFrame_;
}

void Context::cancelFrame(uint32_t id) { frames_.erase(id); }
bool Context::wantsFrame() const { return !frames_.empty() && !isFrameTimerRunning_; }

void Context::runFrameCallbacks(double at) {
  if (!wantsFrame()) return;
  const Entry entry(*this);
  lastFrameTime_ = std::chrono::steady_clock::now();
  const uint32_t last = lastFrame_;
  const Value time = Value::number(at);
  while (!frames_.empty() && frames_.begin()->first <= last) {
    const Value f = frames_.begin()->second;
    frames_.erase(frames_.begin());
    callback(f, realm_->global, {time});
  }
}

// ---- Helpers ----

Value Context::parseJson(const std::string& text) { return js::call(vm_, findSingle("JSON.parse"), {}, {vm_.string(text)}); }

std::string Context::toJson(Value v) {
  VM& vm = vm_;
  TRY(const Value s, js::call(vm, findSingle("JSON.stringify"), {}, {v}));
  if (!s.isString()) return vm.throwTypeError("the value cannot be written as JSON");
  return s.asString()->toUtf8();
}

std::optional<double> Context::timeOf(Value v) {
  if (!v.isObject() || v.asObject()->objectClass() != ObjectClass::Date) return std::nullopt;
  return js::call(vm_, findSingle("getTime"), v, {}).asNumber();
}

Value Context::dateFrom(double time) { return construct(vm_, findSingle("Date"), {Value::number(time)}); }

void Context::runUrl(const std::string& url, Frame& target) {
  const auto u = url::Url::parse(url);
  if (!u || u->scheme() != "javascript" || !runsScripts_) return;
  const Entry entry(*this);
  std::string source = u->href().substr(11);
  source = checkUntrusted(*this, source, TrustedKind::Script, "Location href");
  if (vm_.isTerminating()) return;
  if (vm_.hasException()) return static_cast<void>(vm_.takeException());
  std::string out;
  const auto digit = [](char ch) { return isAsciiDigit(ch) ? ch - '0' : asciiLower(ch) >= 'a' && asciiLower(ch) <= 'f' ? asciiLower(ch) - 'a' + 10 : -1; };
  for (size_t i = 0; i < source.size(); ++i) {
    if (source[i] == '%' && i + 2 < source.size() && digit(source[i + 1]) >= 0 && digit(source[i + 2]) >= 0) {
      out += static_cast<char>(digit(source[i + 1]) * 16 + digit(source[i + 2]));
      i += 2;
    } else {
      out += source[i];
    }
  }
  if (!client_->allowsInline(csp::Inline::Navigation, "javascript:" + source, {}, nullptr)) return;
  Context* const t = target.context();
  if (!t || !isSameOrigin(*t) || !t->runsScripts_ || t->isMakingElement_) return;
  Value result;
  {
    const Entry inner(*t);
    result = vm_.runScriptUtf8(out, t->url_.href());
    t->reportException();
  }
  // Text takes the place of the document.
  if (!result.isString() || target.isClosed() || target.knownContext() != t) return;
  t->client_->openDocument();
  t->client_->writeDocument(result.asString()->toUtf8());
  t->client_->closeDocument();
}

// ---- Changes of the tree ----

void Context::selectionChanged() {
  client_->selectionChanged();
  if (!runsScripts_ || std::exchange(isSelectionEventDue_, true)) return;
  post([this] {
    isSelectionEventDue_ = false;
    fire(document_, "selectionchange");
  });
}

void Context::controlSelected(dom::Element& control) {
  if (!runsScripts_) return;
  NodeWrapper* const w = wrap(control);
  if (std::find(selectedControls_.begin(), selectedControls_.end(), w) != selectedControls_.end()) return;
  selectedControls_.push_back(w);
  post([this] {
    if (selectedControls_.empty()) return;
    NodeWrapper* const next = selectedControls_.front();
    selectedControls_.erase(selectedControls_.begin());
    Event* const e = event(Id::Event, "selectionchange", true, false);
    e->composed = true;
    dispatch(*e, *next);
  });
}

void Context::childrenChanged(const Children& change) {
  for (Walker* const w : *world_.iterators) {
    for (dom::Node* n : change.removed) w->removed(*n, change.parent, change.previous, change.next);
  }
  observers().childrenChanged(*this, change);
  customReactions_->childrenChanged(change);
  if (&change.parent.document() != &document_) return;
  if (editMemory_ && editMemory_->recording) editMemory_->recording->add(change);
  if (change.parent.isConnected()) {
    const bool hidesNonces = client_->hidesNonces();
    for (dom::Node* a : change.added) {
      for (dom::Node* n = a; n; n = n->nextWithShadows(a)) {
        dom::Element* e = dom::asElement(n);
        if (e && e->isScript() && !e->isParserInserted && !e->isAlreadyStarted) {
          scripts_->inserted(*e);
          needsWork_ = true;
        }
        if (e && e->isHtml("meta")) client_->metaChanged(*e, true);
        if (e && e->isHtml("iframe")) client_->frameChanged(*e, "");
        if (e && hidesNonces) e->hideNonce();
      }
    }
    dom::Element* parent = dom::asElement(&change.parent);
    if (parent && parent->isScript() && !change.added.empty() && !parent->isParserInserted && !parent->isAlreadyStarted) {
      scripts_->inserted(*parent);
      needsWork_ = true;
    }
  }
  // Frames in what has gone are found from here, as there are few.
  if (!change.removed.empty()) {
    if (css::Animator* animator = client_->animator()) {
      for (const dom::Node* n : change.removed) animator->removed(*n);
    }
    for (size_t i = frame_->children().size(); i-- > 0;) {
      if (i >= frame_->children().size()) continue;
      dom::Element* e = frame_->children()[i]->element();
      if (e && !e->isConnected()) client_->frameChanged(*e, "");
    }
  }
  client_->documentChanged();
}

void Context::attributeChanged(dom::Element& element, const dom::Attribute& attribute, const std::string* oldValue) {
  observers().attributeChanged(*this, element, attribute, oldValue);
  customReactions_->attributeChanged(element, attribute, oldValue);
  if (&element.document() != &document_) return;
  if (editMemory_ && editMemory_->recording) editMemory_->recording->add(element, attribute, oldValue);
  const std::string& name = attribute.name.str();
  if (name.starts_with("on")) {
    // In the contents of a template it is looked at once it is to run.
    const std::string type = handlerEvent(name);
    const std::string* value = element.attribute(name);
    if (value && handlerNames_.contains(name) && !element.isInTemplate() && !client_->allowsInline(csp::Inline::ScriptAttribute, *value, {}, &element)) value = nullptr;
    EventTarget* t = static_cast<NodeWrapper*>(element.wrapper);
    if (element.isHtml("body") && isForwardedToWindow(type)) t = window_;
    if (t) t->setHandler(Atom(type), value ? Value() : Value::null(), value ? *value : "");
  } else if (element.isScript() && Scripts::urlOf(element) == &attribute.value && element.isConnected() && !element.isParserInserted && !element.isAlreadyStarted) {
    scripts_->inserted(element);
    needsWork_ = true;
  } else if ((name == "src" || name == "srcset") && element.isHtml("img") && !element.isInTemplate()) {
    client_->imageChanged(element);
  } else if ((name == "width" || name == "height") && element.isHtml("canvas")) {
    canvasResized(element);
  } else if (element.isHtml("iframe") && element.isConnected()) {
    client_->frameChanged(element, name);
    if (name == "style") client_->allowsStyle(element);
  } else if (name == "style") {
    client_->allowsStyle(element);  // now, so that it is reported
  } else if (element.isHtml("meta") && element.isConnected()) {
    client_->metaChanged(element, false);
  }
  client_->documentChanged();
}

void Context::characterDataChanged(dom::Node& node, const std::string& oldValue) {
  observers().characterDataChanged(*this, node, oldValue);
  if (&node.document() != &document_) return;
  if (editMemory_ && editMemory_->recording) editMemory_->recording->add(node, oldValue);
  client_->documentChanged();
}

void Context::slotChanged(dom::Element& slot) {
  if (runsScripts_) observers().slotChanged(*this, slot);
}
void Context::adopted(dom::Element& e, dom::Document& from) { customReactions_->adopted(e, from); }

dom::Element* Context::createCustomElement(const Atom& name) {
  if (isRetired_ || isMakingElement_ || !customReactions_->definitionFor(name)) return nullptr;
  isMakingElement_ = true;
  // What earlier scripts have planned comes first, unless one is running.
  world_.checkpointBetweenScripts();
  dom::Element* const e = customReactions_->definitionFor(name) ? createElement(*this, document_, dom::kHtmlUri, Atom(), name, std::nullopt) : nullptr;
  isMakingElement_ = false;
  return e;
}
void Context::customElementInserted(dom::Element&) {
  if (isRetired_ || isMakingElement_ || customReactions_->isEmpty()) return;
  isMakingElement_ = true;
  {
    const Entry entry(*this);
    work();
  }
  isMakingElement_ = false;
}

bool Context::mayHaveShadow(const dom::Element& e) {
  const CustomDefinition* const d = definitionOf(e);
  return !d || !d->disablesShadow;
}

// ---- News for the page ----

void Context::storageChanged(const std::optional<std::u16string>& key, const std::optional<std::u16string>& oldValue,
                             const std::optional<std::u16string>& newValue, const std::string& url) {
  if (!isFullyActive()) return;
  const Entry entry(*this);
  const auto value = [&](const std::optional<std::u16string>& s) { return s ? Value(vm_.string(Chars(std::u16string_view(*s)))) : Value::null(); };
  Value area = Value::null();
  if (StorageArea* a = client_->storage(false)) {
    area = single("localStorage", [&] { return make<Storage>(Id::Storage, *a); });
  }
  dispatch(*event(Id::StorageEvent, "storage", false, false,
                  {{"key", value(key)}, {"oldValue", value(oldValue)}, {"newValue", value(newValue)}, {"url", vm_.string(url)}, {"storageArea", area}}),
           *window_);
}

void Context::popState(const std::string& state, const url::Url& oldUrl) {
  const Entry entry(*this);
  const url::Url before = oldUrl;
  setState(state);
  const Value v = History_state(*this, *Window_history(*this, *window_));
  reportException();
  dispatch(*event(Id::PopStateEvent, "popstate", false, false, {{"state", v}}), *window_);
  if (before.fragment() != url_.fragment()) {
    dispatch(*event(Id::HashChangeEvent, "hashchange", false, false, {{"oldURL", vm_.string(before.href())}, {"newURL", vm_.string(url_.href())}}), *window_);
  }
}

void Context::viewportChanged() {
  const Entry entry(*this);
  fire(*window_, "resize");
  if (Object* o = findSingle("mediaQueries")) {
    auto* list = static_cast<Array*>(o);
    for (uint32_t i = 0; i < list->length(); ++i) {
      auto* q = static_cast<MediaQueryList*>(list->elements()[i].asObject());
      const bool now_ = client_->matchesMedia(q->query);
      if (now_ == std::exchange(q->matches, now_)) continue;
      Event* e = event(Id::MediaQueryListEvent, "change", false, false, {{"matches", now_}, {"media", vm_.string(q->query)}});
      dispatch(*e, *q);
    }
  }
}

}  // namespace twb::bindings
