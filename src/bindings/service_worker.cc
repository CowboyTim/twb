#include "bindings/service_worker.h"

#include <algorithm>

#include "base/strings.h"
#include "bindings/context.h"
#include "bindings/glue.h"
#include "bindings/messages.h"
#include "bindings/objects.h"
#include "csp/sandbox.h"
#include "js/builtins/builtins.h"

namespace twb::bindings {

using namespace js;

namespace {

// The states of a version, as the ServiceWorker interface names them.
constexpr const char* kStateNames[] = {"installing", "installed", "activating", "activated"};

const char* stateName(const ServiceWorkers::Version& v) {
  if (v.isRedundant) return "redundant";
  return kStateNames[static_cast<size_t>(v.stage)];
}

std::optional<ipc::RegistrationInfo> decodeInfo(const ipc::Bytes& bytes) {
  const auto text = bytes.take(ipc::kMaxServiceWorkerList);
  if (!text) return std::nullopt;
  return ipc::decode<ipc::RegistrationInfo>({reinterpret_cast<const uint8_t*>(text->data()), text->size()});
}

std::vector<ipc::RegistrationInfo> decodeInfos(const ipc::Bytes& bytes) {
  const auto text = bytes.take(ipc::kMaxServiceWorkerList);
  if (!text) return {};
  return ipc::decode<std::vector<ipc::RegistrationInfo>>({reinterpret_cast<const uint8_t*>(text->data()), text->size()}).value_or(std::vector<ipc::RegistrationInfo>{});
}

// The error that a promise is rejected with, as the browser names it.
Value errorValue(Context& c, ipc::ServiceWorkerError error, const std::string& message) {
  switch (error) {
    case ipc::ServiceWorkerError::Type: return Value(c.vm().makeError(ErrorType::TypeError, message));
    case ipc::ServiceWorkerError::Security: return Value(c.domException("SecurityError", message));
    case ipc::ServiceWorkerError::InvalidState: return Value(c.domException("InvalidStateError", message));
    case ipc::ServiceWorkerError::Abort: return Value(c.domException("AbortError", message));
    case ipc::ServiceWorkerError::Quota: return Value(c.domException("QuotaExceededError", message));
    case ipc::ServiceWorkerError::None: break;
  }
  return Value(c.domException("OperationError", message));
}

}  // namespace

// ---- Objects ----

ServiceWorkerRegistration::ServiceWorkerRegistration(Shape* shape, Id i, std::shared_ptr<ServiceWorkerTable> t, ipc::RegistrationId n)
    : EventTarget(shape, i), table(std::move(t)), number(n) {}

ServiceWorkerRegistration::~ServiceWorkerRegistration() {
  const auto it = table->registrations.find(number);
  if (it != table->registrations.end() && it->second == this) table->registrations.erase(it);
}

ServiceWorker::ServiceWorker(Shape* shape, Id i, std::shared_ptr<ServiceWorkerTable> t, ipc::ServiceWorkerId n)
    : EventTarget(shape, i), table(std::move(t)), number(n) {}

ServiceWorker::~ServiceWorker() {
  const auto it = table->workers.find(number);
  if (it != table->workers.end() && it->second == this) table->workers.erase(it);
}

void ServiceWorkerTable::trace(Tracer& t) {
  // Objects that are only held by the script may go; the ones with listeners can still get events.
  for (const auto& [n, w] : workers) {
    if (!w->listeners.empty()) t.visit(w);
  }
  for (const auto& [n, r] : registrations) {
    if (!r->listeners.empty()) t.visit(r);
  }
}

// ---- The copy ----

ServiceWorkers::ServiceWorkers(Context& c, ServiceWorkerClient& client) : c_(c), client_(client), vm_(c.vm()) {
  // A service worker has no navigator, so there is no container.
  if (!c.isWorker()) container_ = c.single("serviceWorker", [&] { return c.make<ServiceWorkerContainer>(Id::ServiceWorkerContainer); });
}

ServiceWorkers::~ServiceWorkers() = default;

void ServiceWorkers::trace(Tracer& t) { table_->trace(t); }

const ServiceWorkers::Version* ServiceWorkers::version(ipc::ServiceWorkerId id) const {
  const auto it = versions_.find(id);
  return it == versions_.end() ? nullptr : &it->second;
}

const ServiceWorkers::Registration* ServiceWorkers::registration(ipc::RegistrationId id) const {
  const auto it = registrations_.find(id);
  return it == registrations_.end() ? nullptr : &it->second;
}

ServiceWorker* ServiceWorkers::workerObject(ipc::ServiceWorkerId id) {
  if (!version(id)) return nullptr;
  const auto it = table_->workers.find(id);
  if (it != table_->workers.end()) return it->second;
  ServiceWorker* const w = c_.make<ServiceWorker>(Id::ServiceWorker, table_, id);
  table_->workers[id] = w;
  return w;
}

ServiceWorkerRegistration* ServiceWorkers::registrationObject(ipc::RegistrationId id) {
  if (!registration(id)) return nullptr;
  const auto it = table_->registrations.find(id);
  if (it != table_->registrations.end()) return it->second;
  ServiceWorkerRegistration* const r = c_.make<ServiceWorkerRegistration>(Id::ServiceWorkerRegistration, table_, id);
  table_->registrations[id] = r;
  return r;
}

void ServiceWorkers::apply(ipc::RegistrationId id, const std::optional<ipc::RegistrationInfo>& info) {
  const Registration before = registration(id) ? *registration(id) : Registration{.isGone = true};
  const auto slot = [](const std::vector<ipc::ServiceWorkerInfo>& v) -> std::optional<ipc::ServiceWorkerId> {
    return v.empty() ? std::nullopt : std::optional(v[0].id);
  };
  Registration now = before;
  std::vector<ipc::ServiceWorkerInfo> listed;
  if (info) {
    now = Registration{.scope = info->scope, .updateViaCache = info->updateViaCache, .installing = slot(info->installing),
                       .waiting = slot(info->waiting), .active = slot(info->active)};
    for (const auto* v : {&info->installing, &info->waiting, &info->active}) listed.insert(listed.end(), v->begin(), v->end());
  } else {
    now.isGone = true;
    now.installing = now.waiting = now.active = std::nullopt;
  }
  registrations_[id] = now;

  // The versions that are there now are not redundant, and their states are what the browser says.
  for (const ipc::ServiceWorkerInfo& w : listed) {
    const auto it = versions_.find(w.id);
    if (it == versions_.end()) {
      versions_[w.id] = Version{.registration = id, .url = w.url, .stage = w.stage};
    } else if (it->second.stage != w.stage && !it->second.isRedundant) {
      it->second.stage = w.stage;
      queued_.push_back([this, n = w.id] {
        if (ServiceWorker* o = table_->workers.contains(n) ? table_->workers[n] : nullptr) c_.fire(*o, "statechange");
      });
    }
  }
  // The versions that were there and are not any more have become redundant.
  for (const auto& old : {before.installing, before.waiting, before.active}) {
    if (!old) continue;
    const bool isListed = std::ranges::any_of(listed, [&](const ipc::ServiceWorkerInfo& w) { return w.id == *old; });
    auto it = versions_.find(*old);
    if (isListed || it == versions_.end() || it->second.isRedundant) continue;
    it->second.isRedundant = true;
    queued_.push_back([this, n = *old] {
      if (ServiceWorker* o = table_->workers.contains(n) ? table_->workers[n] : nullptr) c_.fire(*o, "statechange");
    });
  }
  if (info && now.installing && before.installing != now.installing) {
    queued_.push_back([this, id] {
      if (ServiceWorkerRegistration* r = table_->registrations.contains(id) ? table_->registrations[id] : nullptr) c_.fire(*r, "updatefound");
    });
  }
}

void ServiceWorkers::upsert(const ipc::ServiceWorkerInfo& info) {
  if (versions_.contains(info.id)) return;
  versions_[info.id] = Version{.registration = info.registration, .url = info.url, .stage = info.stage};
}

void ServiceWorkers::task(std::function<void()> f) {
  c_.post([this, f = std::move(f)] {
    if (c_.isFullyActive()) f();
  });
}

void ServiceWorkers::registrationChanged(const ipc::RegistrationChanged& m) {
  const ipc::RegistrationId id = m.registration;
  if (m.info.small.empty() && m.info.large.empty()) {
    return task([this, id] {
      apply(id, std::nullopt);
      drainEvents();
    });
  }
  // A broken one is taken as no change at all.
  const auto info = decodeInfo(m.info);
  if (!info) return;
  task([this, id, info] {
    apply(id, info);
    drainEvents();
  });
}

void ServiceWorkers::adopt(const ipc::RegistrationInfo& info) {
  apply(info.id, info);
  queued_.clear();  // nothing is there yet to fire at
}

void ServiceWorkers::clientAdded(const ipc::ClientAdded& m) {
  clientId_ = m.id;
  controller_.reset();
  if (m.controller.empty()) return;
  upsert(m.controller[0]);
  controller_ = m.controller[0].id;
}

void ServiceWorkers::controllerChanged(const ipc::ControllerChanged& m) {
  const std::optional<ipc::ServiceWorkerId> next = m.controller.empty() ? std::nullopt : std::optional(m.controller[0].id);
  task([this, next, m] {
    if (!m.controller.empty()) upsert(m.controller[0]);
    if (next == controller_) return;
    controller_ = next;
    queued_.push_back([this] {
      if (container_) c_.fire(*container_, "controllerchange");
    });
    drainEvents();
  });
}

void ServiceWorkers::answered(const ipc::ServiceWorkerAnswer& m) {
  const auto it = pending_.find(m.request);
  if (it == pending_.end()) return;
  const Pending pending = it->second;
  pending_.erase(it);
  const std::vector<ipc::RegistrationInfo> infos = decodeInfos(m.registrations);
  // The copy is brought up to date and the promise settled in one task, so that its reactions see the new registration
  // (such as installing); the events of the change come in the task after, when those reactions have run.
  const bool value = m.value;
  const ipc::ServiceWorkerError error = m.error;
  const std::string message = m.message;
  task([this, pending, infos, value, error, message] {
    for (const ipc::RegistrationInfo& info : infos) apply(info.id, info);
    settle(pending.kind, pending.promise, infos, value, error, message);
  });
  task([this] { drainEvents(); });
}

void ServiceWorkers::settle(Ask kind, const std::shared_ptr<js::Handle<js::PromiseObject>>& promise, const std::vector<ipc::RegistrationInfo>& infos,
                            bool value, ipc::ServiceWorkerError error, const std::string& message) {
  PromiseObject* const p = promise->get();
  if (!p) return;
  if (error != ipc::ServiceWorkerError::None) return rejectPromise(vm_, p, errorValue(c_, error, message));
  const auto first = [&]() -> ServiceWorkerRegistration* { return infos.empty() ? nullptr : registrationObject(infos[0].id); };
  switch (kind) {
    case Ask::Register:
    case Ask::Update:
    case Ask::Ready: {
      ServiceWorkerRegistration* const r = first();
      if (!r) return rejectPromise(vm_, p, errorValue(c_, ipc::ServiceWorkerError::Type, "no registration"));
      return resolvePromise(vm_, p, Value(r));
    }
    case Ask::GetOne: {
      ServiceWorkerRegistration* const r = first();
      return resolvePromise(vm_, p, r ? Value(r) : Value());
    }
    case Ask::GetAll: {
      ValueList list(vm_);
      for (const ipc::RegistrationInfo& info : infos) {
        if (ServiceWorkerRegistration* r = registrationObject(info.id)) list.push(Value(r));
      }
      return resolvePromise(vm_, p, Value(vm_.arrayFrom(list)));
    }
    case Ask::Unregister: return resolvePromise(vm_, p, Value(value));
  }
}

PromiseObject* ServiceWorkers::ready() {
  if (!ready_) {
    PromiseObject* const p = newPromise(vm_);
    ready_ = std::make_shared<js::Handle<PromiseObject>>(vm_, p);
    const uint32_t request = expect(Ask::Ready, p);
    send(ipc::WaitForReady{.document = document(), .request = request});
  }
  return ready_->get();
}

uint32_t ServiceWorkers::expect(Ask kind, PromiseObject* promise) {
  const uint32_t request = ++lastRequest_;
  pending_[request] = Pending{.kind = kind, .promise = std::make_shared<js::Handle<PromiseObject>>(vm_, promise)};
  return request;
}

void ServiceWorkers::messageFrom(ipc::MessageFromServiceWorker m) {
  // The message has to be copied into the task, so it is held by pointer.
  auto held = std::make_shared<ipc::MessageFromServiceWorker>(std::move(m));
  task([this, held] {
    messages_.push_back(std::move(*held));
    drainMessages();
  });
}

void ServiceWorkers::startMessages() {
  started_ = true;
  task([this] { drainMessages(); });
}

void ServiceWorkers::drainEvents() {
  while (!queued_.empty()) {
    // Each event is a step of its own: the document may have gone in a handler.
    if (!c_.isFullyActive()) {
      queued_.clear();
      return;
    }
    const auto event = std::move(queued_.front());
    queued_.pop_front();
    event();
  }
}

void ServiceWorkers::drainMessages() {
  // Messages wait until the page starts them: startMessages(), setting onmessage, or DOMContentLoaded.
  while (!messages_.empty() && started_ && container_) {
    ipc::MessageFromServiceWorker m = std::move(messages_.front());
    messages_.pop_front();
    // A message that cannot be delivered closes its ports, as the browser must hear of them.
    if (!c_.isFullyActive()) {
      for (const uint32_t n : m.ports) send(ipc::ClosePort{.port = n});
      for (const auto& rest : messages_) {
        for (const uint32_t n : rest.ports) send(ipc::ClosePort{.port = n});
      }
      messages_.clear();
      return;
    }
    const auto text = m.message.take(ipc::kMaxServiceWorkerMessage);
    if (!text || m.ports.size() > ipc::kMaxPortsInMessage) {
      for (const uint32_t n : m.ports) send(ipc::ClosePort{.port = n});
      c_.fire(*container_, "messageerror");
      continue;
    }
    Message message;
    message.bytes = *text;
    for (const auto& end : client_.endsOf(m.ports)) message.given.push_back({.port = end});
    ValueList ports(vm_);
    const Value data = unpack(c_, std::move(message), &ports);
    if (vm_.hasException()) {
      vm_.takeException();
      c_.fire(*container_, "messageerror");
      continue;
    }
    ServiceWorker* const source = m.source.empty() ? nullptr : workerObject(m.source[0].id);
    Event* const event = c_.event(Id::MessageEvent, "message", false, false,
                                  {{"data", data}, {"origin", vm_.string(c_.origin())}, {"lastEventId", vm_.string(std::string())},
                                   {"source", source ? Value(source) : Value::null()}, {"ports", Value(vm_.arrayFrom(ports))}});
    c_.dispatch(*event, *container_);
  }
}

// ---- What scripts see ----

ServiceWorkers& Context::serviceWorkers() {
  // Only where the page may have service workers: see Client::serviceWorkerClient().
  if (!serviceWorkers_) serviceWorkers_ = std::make_shared<ServiceWorkers>(*this, *client().serviceWorkerClient());
  return *serviceWorkers_;
}

namespace {

struct RegisterOptions {
  std::optional<std::string> scope;
  bool isModule = false;
  ipc::ServiceWorkerCache cache = ipc::ServiceWorkerCache::Imports;
};

// The options of register(), as WebIDL reads them. Throws for what is wrong.
bool readRegisterOptions(Context& c, Value v, RegisterOptions& out) {
  VM& vm = c.vm();
  if (!v.isNullish() && !v.isObject()) return vm.throwTypeError("the options are no object"), false;
  const auto word = [&](const char* name, std::string other) {
    const Value given = member(vm, v, name);
    return vm.hasException() || given.isUndefined() ? other : toText(vm, given);
  };
  const Value scope = member(vm, v, "scope");
  if (vm.hasException()) return false;
  if (!scope.isUndefined()) {
    out.scope = toText(vm, scope);
    if (vm.hasException()) return false;
  }
  const std::string type = word("type", "classic");
  if (vm.hasException()) return false;
  if (type != "classic" && type != "module") return vm.throwTypeError("'" + type + "' is no type of a worker"), false;
  out.isModule = type == "module";
  const std::string cache = word("updateViaCache", "imports");
  if (vm.hasException()) return false;
  if (cache == "all") {
    out.cache = ipc::ServiceWorkerCache::All;
  } else if (cache == "none") {
    out.cache = ipc::ServiceWorkerCache::None;
  } else if (cache != "imports") {
    return vm.throwTypeError("'" + cache + "' is no value of updateViaCache"), false;
  }
  return true;
}

// An address of a service worker, resolved in the document. Too long ones are refused before anything is sent.
std::optional<std::string> addressOf(Context& c, const std::string& text) {
  const auto url = c.resolve(text);
  if (!url || text.size() > ipc::kMaxServiceWorkerUrl) return std::nullopt;
  return url->href(false);
}

}  // namespace

// ---- navigator.serviceWorker ----

// A sandboxed frame without allow-same-origin has an origin of its own, and no service workers.
ServiceWorkerContainer* NavigatorServiceWorker_serviceWorker(Context& c, Plain&) {
  if (c.sandbox() & csp::kNoOrigin) return c.throwDom("SecurityError", "this frame has an origin of its own, and may not use service workers");
  return c.serviceWorkers().container();
}

ServiceWorker* ServiceWorkerContainer_controller(Context& c, ServiceWorkerContainer&) {
  ServiceWorkers& sw = c.serviceWorkers();
  const auto controller = sw.controller();
  return controller ? sw.workerObject(*controller) : nullptr;
}

Value ServiceWorkerContainer_ready(Context& c, ServiceWorkerContainer&) { return Value(c.serviceWorkers().ready()); }

Value ServiceWorkerContainer_register(Context& c, ServiceWorkerContainer&, const std::string& url, Value options) {
  VM& vm = c.vm();
  RegisterOptions o;
  if (!readRegisterOptions(c, options, o)) return Value();
  const auto script = addressOf(c, url);
  if (!script) {
    vm.throwTypeError("'" + url + "' is no valid address of a service worker");
    return Value();
  }
  // Such addresses exist in one process only, so a service worker cannot be loaded from them.
  const auto resolved = c.resolve(url);
  if (resolved->scheme() == "blob" || resolved->scheme() == "data") {
    vm.throwTypeError("a service worker cannot be made from '" + resolved->scheme() + ":' addresses");
    return Value();
  }
  std::vector<std::string> scope;
  if (o.scope) {
    const auto found = addressOf(c, *o.scope);
    if (!found) {
      vm.throwTypeError("'" + *o.scope + "' is no valid scope");
      return Value();
    }
    scope.push_back(*found);
  }
  // The policy of the page decides, as for a SharedWorker: a refusal is a rejection, and the console says why.
  if (!c.serviceWorkers().mayLoadWorker(*script)) {
    c.client().console("error", "The policy of the page forbids the service worker '" + *script + "'");
    PromiseObject* const refused = newPromise(vm);
    rejectPromise(vm, refused, Value(c.domException("SecurityError", "the policy of the page forbids this service worker")));
    return Value(refused);
  }
  ServiceWorkers& sw = c.serviceWorkers();
  PromiseObject* const p = newPromise(vm);
  const uint32_t request = sw.expect(ServiceWorkers::Ask::Register, p);
  sw.send(ipc::RegisterServiceWorker{.document = sw.document(), .request = request, .url = *script, .scope = std::move(scope),
                                     .isModule = o.isModule, .updateViaCache = o.cache});
  return Value(p);
}

Value ServiceWorkerContainer_getRegistration(Context& c, ServiceWorkerContainer&, Value clientURL) {
  VM& vm = c.vm();
  std::string address = c.url().href(false);
  if (!clientURL.isUndefined()) {
    const auto found = addressOf(c, toText(vm, clientURL));
    if (vm.hasException()) return Value();
    if (!found) {
      vm.throwTypeError("the address is no valid URL");
      return Value();
    }
    address = *found;
  }
  ServiceWorkers& sw = c.serviceWorkers();
  PromiseObject* const p = newPromise(vm);
  const uint32_t request = sw.expect(ServiceWorkers::Ask::GetOne, p);
  sw.send(ipc::GetRegistrations{.document = sw.document(), .request = request, .url = {address}});
  return Value(p);
}

Value ServiceWorkerContainer_getRegistrations(Context& c, ServiceWorkerContainer&) {
  ServiceWorkers& sw = c.serviceWorkers();
  PromiseObject* const p = newPromise(c.vm());
  const uint32_t request = sw.expect(ServiceWorkers::Ask::GetAll, p);
  sw.send(ipc::GetRegistrations{.document = sw.document(), .request = request, .url = {}});
  return Value(p);
}

void ServiceWorkerContainer_startMessages(Context& c, ServiceWorkerContainer&) { c.serviceWorkers().startMessages(); }

// ---- ServiceWorkerRegistration ----

namespace {

ServiceWorker* workerOf(Context& c, ServiceWorkerRegistration& self, std::optional<ipc::ServiceWorkerId> ServiceWorkers::Registration::*slot) {
  ServiceWorkers& sw = c.serviceWorkers();
  const ServiceWorkers::Registration* r = sw.registration(self.number);
  return r && r->*slot ? sw.workerObject(*(r->*slot)) : nullptr;
}

}  // namespace

ServiceWorker* ServiceWorkerRegistration_installing(Context& c, ServiceWorkerRegistration& self) {
  return workerOf(c, self, &ServiceWorkers::Registration::installing);
}
ServiceWorker* ServiceWorkerRegistration_waiting(Context& c, ServiceWorkerRegistration& self) {
  return workerOf(c, self, &ServiceWorkers::Registration::waiting);
}
ServiceWorker* ServiceWorkerRegistration_active(Context& c, ServiceWorkerRegistration& self) {
  return workerOf(c, self, &ServiceWorkers::Registration::active);
}

std::string ServiceWorkerRegistration_scope(Context& c, ServiceWorkerRegistration& self) {
  const ServiceWorkers::Registration* r = c.serviceWorkers().registration(self.number);
  return r ? r->scope : std::string();
}

std::string ServiceWorkerRegistration_updateViaCache(Context& c, ServiceWorkerRegistration& self) {
  const ServiceWorkers::Registration* r = c.serviceWorkers().registration(self.number);
  constexpr const char* kNames[] = {"imports", "all", "none"};
  return r ? kNames[static_cast<size_t>(r->updateViaCache)] : "imports";
}

Value ServiceWorkerRegistration_update(Context& c, ServiceWorkerRegistration& self) {
  ServiceWorkers& sw = c.serviceWorkers();
  PromiseObject* const p = newPromise(c.vm());
  const uint32_t request = sw.expect(ServiceWorkers::Ask::Update, p);
  sw.send(ipc::UpdateRegistration{.document = sw.document(), .request = request, .registration = self.number});
  return Value(p);
}

Value ServiceWorkerRegistration_unregister(Context& c, ServiceWorkerRegistration& self) {
  ServiceWorkers& sw = c.serviceWorkers();
  PromiseObject* const p = newPromise(c.vm());
  const uint32_t request = sw.expect(ServiceWorkers::Ask::Unregister, p);
  sw.send(ipc::Unregister{.document = sw.document(), .request = request, .registration = self.number});
  return Value(p);
}

// ---- ServiceWorker ----

std::string ServiceWorker_scriptURL(Context& c, ServiceWorker& self) {
  const ServiceWorkers::Version* v = c.serviceWorkers().version(self.number);
  return v ? v->url : std::string();
}

std::string ServiceWorker_state(Context& c, ServiceWorker& self) {
  const ServiceWorkers::Version* v = c.serviceWorkers().version(self.number);
  return v ? stateName(*v) : "redundant";
}

void ServiceWorker_postMessage(Context& c, ServiceWorker& self, Value message, Value options) {
  // A removed frame (or one whose document was replaced) cannot post any more.
  if (!c.isFullyActive()) return domError(c, "InvalidStateError", "the document is not active");
  ServiceWorkers& sw = c.serviceWorkers();
  const ServiceWorkers::Version* v = sw.version(self.number);
  if (!v || v->isRedundant) return domError(c, "InvalidStateError", "the service worker is redundant");
  ipc::Bytes bytes;
  std::vector<uint32_t> ports;
  if (!packForBrowser(c, sw.client(), message, options, bytes, ports)) return;
  sw.send(ipc::PostToServiceWorker{.document = sw.document(), .worker = self.number, .message = std::move(bytes), .ports = std::move(ports)});
}

}  // namespace twb::bindings

