#include "bindings/service_worker_clients.h"

#include <string>

#include "bindings/context.h"
#include "bindings/glue.h"
#include "bindings/messages.h"
#include "bindings/service_worker.h"
#include "js/builtins/builtins.h"
#include "js/operations.h"

// The clients of a service worker. Each request goes to the browser, which answers it with what the origin may see.
namespace twb::bindings {

namespace {

using js::PromiseObject;
using js::Value;
using js::ValueList;
using js::VM;

// A promise that is rejected with a DOMException of this name.
Value rejectedWithDom(Context& c, const char* name, const std::string& message) {
  PromiseObject* const p = newPromise(c.vm());
  rejectPromise(c.vm(), p, c.domException(name, message));
  return Value(p);
}

}  // namespace

Plain* ServiceWorkerGlobalScope_clients(Context& c, EventTarget&) {
  return c.single("clients", [&] { return c.make<Plain>(Id::Clients); });
}

js::Value Clients_get(Context& c, Plain&, js::Value id) {
  VM& vm = c.vm();
  const std::string text = toText(vm, id);
  if (vm.hasException()) return Value();
  PromiseObject* const p = newPromise(vm);
  // An id that long cannot be one of ours: nothing is sent for it.
  if (text.size() > ipc::kMaxServiceWorkerUrl) {
    resolvePromise(vm, p, Value());
    return Value(p);
  }
  ServiceWorkerGlobal& g = c.serviceWorkerGlobal();
  const uint32_t request = g.expect(ServiceWorkerGlobal::Ask::FindOne, p);
  // Uncontrolled clients count too: their ids are the ones that the script already has.
  g.send(ipc::FindClients{.request = request, .id = {text}, .withUncontrolled = true});
  return Value(p);
}

js::Value Clients_matchAll(Context& c, Plain&, js::Value options) {
  VM& vm = c.vm();
  if (!options.isNullish() && !options.isObject()) {
    vm.throwTypeError("the options are no object");
    return Value();
  }
  const Value uncontrolled = member(vm, options, "includeUncontrolled");
  if (vm.hasException()) return Value();
  const bool withUncontrolled = !uncontrolled.isUndefined() && js::toBoolean(uncontrolled);
  const Value typeValue = member(vm, options, "type");
  if (vm.hasException()) return Value();
  const std::string type = typeValue.isUndefined() ? std::string("window") : toText(vm, typeValue);
  if (vm.hasException()) return Value();
  if (type != "window" && type != "worker" && type != "sharedworker" && type != "all") {
    vm.throwTypeError("'" + type + "' is no type of client");
    return Value();
  }
  ServiceWorkerGlobal& g = c.serviceWorkerGlobal();
  PromiseObject* const p = newPromise(vm);
  const uint32_t request = g.expect(ServiceWorkerGlobal::Ask::FindAll, p, type);
  g.send(ipc::FindClients{.request = request, .id = {}, .withUncontrolled = withUncontrolled});
  return Value(p);
}

js::Value Clients_openWindow(Context& c, Plain&, js::Value) {
  return rejectedWithDom(c, "InvalidAccessError", "a service worker cannot open a window yet");
}

js::Value Clients_claim(Context& c, Plain&) {
  ServiceWorkerGlobal& g = c.serviceWorkerGlobal();
  PromiseObject* const p = newPromise(c.vm());
  const uint32_t request = g.expect(ServiceWorkerGlobal::Ask::Claim, p);
  g.send(ipc::ClaimClients{.request = request});
  return Value(p);
}

std::string Client_url(Context&, ClientObject& self) { return self.info.url; }

std::string Client_frameType(Context&, ClientObject& self) {
  if (self.info.kind != ipc::ClientKind::Window) return "none";
  return self.info.isNested ? "nested" : "top-level";
}

std::string Client_id(Context&, ClientObject& self) { return self.info.id; }

std::string Client_type(Context&, ClientObject& self) {
  return self.info.kind == ipc::ClientKind::Window ? "window" : "sharedworker";
}

void Client_postMessage(Context& c, ClientObject& self, js::Value message, js::Value transfer) {
  ServiceWorkerGlobal& g = c.serviceWorkerGlobal();
  ipc::Bytes bytes;
  std::vector<uint32_t> ports;
  if (!packForBrowser(c, g.client(), message, transfer, bytes, ports)) return;
  g.send(ipc::PostToClient{.client = self.info.id, .message = std::move(bytes), .ports = std::move(ports)});
}

std::string WindowClient_visibilityState(Context&, WindowClientObject& self) { return self.info.isVisible ? "visible" : "hidden"; }

bool WindowClient_focused(Context&, WindowClientObject& self) { return self.info.isFocused; }

js::Value WindowClient_focus(Context& c, WindowClientObject&) {
  return rejectedWithDom(c, "InvalidAccessError", "a service worker cannot focus a window yet");
}

js::Value WindowClient_navigate(Context& c, WindowClientObject&, js::Value url) {
  VM& vm = c.vm();
  const std::string text = toText(vm, url);
  if (vm.hasException()) return Value();
  // The address is resolved as the document would: one that does not parse is a TypeError.
  if (!c.resolve(text)) {
    PromiseObject* const p = newPromise(vm);
    rejectPromise(vm, p, vm.makeError(js::ErrorType::TypeError, "'" + text + "' is no valid address"));
    return Value(p);
  }
  return rejectedWithDom(c, "InvalidAccessError", "a service worker cannot navigate a window yet");
}

js::Value clientObject(Context& c, const ipc::ClientInfo& info) {
  if (info.kind == ipc::ClientKind::Window) return c.make<WindowClientObject>(Id::WindowClient, info);
  return c.make<ClientObject>(Id::Client, info);
}

}  // namespace twb::bindings
