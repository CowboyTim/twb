#include "bindings/messages.h"

#include <algorithm>
#include <mutex>

#include "bindings/glue.h"
#include "bindings/node_util.h"
#include "bindings/objects.h"

namespace twb::bindings {

using namespace js;

// ---- The two ends ----

namespace {

// One for all channels. Nothing else is done while it is held.
std::mutex& portMutex() {
  static std::mutex mutex;
  return mutex;
}

}  // namespace

PortEnd::~PortEnd() {
  if (onRelease) onRelease();
}

void sendTo(const std::shared_ptr<PortEnd>& to, Message m) {
  std::function<void(Message)> forward;
  std::function<void(std::function<void()>)> post;
  MessagePort* here = nullptr;
  {
    const std::lock_guard lock(portMutex());
    if (to->forward) {
      forward = to->forward;
    } else {
      to->waiting.push_back(std::move(m));
      if (!to->object || !to->isStarted) return;
      if (to->thread == std::this_thread::get_id()) {
        here = to->object;
      } else {
        post = to->post;
      }
    }
  }
  if (forward) return forward(std::move(m));
  if (here) return here->deliverSoon();
  if (!post) return;
  post([weak = std::weak_ptr(to)] {
    const auto e = weak.lock();
    MessagePort* port = nullptr;
    if (e) {
      // If it was handed over meanwhile, whoever has it now finds the message.
      const std::lock_guard lock(portMutex());
      if (e->thread == std::this_thread::get_id()) port = e->object;
    }
    if (!port) return;
    // Now, as this is a task already, and the end of a worker may be the next one.
    const Context::Entry entry(port->context);
    port->deliver();
  });
}

std::deque<Message> forwardTo(const std::shared_ptr<PortEnd>& end, std::function<void(Message)> forward) {
  const std::lock_guard lock(portMutex());
  end->forward = std::move(forward);
  return std::exchange(end->waiting, {});
}

void onRelease(const std::shared_ptr<PortEnd>& end, std::function<void()> task) {
  const std::lock_guard lock(portMutex());
  end->onRelease = std::move(task);
}

std::pair<std::shared_ptr<PortEnd>, std::shared_ptr<PortEnd>> makeChannel() {
  const auto one = std::make_shared<PortEnd>(), two = std::make_shared<PortEnd>();
  one->other = two;
  two->other = one;
  return {one, two};
}

MessagePort::MessagePort(Shape* shape, Id i, Context& c, std::shared_ptr<PortEnd> e)
    : EventTarget(shape, i), context(c), end(std::move(e)), all_(c.ports) {
  auto post = c.client().poster();
  {
    const std::lock_guard lock(portMutex());
    end->object = this;
    end->world = &c.world();
    end->thread = std::this_thread::get_id();
    end->post = std::move(post);
  }
  all_->insert(this);
}

MessagePort::~MessagePort() {
  all_->erase(this);
  release();
}

void MessagePort::trace(Tracer& t) {
  EventTarget::trace(t);
  t.visit(listener);
  t.visit(target);
  // Whoever can reach one end can send something to the other.
  const auto o = end ? end->other.lock() : nullptr;
  if (!o) return;
  MessagePort* there = nullptr;
  {
    const std::lock_guard lock(portMutex());
    if (o->world == &context.world()) there = o->object;
  }
  t.visit(there);
}

bool MessagePort::isAwaited() const {
  if (!end) return false;
  const auto o = end->other.lock();
  const std::lock_guard lock(portMutex());
  if (!end->isStarted) return false;
  if (!end->waiting.empty()) return true;
  return o && (!o->object || o->world != &context.world());
}

std::shared_ptr<PortEnd> MessagePort::release() {
  if (end) {
    const std::lock_guard lock(portMutex());
    end->object = nullptr;
    end->world = nullptr;
    end->post = nullptr;
    end->isStarted = false;
  }
  return std::exchange(end, nullptr);
}

void MessagePort::start() {
  if (!end) return;
  size_t waiting = 0;
  {
    const std::lock_guard lock(portMutex());
    if (std::exchange(end->isStarted, true)) return;
    waiting = end->waiting.size();
  }
  for (size_t i = 0; i < waiting; ++i) deliverSoon();
}

void MessagePort::stop() {
  const std::lock_guard lock(portMutex());
  if (end) end->isStarted = false;
}

void MessagePort::deliverSoon() {
  context.post([this, weak = std::weak_ptr(end)] {
    // By now it may have been handed over, and this object be gone.
    const auto here = weak.lock();
    if (!here || !context.isFullyActive()) return;
    {
      const std::lock_guard lock(portMutex());
      if (here->object != this) return;
    }
    deliver();
  });
}

void MessagePort::deliver() {
  Message m;
  {
    const std::lock_guard lock(portMutex());
    if (!end->isStarted || end->waiting.empty()) return;
    m = std::move(end->waiting.front());
    end->waiting.pop_front();
  }
  if (listener) {
    const Context::Entry entry(context);
    VM& vm = context.vm();
    const Value v = unpack(context, std::move(m));
    if (vm.hasException()) {
      vm.takeException();
      return listener->receiveBroken(context);
    }
    return listener->receive(context, v);
  }
  deliverMessage(context, target ? *target : *this, std::move(m), "", Value::null());
}

void MessagePort::send(Value message) {
  Message m;
  if (!pack(context, message, ValueList(context.vm()), m)) return;
  if (const auto other = end ? end->other.lock() : nullptr) sendTo(other, std::move(m));
}

// ---- What is handed over ----

bool readTransfer(Context& c, Value v, ValueList& out) {
  VM& vm = c.vm();
  if (v.isNullish()) return true;
  if (!v.isObject()) return vm.throwTypeError("the list of what is handed over is no object"), false;
  const Value method = v.asObject()->get(vm, vm.symbols.iterator);
  if (vm.hasException()) return false;
  if (method.isNullish()) {
    v = member(vm, v, "transfer");
    if (vm.hasException() || v.isUndefined()) return !vm.hasException();
    if (!v.isObject()) return vm.throwTypeError("'transfer' is no list"), false;
  }
  return iterate(vm, v, [&](Value one) {
    if (!one.isObject()) return vm.throwTypeError("only objects can be handed over"), false;
    out.push(one);
    return true;
  });
}

void deliverMessage(Context& c, EventTarget& target, Message m, const std::string& origin, Value source) {
  VM& vm = c.vm();
  ValueList ports(vm);
  const Value data = unpack(c, std::move(m), &ports);
  const bool isBroken = vm.hasException();
  if (isBroken) vm.takeException();
  Array* const list = vm.array();
  for (size_t i = 0; !isBroken && i < ports.size(); ++i) list->push(ports[i]);
  setIntegrity(vm, list, true);
  c.dispatch(*c.event(Id::MessageEvent, isBroken ? "messageerror" : "message", false, false,
                      {{"data", isBroken ? Value::null() : data}, {"origin", vm.string(origin)}, {"source", source}, {"ports", list}}),
             target);
}

// ---- The interfaces ----

void MessageChannel::trace(Tracer& t) {
  Wrapper::trace(t);
  t.visit(port1);
  t.visit(port2);
}

std::pair<MessagePort*, MessagePort*> makePorts(Context& c) {
  const auto [one, two] = makeChannel();
  auto* const first = c.make<MessagePort>(Id::MessagePort, c, one);
  return {first, c.make<MessagePort>(Id::MessagePort, c, two)};
}
MessageChannel* MessageChannel_new(Context& c) {
  auto* const channel = c.make<MessageChannel>(Id::MessageChannel);
  std::tie(channel->port1, channel->port2) = makePorts(c);
  return channel;
}
MessagePort* MessageChannel_port1(Context&, MessageChannel& self) { return self.port1; }
MessagePort* MessageChannel_port2(Context&, MessageChannel& self) { return self.port2; }

void MessagePort_postMessage(Context& c, MessagePort& self, Value message, Value options) {
  VM& vm = c.vm();
  ValueList transfer(vm);
  if (!readTransfer(c, options, transfer)) return;
  const auto other = self.end ? self.end->other.lock() : nullptr;
  MessagePort* there = nullptr;
  bool isRemote = false;
  if (other) {
    const std::lock_guard lock(portMutex());
    if (other->world == &c.world()) there = other->object;
    isRemote = other->forward != nullptr;
  }
  bool isDoomed = false;
  for (size_t i = 0; i < transfer.size(); ++i) {
    if (transfer[i] == Value(&self)) return domError(c, "DataCloneError", "a port cannot be sent through itself");
    isDoomed |= there && transfer[i] == Value(there);
    // Nothing of these can be seen from another process.
    if (isRemote && (native(c, transfer[i], Id::ImageBitmap) || native(c, transfer[i], Id::OffscreenCanvas))) {
      return domError(c, "DataCloneError", "this cannot be sent to another process");
    }
  }
  Message m;
  // Blobs and files stay in the bytes, as they cannot be seen from another process.
  if (!pack(c, message, transfer, m, isRemote)) return;
  if (isDoomed) return c.client().console("warning", "A port was sent to itself, so the message and the channel are lost");
  if (!other || self.context.frame().isClosed()) return;
  sendTo(other, std::move(m));
}
void MessagePort_start(Context&, MessagePort& self) { self.start(); }
void MessagePort_close(Context&, MessagePort& self) { self.release(); }

BroadcastChannel::BroadcastChannel(Shape* shape, Id i, Context& c, std::string n)
    : EventTarget(shape, i), context(c), name(std::move(n)), all_(c.world().broadcasts) {
  all_->push_back(this);
}
BroadcastChannel::~BroadcastChannel() { close(); }
void BroadcastChannel::close() {
  if (!std::exchange(isClosed, true)) std::erase(*all_, this);
}

BroadcastChannel* BroadcastChannel_new(Context& c, const std::string& name) { return c.make<BroadcastChannel>(Id::BroadcastChannel, c, name); }
std::string BroadcastChannel_name(Context&, BroadcastChannel& self) { return self.name; }
void BroadcastChannel_close(Context&, BroadcastChannel& self) { self.close(); }
void BroadcastChannel_postMessage(Context& c, BroadcastChannel& self, Value message) {
  if (self.isClosed) return domError(c, "InvalidStateError", "the channel is closed");
  Message m;
  if (!pack(c, message, ValueList(c.vm()), m, true) || self.context.frame().isClosed()) return;
  self.context.world().broadcast(self.name, m.bytes, self.context.origin(), &self);
  self.context.client().broadcast(self.name, m.bytes);
}

void World::broadcast(const std::string& name, const std::string& bytes, const std::string& origin, const BroadcastChannel* from) {
  for (BroadcastChannel* b : *broadcasts) {
    if (b == from || b->name != name || b->context.frame().isClosed()) continue;
    // It stays until then only if somebody listens, as World::trace() sees to.
    b->context.post([b, all = std::weak_ptr(broadcasts), bytes, origin] {
      const auto list = all.lock();
      if (!list || std::find(list->begin(), list->end(), b) == list->end() || !b->context.isFullyActive()) return;
      deliverMessage(b->context, *b, {.bytes = bytes, .given = {}}, origin, Value::null());
    });
  }
}

Value WindowOrWorker_structuredClone(Context& c, EventTarget&, Value value, Value options) {
  VM& vm = c.vm();
  if (!options.isNullish() && !options.isObject()) return vm.throwTypeError("the second argument is not an object");
  ValueList transfer(vm);
  if (const Value list = member(vm, options, "transfer"); vm.hasException() || (!list.isUndefined() && !readTransfer(c, list, transfer))) return {};
  Message m;
  return pack(c, value, transfer, m) ? unpack(c, std::move(m)) : Value();
}

}  // namespace twb::bindings
