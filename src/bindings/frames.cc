#include "bindings/frames.h"

#include <algorithm>

#include "base/log.h"
#include "bindings/glue.h"
#include "bindings/messages.h"
#include "bindings/mutation.h"
#include "bindings/scripts.h"
#include "csp/sandbox.h"
#include "js/interpreter.h"

namespace twb::bindings {

using namespace js;

// ---- The tree of frames ----

void Frame::close() {
  if (std::exchange(isClosed_, true)) return;
  while (!children_.empty()) children_.back()->close();
  if (parent_) std::erase(parent_->children_, this);
  parent_ = nullptr;
  element_ = nullptr;
  owner = nullptr;
}

Frame& Frame::top() {
  Frame* f = this;
  while (f->parent_) f = f->parent_;
  return *f;
}

Frame* Frame::child(std::string_view wanted) const {
  const auto it = std::find_if(children_.begin(), children_.end(), [&](const Frame* f) { return f->name == wanted; });
  return it == children_.end() || wanted.empty() ? nullptr : *it;
}

std::vector<Frame*> Frame::visibleChildren() const {
  std::vector<Frame*> out;
  for (Frame* f : children_) {
    if (!f->element_ || !f->element_->shadowTree()) out.push_back(f);
  }
  return out;
}
Frame* Frame::visibleChild(std::string_view wanted) const {
  for (Frame* f : visibleChildren()) {
    if (f->name == wanted && !wanted.empty()) return f;
  }
  return nullptr;
}

bool Frame::isWithin(const Frame& ancestor) const {
  for (const Frame* f = this; f; f = f->parent_) {
    if (f == &ancestor) return true;
  }
  return false;
}

Context* Frame::context() {
  if (!context_ && owner) owner->needDocument();
  return context_;
}

// ---- Blobs ----

void BlobUrls::add(const std::string& url, Entry entry, const void* owner) {
  const std::lock_guard lock(mutex_);
  entries_[url] = {std::move(entry), owner};
}
std::optional<BlobUrls::Entry> BlobUrls::find(const std::string& url) const {
  const std::lock_guard lock(mutex_);
  const auto it = entries_.find(url);
  return it == entries_.end() ? std::nullopt : std::optional(it->second.first);
}
void BlobUrls::remove(const std::string& url) {
  const std::lock_guard lock(mutex_);
  entries_.erase(url);
}
void BlobUrls::removeOf(const void* owner) {
  const std::lock_guard lock(mutex_);
  std::erase_if(entries_, [&](const auto& e) { return e.second.second == owner; });
}

// ---- World ----

World::World() : vm_(this), observers_(std::make_unique<Observers>()) { vm_.heap().setLimit(Heap::defaultLimit()); }

World::~World() {
  TWB_CHECK(live_.empty());
  for (const auto& c : gone_) c->release();
}

WindowProxy* World::proxy(Frame& frame) {
  const auto it = proxies_.find(&frame);
  if (it != proxies_.end()) return it->second;
  auto* p = vm_.heap().make<WindowProxy>(vm_.rootShape(nullptr), *this, frame.shared_from_this());
  // Whoever still has one of a frame that is gone keeps it, but nobody else.
  if (!frame.isClosed()) proxies_[&frame] = p;
  return p;
}

void World::trace(Tracer& t) {
  std::erase_if(proxies_, [](const auto& p) { return p.first->isClosed(); });
  for (const auto& [frame, p] : proxies_) t.visit(p);
  observers_->trace(t);
}

void World::traceTree(Tracer& t, dom::Node& start) {
  if (tracedBy_ != vm_.heap().collections()) {
    tracedBy_ = vm_.heap().collections();
    tracedRoots_.clear();
  }
  if (!tracedRoots_.insert(&start).second) return;
  std::vector<dom::Node*> roots{&start};
  const auto add = [&](dom::Node& root) {
    if (tracedRoots_.insert(&root).second) roots.push_back(&root);
  };
  while (!roots.empty()) {
    dom::Node* const root = roots.back();
    roots.pop_back();
    if (root->type() == dom::NodeType::DocumentFragment) {
      if (dom::Element* host = static_cast<dom::DocumentFragment*>(root)->host()) add(host->root());
    }
    for (dom::Node* n = root; n; n = n->next(root)) {
      t.visit(static_cast<NodeWrapper*>(n->wrapper));
      const dom::Element* e = dom::asElement(n);
      if (e && e->templateContents()) add(*e->templateContents());
      if (e && e->shadowRoot()) add(*e->shadowRoot());
    }
  }
}

void World::afterOperation() {
  if (vm_.hasException()) return;
  for (size_t i = 0; i < live_.size(); ++i) live_[i]->afterOperation();
}

// By index, as scripts may add frames, and with them contexts.
void World::checkpointBetweenScripts() {
  if (!vm_.topFrame() && !isInCheckpoint_) checkpoint();
}

void World::checkpoint() {
  ++depth_;
  const bool wasInCheckpoint = std::exchange(isInCheckpoint_, true);
  do {
    vm_.runJobs();
    if (vm_.hasException()) Context::of(vm_).reportException();
    for (size_t i = 0; i < live_.size(); ++i) {
      if (!live_[i]->needsWork_) continue;
      const RealmScope scope(vm_, live_[i]->realm_);
      live_[i]->work();
    }
  } while (vm_.hasJobs());
  isInCheckpoint_ = wasInCheckpoint;
  --depth_;
  for (size_t i = 0; i < live_.size(); ++i) live_[i]->reportRejections();
  if (depth_ == 0) purge();
}

void World::Gone::free(size_t i) {
  const std::unique_ptr<Context> c = std::move((*this)[i]);
  erase(begin() + static_cast<ptrdiff_t>(i));
}
World::Gone::~Gone() {
  while (!empty()) free(size() - 1);
}

void World::purge() {
  for (auto& c : gone_) {
    if (c->isCollected_) c->release();
  }
  for (size_t i = gone_.size(); i-- > 0;) {
    if (gone_[i]->isCollected_) gone_.free(i);
  }
}

void World::onRejection(PromiseObject* p, bool isHandled) {
  if (!isHandled) return Context::of(vm_).rejections_.push_back(p);
  for (Context* c : live_) std::erase(c->rejections_, p);
}
void World::loadModule(VM& vm, Module* referrer, const std::string& from, String* specifier, const std::string& type, uint32_t token) {
  Context::of(vm).scripts().importModule(referrer, from, specifier->toUtf8(), type, token);
}
String* World::codeOf(VM& vm, Value v) { return Context::of(vm).codeOf(v); }
bool World::allowsCode(VM& vm, const TextCode& code) { return Context::of(vm).allowsCode(code); }
void World::fillImportMeta(VM& vm, Module* m, Object* meta) {
  meta->setDirect(vm, vm.key("url"), vm.string(m->name));
  NativeFunction* const resolve = makeNative(vm, [](VM& v, Args& args) -> Value {
    const std::string name = toText(v, args[0]);
    if (v.hasException()) return {};
    std::string problem;
    const auto* const from = static_cast<Module*>(static_cast<NativeFunction*>(args.callee)->data[0].asCell());
    const auto url = Context::of(v).scripts().resolveModule(from->name, name, problem);
    return url ? Value(v.string(*url)) : v.throwTypeError(problem);
  }, vm.key("resolve"), 1);
  resolve->data[0] = Value::cell(m);
  meta->setDirect(vm, vm.key("resolve"), resolve);
}

// ---- Between windows ----

Context* contextOf(const Object& window) {
  TWB_CHECK(window.isWindow());
  if (window.objectClass() == WindowProxy::kClass) return static_cast<const WindowProxy&>(window).context();
  return static_cast<Context*>(static_cast<const GlobalObject&>(window).realm->host);
}

Context& callerOf(VM& vm) {
  const js::Frame* f = vm.topFrame();
  if (!f) return Context::of(vm);
  // A script that is no function has not changed the realm.
  const Realm* r = f->function ? f->function->realm : f->previousRealm;
  return r && r->host ? *static_cast<Context*>(r->host) : Context::of(vm);
}

bool mayNavigate(Context& c, Frame& target) {
  Frame& own = c.frame();
  if (target.isWithin(own)) return true;
  if (!target.parent()) return !(c.sandbox() & csp::kNoTopNavigation);
  return !(c.sandbox() & csp::kSandboxed);
}

bool readPostOptions(Context& c, Value options, Value list, bool hasList, Value& target, ValueList& transfer) {
  if (hasList || !(options.isObject() || options.isNullish())) {
    target = options;
    if (hasList && options.isUndefined()) target = c.vm().string(std::string_view("undefined"));
    if (list.isUndefined()) return true;
    if (!list.isObject()) return c.vm().throwTypeError("the third argument is no list"), false;
    return readTransfer(c, list, transfer);
  }
  target = member(c.vm(), options, "targetOrigin");
  if (c.vm().hasException()) return false;
  const Value wanted = member(c.vm(), options, "transfer");
  return !c.vm().hasException() && (wanted.isUndefined() || readTransfer(c, wanted, transfer));
}

void postMessage(Context& from, Frame& to, Value message, Value target, const ValueList& transfer) {
  VM& vm = from.vm();
  std::string wanted = "/";
  if (!target.isUndefined()) wanted = toText(vm, target);
  if (vm.hasException()) return;
  if (wanted != "*" && wanted != "/") {
    const auto u = url::Url::parse(wanted);
    if (!u) return domError(from, "SyntaxError", "'" + wanted + "' is no valid origin");
    wanted = u->origin();
  }
  Message copy;
  if (!pack(from, message, transfer, copy)) return;
  Context* const receiver = to.context();
  if (!receiver) return;
  if (wanted == "/" ? !from.isSameOrigin(*receiver) : wanted != "*" && (wanted == "null" || wanted != receiver->origin())) {
    return from.client().console("warning", "A message was for a window of " + (wanted == "/" ? from.origin() : wanted) + ", but this one is of " +
                                                receiver->origin());
  }
  receiver->post([receiver, copy = std::make_shared<Message>(std::move(copy)), origin = from.origin(), source = from.frame().shared_from_this()] {
    // A document that has been replaced, or whose frame around it has, gets nothing.
    if (!receiver->isFullyActive()) return;
    deliverMessage(*receiver, receiver->window(), std::move(*copy), origin, receiver->windowOf(*source));
  });
}

// ---- WindowProxy ----

WindowProxy::WindowProxy(Shape* shape, World& world, std::shared_ptr<Frame> f) : Object(shape, kClass), world_(world), frame_(std::move(f)) {
  flags_ |= kWindow | kExoticIndex;
}

Context* WindowProxy::context() const {
  Context* c = frame_->context();
  return c && &c->world() == &world_ ? c : nullptr;
}

void WindowProxy::trace(Tracer& t) {
  Object::trace(t);
  for (const auto& [name, f] : functions_) t.visit(f);
  if (Context* c = frame_->knownContext(); c && &c->world() == &world_) t.visit(c->realm());
}

Thrown WindowProxy::refuse(VM& vm) { return Context::of(vm).throwDom("SecurityError", "this window is of another origin"); }

namespace {

WindowProxy& proxyOf(const Args& args) { return *static_cast<WindowProxy*>(captured(args, 0).asObject()); }

void navigateOther(VM& vm, WindowProxy& w, Value url, bool replace) {
  Context& from = callerOf(vm);
  const std::string text = toText(vm, url);
  if (vm.hasException()) return;
  const auto u = from.resolve(text);
  if (!u) return domError(from, "SyntaxError", "'" + text + "' is no valid URL");
  if (!mayNavigate(from, w.frame())) return domError(from, "SecurityError", "this page may not send the window elsewhere");
  // Its code would run in a page of another origin.
  if (u->scheme() == "javascript") return from.client().console("error", "a javascript: URL is only for windows of the same origin");
  if (w.frame().owner) w.frame().owner->navigateFrame(u->href(), replace, from);
}

Value sendMessage(VM& vm, Args& args) {
  if (args.count < 1) return tooFew(vm, "postMessage", 1);
  Context& from = callerOf(vm);
  ValueList transfer(vm);
  Value target;
  if (readPostOptions(from, args[1], args[2], args.count > 2, target, transfer)) postMessage(from, proxyOf(args).frame(), args[0], target, transfer);
  return {};
}

}  // namespace

Object* WindowProxy::function(VM& vm, const char* name) {
  const auto it = functions_.find(name);
  if (it != functions_.end()) return it->second;
  const std::string_view n = name;
  Object* made = nullptr;
  if (n == "postMessage") {
    made = makeClosure(vm, sendMessage, 1, {Value(this)});
  } else if (n == "location") {
    made = vm.object();
    made->setPrototype(vm, nullptr);
    Object* const set = makeClosure(vm, [](VM& v, Args& args) -> Value {
      navigateOther(v, proxyOf(args), args[0], false);
      return {};
    }, 1, {Value(this)});
    Object* const get = makeClosure(vm, [](VM& v, Args&) -> Value {
      return Context::of(v).throwDom("SecurityError", "the address of this window is of another origin");
    }, 0, {});
    made->setDirect(vm, vm.key("href"), Value::cell(vm.heap().make<Accessor>(Value(get), Value(set))), kEnumerable | kAccessor);
    made->setDirect(vm, vm.key("replace"), makeClosure(vm, [](VM& v, Args& args) -> Value {
      navigateOther(v, proxyOf(args), args[0], true);
      return {};
    }, 1, {Value(this)}), kHidden);
  } else if (n == "focus") {
    made = makeClosure(vm, [](VM&, Args& args) -> Value {
      if (Frame::Owner* o = proxyOf(args).frame().owner) o->focusFrame();
      return {};
    }, 0, {Value(this)});
  } else {
    made = makeClosure(vm, [](VM&, Args&) -> Value { return {}; }, 0, {Value(this)});
  }
  if (made->isCallable()) setFunctionName(vm, made, vm.key(name));
  return functions_[name] = made;
}

Value WindowProxy::visible(VM& vm, PropertyKey key, bool& isAccessible) {
  isAccessible = true;
  if (key.isIndex()) {
    const auto children = frame_->visibleChildren();
    if (key.index() < children.size()) return world_.proxy(*children[key.index()]);
  } else if (key.isSymbol()) {
    if (key.symbol() == vm.symbols.toStringTag || key.symbol() == vm.symbols.hasInstance || key.symbol() == vm.symbols.isConcatSpreadable) return {};
  } else {
    const std::string name = key.string()->toUtf8();
    if (name == "window" || name == "self" || name == "frames") return this;
    if ((name == "top" || name == "parent") && frame_->isClosed()) return Value::null();
    if (name == "top") return world_.proxy(frame_->top());
    if (name == "parent") return world_.proxy(frame_->parent() ? *frame_->parent() : *frame_);
    if (name == "closed") return frame_->isClosed();
    if (name == "length") return Value::number(static_cast<double>(frame_->visibleChildren().size()));
    if (name == "opener") return Value::null();
    for (const char* f : {"postMessage", "location", "focus", "blur", "close"}) {
      if (name == f) return function(vm, f);
    }
    if (Frame* child = frame_->visibleChild(name)) return world_.proxy(*child);
    if (name == "then") return {};
  }
  isAccessible = false;
  return {};
}

bool WindowProxy::getOwnProperty(VM& vm, PropertyKey key, PropertyDescriptor& out) {
  if (const Context* c = context()) return c->realm()->global->getOwnProperty(vm, key, out);
  bool isAccessible = false;
  const Value v = visible(vm, key, isAccessible);
  if (!isAccessible) return refuse(vm);
  out = PropertyDescriptor::data(v, kConfigurable);
  return true;
}
bool WindowProxy::defineOwnProperty(VM& vm, PropertyKey key, const PropertyDescriptor& d) {
  if (const Context* c = context()) return c->realm()->global->defineOwnProperty(vm, key, d);
  return refuse(vm);
}
bool WindowProxy::hasProperty(VM& vm, PropertyKey key) {
  if (const Context* c = context()) return c->realm()->global->hasProperty(vm, key);
  bool isAccessible = false;
  visible(vm, key, isAccessible);
  if (!isAccessible) return refuse(vm);
  return true;
}
Value WindowProxy::get(VM& vm, PropertyKey key, Value receiver) {
  if (const Context* c = context()) {
    Object* g = c->realm()->global;
    return g->get(vm, key, receiver == Value(this) ? Value(g) : receiver);
  }
  bool isAccessible = false;
  const Value v = visible(vm, key, isAccessible);
  if (!isAccessible) return refuse(vm);
  return v;
}
bool WindowProxy::set(VM& vm, PropertyKey key, Value value, Value receiver) {
  if (const Context* c = context()) {
    Object* g = c->realm()->global;
    return g->set(vm, key, value, receiver == Value(this) ? Value(g) : receiver);
  }
  if (key != vm.key("location")) return refuse(vm);
  navigateOther(vm, *this, value, false);
  return !vm.hasException();
}
bool WindowProxy::deleteProperty(VM& vm, PropertyKey key) {
  if (const Context* c = context()) return c->realm()->global->deleteProperty(vm, key);
  return refuse(vm);
}
void WindowProxy::ownKeys(VM& vm, ValueList& out) {
  if (const Context* c = context()) return c->realm()->global->ownKeys(vm, out);
  for (uint32_t i = 0; i < frame_->visibleChildren().size(); ++i) out.push(PropertyKey(i).toValue(vm));
  for (const char* name : {"window", "self", "location", "close", "closed", "focus", "blur", "frames", "length", "top", "opener", "parent", "postMessage", "then"}) {
    out.push(vm.key(name).string());
  }
  for (Symbol* s : {vm.symbols.toStringTag, vm.symbols.hasInstance, vm.symbols.isConcatSpreadable}) out.push(s);
}
Object* WindowProxy::getPrototype(VM& vm) {
  const Context* c = context();
  return c ? c->realm()->global->getPrototype(vm) : nullptr;
}
bool WindowProxy::setPrototype(VM& vm, Object* prototype) {
  const Context* c = context();
  return c ? c->realm()->global->getPrototype(vm) == prototype : prototype == nullptr;
}

}  // namespace twb::bindings
