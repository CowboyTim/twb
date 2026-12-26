#include "bindings/glue.h"
#include "bindings/messages.h"
#include "bindings/streams.h"

// Streams that go to another window: each end works through a port, with messages that have a type
// and a value. See streams.h.
namespace twb::bindings {

using namespace js;

namespace {

void sendPart(MessagePort& port, const char* type, Value v) {
  Context& c = port.context;
  Object* const message = c.vm().object();
  put(c, message, "type", c.vm().string(std::string(type)));
  put(c, message, "value", v);
  port.send(message);
}
// The other side has to know if it does not work. Returns false after an exception.
bool sendOrFail(MessagePort& port, const char* type, Value v) {
  VM& vm = port.context.vm();
  sendPart(port, type, v);
  if (!vm.hasException()) return true;
  const Value e = vm.takeException();
  sendPart(port, "error", e);
  vm.takeException();
  return vm.throwValue(e);
}
std::string typeOfPart(Context& c, Value message, Value& value) {
  value = member(c.vm(), message, "value");
  return text(c, member(c.vm(), message, "type"));
}
Value brokenError(Context& c) { return c.domException("DataCloneError", "a chunk could not be copied"); }

MessagePort& portOf(const Args& args) { return *static_cast<MessagePort*>(captured(args, 0).asObject()); }

class Reading final : public PortListener {
 public:
  Reading(MessagePort& p) : port_(p) {}
  void trace(Tracer& t) override {
    t.visit(&port_);
    t.visit(stream);
  }
  void receive(Context& c, Value message) override {
    auto& k = *static_cast<DefaultController*>(stream->controller);
    Value v;
    const std::string type = typeOfPart(c, message, v);
    if (type == "chunk") {
      k.enqueue(c, v);
      if (c.vm().hasException()) c.vm().takeException();
    } else if (type == "close") {
      k.close(c);
      port_.release();
    } else if (type == "error") {
      k.error(c, v);
      port_.release();
    }
  }
  void receiveBroken(Context& c) override {
    const Value e = brokenError(c);
    sendPart(port_, "error", e);
    stream->controller->error(c, e);
    port_.release();
  }
  ReadableStream* stream = nullptr;

 private:
  MessagePort& port_;
};

class Writing final : public PortListener {
 public:
  Writing(MessagePort& p, PromiseObject* r) : port(p), room(r) {}
  void trace(Tracer& t) override {
    t.visit(&port);
    t.visit(stream);
    t.visit(room);
  }
  void receive(Context& c, Value message) override {
    Value v;
    const std::string type = typeOfPart(c, message, v);
    if (type == "error") stream->controller->errorIfNeeded(c, v);
    if (room && (type == "pull" || type == "error")) resolvePromise(c.vm(), std::exchange(room, nullptr), {});
  }
  void receiveBroken(Context& c) override {
    const Value e = brokenError(c);
    sendPart(port, "error", e);
    stream->controller->errorIfNeeded(c, e);
    port.release();
  }
  MessagePort& port;
  WritableStream* stream = nullptr;
  PromiseObject* room;  // until the other side wants a chunk
};

}  // namespace

ReadableStream* readableFrom(Context& c, MessagePort& port) {
  auto* r = c.vm().heap().make<Reading>(port);
  port.listener = r;
  r->stream = makeReadable(c, {}, native(c, [](VM&, Args& args) -> Value {
    sendPart(portOf(args), "pull", {});
    return {};
  }, {&port}), native(c, [](VM&, Args& args) -> Value {
    sendOrFail(portOf(args), "error", args[0]);
    portOf(args).release();
    return {};
  }, {&port}), 0);
  port.start();
  return r->stream;
}

WritableStream* writableTo(Context& c, MessagePort& port) {
  VM& vm = c.vm();
  auto* w = vm.heap().make<Writing>(port, newPromise(vm));
  port.listener = w;
  const auto write = [](VM& v, Args& args) -> Value {
    Context& cc = Context::of(v);
    auto* self = static_cast<Writing*>(captured(args, 0).asCell());
    if (!self->room) self->room = resolvedWith(cc, {});
    return after(cc, self->room, [](VM& v2, Args& a) -> Value {
      auto* s = static_cast<Writing*>(captured(a, 0).asCell());
      s->room = newPromise(v2);
      if (!sendOrFail(s->port, "chunk", captured(a, 1))) s->port.release();
      return {};
    }, nullptr, {captured(args, 0), args[0]});
  };
  const auto close = [](VM&, Args& args) -> Value {
    sendPart(portOf(args), "close", {});
    portOf(args).release();
    return {};
  };
  const auto abort = [](VM&, Args& args) -> Value {
    sendOrFail(portOf(args), "error", args[0]);
    portOf(args).release();
    return {};
  };
  w->stream = makeWritable(c, {}, native(c, write, {Value::cell(w)}), native(c, close, {&port}), native(c, abort, {&port}));
  port.start();
  return w->stream;
}

std::shared_ptr<PortEnd> handOver(Context& c, ReadableStream& s) {
  const auto [here, there] = makePorts(c);
  pipe(c, s, *writableTo(c, *here), {})->isHandled = true;
  return there->release();
}
std::shared_ptr<PortEnd> handOver(Context& c, WritableStream& s) {
  const auto [here, there] = makePorts(c);
  pipe(c, *readableFrom(c, *here), s, {})->isHandled = true;
  return there->release();
}

}  // namespace twb::bindings