// ---- The worker's own side ----

namespace twb::bindings {

namespace {

// Whether a client is of the type that matchAll() asks for.
bool matchesType(const std::string& filter, ipc::ClientKind kind) {
  if (filter.empty() || filter == "all") return true;
  if (filter == "window") return kind == ipc::ClientKind::Window;
  if (filter == "worker" || filter == "sharedworker") return kind == ipc::ClientKind::SharedWorker;
  return false;
}

}  // namespace

bool packForBrowser(Context& c, ServiceWorkerClient& client, Value message, Value options, ipc::Bytes& bytes, std::vector<uint32_t>& ports) {
  VM& vm = c.vm();
  ValueList transfer(vm);
  if (!readTransfer(c, options, transfer)) return false;
  Message m;
  if (!pack(c, message, transfer, m, true)) return false;
  if (!m.contents.empty() || m.bytes.size() > ipc::kMaxServiceWorkerMessage) {
    domError(c, "DataCloneError", "this cannot be sent to another process");
    return false;
  }
  std::vector<std::shared_ptr<PortEnd>> ends;
  for (const Message::Given& g : m.given) {
    // An entry with nothing in it is a transferred ArrayBuffer, which is copied into the bytes already, as with a Worker.
    if (g.canvas || g.readable || g.writable) {
      domError(c, "DataCloneError", "only ports and buffers can be sent along with a message here");
      return false;
    }
    if (g.port) ends.push_back(g.port);
  }
  if (ends.size() > ipc::kMaxPortsInMessage) {
    domError(c, "DataCloneError", "too many ports in one message");
    return false;
  }
  ports = client.numbersOf(ends);
  bytes = ipc::Bytes::of(std::move(m.bytes));
  return true;
}

namespace {

// Rejects the promise of a request with what the browser has answered.
void rejectWith(Context& c, PromiseObject* p, ipc::ServiceWorkerError error, const std::string& message) {
  rejectPromise(c.vm(), p, errorValue(c, error, message));
}

}  // namespace

ServiceWorkerGlobal& Context::serviceWorkerGlobal() {
  if (!serviceWorkerGlobal_) serviceWorkerGlobal_ = std::make_shared<ServiceWorkerGlobal>(*this, *client().serviceWorkerClient());
  return *serviceWorkerGlobal_;
}

ServiceWorkerGlobal::ServiceWorkerGlobal(Context& c, ServiceWorkerClient& client) : c_(c), client_(client), vm_(c.vm()) {}

ServiceWorkerGlobal::~ServiceWorkerGlobal() = default;

uint32_t ServiceWorkerGlobal::expect(Ask kind, PromiseObject* promise, const std::string& filter) {
  const uint32_t request = ++lastRequest_;
  pending_[request] = Pending{.kind = kind, .filter = filter, .promise = std::make_shared<js::Handle<PromiseObject>>(vm_, promise)};
  return request;
}

void ServiceWorkerGlobal::run(const ipc::ServiceWorkerEvent& event) {
  const uint32_t number = event.event;
  if (running_.contains(number)) return;  // the browser numbers events once
  Event* e = nullptr;
  if (event.kind == ipc::ServiceWorkerEventKind::Message) {
    const auto text = event.message.take(ipc::kMaxServiceWorkerMessage);
    Message message;
    if (text) message.bytes = *text;
    for (const auto& end : client_.endsOf(event.ports)) message.given.push_back({.port = end});
    ValueList ports(vm_);
    const Value data = text ? unpack(c_, std::move(message), &ports) : Value();
    if (vm_.hasException()) vm_.takeException();
    const Value source = event.client.empty() ? Value::null() : clientObject(c_, event.client[0]);
    e = c_.event(Id::ExtendableMessageEvent, "message", false, false,
                 {{"data", data}, {"origin", vm_.string(c_.origin())}, {"lastEventId", vm_.string(std::string())}, {"source", source},
                  {"ports", Value(vm_.arrayFrom(ports))}});
  } else {
    if (event.kind == ipc::ServiceWorkerEventKind::Install) e = c_.event(Id::InstallEvent, "install", false, false);
    else e = c_.event(Id::ExtendableEvent, "activate", false, false);
  }
  Running& r = running_[number];
  r.number = number;
  r.event = std::make_shared<js::Handle<Event>>(vm_, e);
  c_.dispatch(*e, c_.window());
  // The handlers have returned: a throwing one does not make the install fail, but a rejected promise does.
  const auto it = running_.find(number);
  if (it == running_.end()) return;
  it->second.isDispatched = true;
  finishIfOver(number);
}

void ServiceWorkerGlobal::waitUntil(Event* event, Value promise) {
  // An event that the script made itself is not running, so it cannot wait.
  uint32_t number = 0;
  for (auto& [n, running] : running_) {
    if (running.event->get() == event) number = n;
  }
  if (number == 0) return domError(c_, "InvalidStateError", "the event is over");
  // The promise is waited for as it is, without one of TWB's own around it, so its reactions come in the order of the script.
  // The count goes down in a job that the first reaction queues: a reaction of the script that was made after it still sees
  // the count positive, but a microtask that it queues does not (as the standard has it).
  Object* const awaited = promiseResolve(vm_, Value(vm_.intrinsic(Intrinsic::Promise)), promise);
  if (!awaited) return;
  ++running_[number].pending;
  thenNative(vm_, static_cast<PromiseObject*>(awaited),
             [](VM& vm, Args& args) -> Value {
               settleLater(vm, static_cast<uint32_t>(captured(args, 0).asNumber()), true);
               return {};
             },
             [](VM& vm, Args& args) -> Value {
               settleLater(vm, static_cast<uint32_t>(captured(args, 0).asNumber()), false);
               return {};
             },
             {Value::number(number)});
}

void ServiceWorkerGlobal::settleLater(VM& vm, uint32_t number, bool isOk) {
  const NativeCode settle = [](VM& v, Args& args) -> Value {
    Context::of(v).serviceWorkerGlobal().settled(static_cast<uint32_t>(args[0].asNumber()), args[1].asBool());
    return {};
  };
  vm.enqueue({VM::JobKind::Native, vm.realm(), Value::number(number), Value(isOk), Value(), Value(), settle});
}

void ServiceWorkerGlobal::start(ipc::ServiceWorkerId worker, const ipc::RegistrationInfo& info) {
  version = worker;
  registration = info.id;
  c_.serviceWorkers().adopt(info);
}

void ServiceWorkerGlobal::settled(uint32_t number, bool isOk) {
  const auto it = running_.find(number);
  if (it == running_.end()) return;
  --it->second.pending;
  it->second.isOk = it->second.isOk && isOk;
  finishIfOver(number);
}

void ServiceWorkerGlobal::finishIfOver(uint32_t number) {
  const auto it = running_.find(number);
  if (it == running_.end() || !it->second.isDispatched || it->second.pending > 0) return;
  const bool isOk = it->second.isOk;
  running_.erase(it);
  send(ipc::ServiceWorkerEventDone{.event = number, .isOk = isOk});
}

void ServiceWorkerGlobal::answered(const ipc::ServiceWorkerAnswer& m) {
  const auto it = pending_.find(m.request);
  if (it == pending_.end()) return;
  const Pending pending = it->second;
  pending_.erase(it);
  Context::Entry entry(c_);
  PromiseObject* const p = pending.promise->get();
  if (!p) return;
  if (m.error != ipc::ServiceWorkerError::None) return rejectWith(c_, p, m.error, m.message);
  resolvePromise(vm_, p, Value());
}

void ServiceWorkerGlobal::clientsFound(const ipc::ClientsFound& m) {
  const auto it = pending_.find(m.request);
  if (it == pending_.end()) return;
  const Pending pending = it->second;
  pending_.erase(it);
  Context::Entry entry(c_);
  PromiseObject* const p = pending.promise->get();
  if (!p) return;
  std::vector<ipc::ClientInfo> found;
  if (const auto text = m.clients.take(ipc::kMaxServiceWorkerList)) {
    found = ipc::decode<std::vector<ipc::ClientInfo>>({reinterpret_cast<const uint8_t*>(text->data()), text->size()}).value_or(std::vector<ipc::ClientInfo>{});
  }
  ValueList list(vm_);
  for (const ipc::ClientInfo& info : found) {
    if (!matchesType(pending.filter, info.kind)) continue;
    list.push(clientObject(c_, info));
    if (pending.kind == Ask::FindOne) break;
  }
  if (pending.kind == Ask::FindOne) return resolvePromise(vm_, p, list.size() ? list.pop() : Value());
  resolvePromise(vm_, p, Value(vm_.arrayFrom(list)));
}

// ---- What scripts see ----

Value ServiceWorkerGlobalScope_skipWaiting(Context& c, EventTarget&) {
  ServiceWorkerGlobal& g = c.serviceWorkerGlobal();
  PromiseObject* const p = newPromise(c.vm());
  const uint32_t request = g.expect(ServiceWorkerGlobal::Ask::SkipWaiting, p);
  g.send(ipc::SkipWaiting{.request = request});
  return Value(p);
}

void ExtendableEvent_waitUntil(Context& c, Event& self, Value promise) { c.serviceWorkerGlobal().waitUntil(&self, promise); }

ServiceWorkerRegistration* ServiceWorkerGlobalScope_registration(Context& c, EventTarget&) {
  return c.serviceWorkers().registrationObject(c.serviceWorkerGlobal().registration);
}

ServiceWorker* ServiceWorkerGlobalScope_serviceWorker(Context& c, EventTarget&) {
  return c.serviceWorkers().workerObject(c.serviceWorkerGlobal().version);
}

// new ExtendableEvent() and new ExtendableMessageEvent(): made by the script, so not running, and they cannot wait.
Event* ExtendableEvent_new(Context& c, const std::string& type, Value init) { return Event_make(c, Id::ExtendableEvent, type, init); }
Event* InstallEvent_new(Context& c, const std::string& type, Value init) { return Event_make(c, Id::InstallEvent, type, init); }
Event* ExtendableMessageEvent_new(Context& c, const std::string& type, Value init) {
  return Event_make(c, Id::ExtendableMessageEvent, type, init);
}

}  // namespace twb::bindings
