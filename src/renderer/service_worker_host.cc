// The host side of service workers: the page starts the script of its worker, and passes what the browser sends
// to it on to that worker's thread, and what the worker sends on to the browser.

#include <utility>
#include <variant>

#include "base/log.h"
#include "bindings/scripts.h"
#include "html/encoding.h"
#include "ipc/serialize.h"
#include "renderer/page.h"
#include "renderer/remote_ports.h"
#include "renderer/service_worker_host.h"

namespace twb::renderer {

using bindings::Context;

namespace {

// The numbers of the ports that a message to the browser carries, if it carries any.
std::vector<uint32_t>* portsOf(ipc::RendererToBrowser& message) {
  if (auto* post = std::get_if<ipc::PostToServiceWorker>(&message)) return &post->ports;
  if (auto* client = std::get_if<ipc::PostToClient>(&message)) return &client->ports;
  return nullptr;
}

// Text that is kept in a message, as it is read: nothing if it is too large or invalid.
template <typename T>
std::optional<T> decodeBytes(const ipc::Bytes& bytes, size_t maxSize) {
  const auto text = bytes.take(maxSize);
  if (!text) return std::nullopt;
  return ipc::decode<T>({reinterpret_cast<const uint8_t*>(text->data()), text->size()});
}

// The same bytes in a message of this process. Bytes cannot be copied, as one may hold a file, so this is made again;
// what is too large is empty, which for a registration means that it is gone, so those are dropped instead.
ipc::Bytes copyOf(const ipc::Bytes& bytes, size_t maxSize) {
  const auto text = bytes.take(maxSize);
  return text ? ipc::Bytes::of(*text) : ipc::Bytes{};
}

// A script as the worker runs it: UTF-8, whatever it begins with. This is what the worker does with its own source.
std::string decodedScript(const std::string& bytes) {
  const std::string all = bytes.starts_with("\xEF\xBB\xBF") ? bytes : "\xEF\xBB\xBF" + bytes;
  return html::decodeText({reinterpret_cast<const uint8_t*>(all.data()), all.size()}, "UTF-8");
}

}  // namespace

// ---- The worker's side of its client ----

void ServiceSide::setEnds(std::vector<uint32_t> numbers, std::vector<std::shared_ptr<bindings::PortEnd>> ends) {
  numbers_ = std::move(numbers);
  ends_ = std::move(ends);
}

// The ends were made on the thread of the page, when the event came, and are given here for the ports that it has.
std::vector<std::shared_ptr<bindings::PortEnd>> ServiceSide::endsOf(const std::vector<uint32_t>& numbers) {
  if (numbers.empty() || numbers != numbers_) return {};
  numbers_.clear();
  return std::exchange(ends_, {});
}

// Nothing is numbered or attached here: that happens on the page, in the task that sends the message. Until then the ends
// are only kept, and the numbers given are placeholders, which the page replaces.
std::vector<uint32_t> ServiceSide::numbersOf(const std::vector<std::shared_ptr<bindings::PortEnd>>& ends) {
  pending_ = ends;
  std::vector<uint32_t> placeholders;
  placeholders.reserve(ends.size());
  for (size_t i = 0; i < ends.size(); ++i) placeholders.push_back(static_cast<uint32_t>(i));
  return placeholders;
}

// ---- The host ----

void Page::runServiceWorker(const ipc::StartServiceWorker& start, bindings::WorkerHandler handler) {
  const auto target = url::Url::parse(start.url);
  const auto source = start.source.take(ipc::kMaxServiceWorkerScript);
  const auto policy = start.policy.take(ipc::kMaxServiceWorkerList);
  const auto referrer = start.referrerPolicy.take(ipc::kMaxServiceWorkerList);
  const auto registration = decodeBytes<ipc::RegistrationInfo>(start.registration, ipc::kMaxServiceWorkerList);
  const bool isUsable = target && context_ && host_.poster() && !serviceStart_ && serviceWorker_ == 0 && source && policy && referrer && registration &&
                        start.importCount <= ipc::kMaxServiceWorkerImports && (!start.isModule || bindings::isJavaScriptType(start.mimeType));
  if (!isUsable) return handler.onFailed();
  auto s = std::make_shared<ServiceWorkerStart>();
  s->url = *target;
  s->isModule = start.isModule;
  s->worker = start.worker;
  s->source = *source;
  s->policy = *policy;
  s->referrerPolicy = *referrer;
  s->registration = std::move(*registration);
  s->expected = start.importCount;
  s->handler = std::move(handler);
  serviceStart_ = s;
  // The script can only run with all of its imports in it, so it waits for them if there are any.
  if (s->expected == 0) startServiceScript();
}

void Page::storedImport(const ipc::StoredImport& m) {
  if (!serviceStart_) return;
  // Kept raw, as the worker decodes what it imports. One too large is left out: it is loaded again while the version installs.
  if (const auto text = m.source.take(ipc::kMaxServiceWorkerScript)) serviceStart_->imports[m.url] = *text;
  if (++serviceStart_->received >= serviceStart_->expected) startServiceScript();
}

void Page::startServiceScript() {
  const std::shared_ptr<ServiceWorkerStart> s = std::exchange(serviceStart_, nullptr);
  if (!s) return;
  bindings::WorkerSetup setup{.source = decodedScript(s->source), .url = s->url, .origin = s->url.origin(), .isModule = s->isModule};
  setup.blobs = context_->world().blobs;
  setup.ofOwner = policies();
  setup.policies.self = s->url;
  setup.policies.referrerPolicy = url::referrerPolicyFromHeader(s->referrerPolicy).value_or(url::ReferrerPolicy::Default);
  // Each line is one policy, which is enforced. The network process applies them to the redirects of the worker's fetches,
  // as it does for a page, so it has them before the worker can fetch anything: they go before the worker starts.
  for (std::string_view rest = s->policy; !rest.empty();) {
    const size_t end = rest.find('\n');
    const std::string_view line = rest.substr(0, end);
    if (!line.empty()) {
      setup.policies.policies.addHeader(line, false);
      host_.addPolicy(std::string(line), options_.document);
    }
    if (end == std::string_view::npos) break;
    rest.remove_prefix(end + 1);
  }
  if (!workers_) {
    hub();
    workers_ = std::make_unique<WorkerSet>(poster(), workerLink(), std::static_pointer_cast<BroadcastHub>(context_->world().ofClient),
                                           [this](const std::vector<csp::Violation>& v) { report(v, nullptr); });
  }
  auto service = std::make_shared<ServiceScript>();
  service->worker = s->worker;
  service->registration = std::move(s->registration);
  service->imports = std::move(s->imports);
  serviceWorker_ = workers_->start(std::move(setup), s->handler, nullptr, std::move(service));
  // Nothing comes from a worker that did not start, so the browser hears of it as a failure.
  if (serviceWorker_ == 0) s->handler.onFailed();
}

// The events, promises and answers of the browser, and what the worker has asked for, go to its thread in the order that
// they came. Ports are numbered here, on the thread of the page, and their ends go along with the event.

void Page::serviceWorkerEvent(const ipc::ServiceWorkerEvent& m) {
  // Whenever the event is not delivered, its ports are closed, so that the other ends hear of that.
  if (serviceWorker_ == 0 || !workers_) return host_.remotePorts().closeNumbers(m.ports);
  if (m.kind == ipc::ServiceWorkerEventKind::Install) {
    installEvent_ = m.event;
    // The install failed before its event came (see failInstallForService()): the event is over, unrun.
    if (isInstallOver_) {
      host_.remotePorts().closeNumbers(m.ports);
      host_.toBrowser(ipc::ServiceWorkerEventDone{.event = m.event, .isOk = false});
      return;
    }
  }
  const auto text = m.message.take(ipc::kMaxServiceWorkerMessage);
  if (m.kind == ipc::ServiceWorkerEventKind::Message && !text) {
    // A message too large to be read is not delivered, and its event is over.
    host_.remotePorts().closeNumbers(m.ports);
    sendForService(ipc::ServiceWorkerEventDone{.event = m.event, .isOk = false}, {});
    return;
  }
  auto event = std::make_shared<ipc::ServiceWorkerEvent>(ipc::ServiceWorkerEvent{.event = m.event,
                                                                                 .kind = m.kind,
                                                                                 .message = text ? ipc::Bytes::of(*text) : ipc::Bytes{},
                                                                                 .ports = m.ports,
                                                                                 .client = m.client,
                                                                                 .worker = m.worker});
  auto ends = host_.remotePorts().endsOf(m.ports);
  const bool isDelivered = workers_->onService(serviceWorker_, [event, ends = std::move(ends)](Context& c, ServiceSide& side) {
    side.setEnds(event->ports, ends);
    c.serviceWorkerGlobal().run(*event);
  });
  // No thread is left to run it (the worker has stopped), so its ports are closed here.
  if (!isDelivered) host_.remotePorts().closeNumbers(m.ports);
}

// The browser asks the worker for a fetch: its event goes to the thread of the worker, in order with the other events. If there
// is no worker, the event is answered as failed and is over.
void Page::serviceFetch(ipc::ServiceWorkerFetch m) {
  const uint32_t event = m.event;
  if (serviceWorker_ == 0 || !workers_) return failServiceFetch(event);
  auto copy = std::make_shared<ipc::ServiceWorkerFetch>(std::move(m));
  const bool isDelivered = workers_->onService(serviceWorker_, [copy](Context& c, ServiceSide&) { c.serviceWorkerGlobal().fetch(std::move(*copy)); });
  if (!isDelivered) failServiceFetch(event);
}

void Page::stopServiceFetch(uint32_t event) {
  if (serviceWorker_ == 0 || !workers_) return;
  workers_->onService(serviceWorker_, [event](Context& c, ServiceSide&) { c.serviceWorkerGlobal().stopFetch(event); });
}

void Page::servicePieceUsed(uint32_t event) {
  if (serviceWorker_ == 0 || !workers_) return;
  workers_->onService(serviceWorker_, [event](Context& c, ServiceSide&) { c.serviceWorkerGlobal().pieceUsed(event); });
}

void Page::failServiceFetch(uint32_t event) {
  sendForService(ipc::ServiceFetchAnswer{.number = event, .result = ipc::ServiceFetchResult::Error, .head = {}}, {});
  sendForService(ipc::ServiceWorkerEventDone{.event = event, .isOk = false}, {});
}

void Page::clientsFound(const ipc::ClientsFound& m) {
  if (serviceWorker_ == 0 || !workers_) return;
  auto copy = std::make_shared<ipc::ClientsFound>(ipc::ClientsFound{.request = m.request, .clients = copyOf(m.clients, ipc::kMaxServiceWorkerList)});
  workers_->onService(serviceWorker_, [copy](Context& c, ServiceSide&) { c.serviceWorkerGlobal().clientsFound(*copy); });
}

void Page::answerToWorker(const ipc::ServiceWorkerAnswer& m) {
  if (serviceWorker_ == 0 || !workers_) return;
  auto copy = std::make_shared<ipc::ServiceWorkerAnswer>(ipc::ServiceWorkerAnswer{.document = m.document,
                                                                                  .request = m.request,
                                                                                  .error = m.error,
                                                                                  .message = m.message,
                                                                                  .registrations = copyOf(m.registrations, ipc::kMaxServiceWorkerList),
                                                                                  .value = m.value});
  // The answers of the worker's own copy and of its requests share no numbers with each other's, so each takes what it asked for.
  workers_->onService(serviceWorker_, [copy](Context& c, ServiceSide&) {
    c.serviceWorkerGlobal().answered(*copy);
    c.serviceWorkers().answered(*copy);
  });
}

void Page::registrationToWorker(const ipc::RegistrationChanged& m) {
  if (serviceWorker_ == 0 || !workers_) return;
  // Too large to be read: it is not a change, rather than a registration that is gone.
  const auto info = m.info.take(ipc::kMaxServiceWorkerList);
  if (!info) return;
  auto copy = std::make_shared<ipc::RegistrationChanged>(ipc::RegistrationChanged{.registration = m.registration, .info = ipc::Bytes::of(*info)});
  workers_->onService(serviceWorker_, [copy](Context& c, ServiceSide&) { c.serviceWorkers().registrationChanged(*copy); });
}

// ---- What the worker asks of the page ----

// The worker's messages go here in the order they were sent, one task each. The ports of a message get their numbers here, and
// go out with it: nothing else can take a number in between, and what waits on the ports goes after the message.
void Page::sendForService(ipc::RendererToBrowser message, std::vector<std::shared_ptr<bindings::PortEnd>> ends) {
  // The EventDone of the install goes out once: after the install has failed, that has been sent, and nothing more of it may.
  if (const auto* done = std::get_if<ipc::ServiceWorkerEventDone>(&message); done && installEvent_ && done->event == *installEvent_) {
    if (isInstallOver_) return;
    isInstallOver_ = true;
  }
  std::vector<uint32_t>* ports = portsOf(message);
  if (ports && ports->size() == ends.size()) {
    *ports = host_.remotePorts().numbersOf(ends);
  } else if (ports || !ends.empty()) {
    // Cannot happen with the bindings, which give a number for each port. The message goes without its ports.
    TWB_LOG(Warning) << "a message with ports that do not match them has been sent without them";
    if (ports) ports->clear();
  }
  host_.toBrowser(std::move(message));
  host_.remotePorts().releaseDeferred();
}

// The install of the worker has failed, as the browser hears of it once: its install event is over, and nothing more of the
// install goes out. A script that the worker keeps for the next start is too large to be sent, and the browser fails the
// install on it; here the install is failed instead. If the install event has not come yet, it is over when it comes.
void Page::failInstallForService() {
  if (isInstallOver_) return;
  isInstallOver_ = true;
  if (installEvent_) host_.toBrowser(ipc::ServiceWorkerEventDone{.event = *installEvent_, .isOk = false});
}

bool Page::mayLoadForService(const std::string& url) {
  if (policies_.isEmpty()) return true;
  // As connectShared() checks the script of a worker, with the same report.
  ipc::StartFetch check;
  check.kind = ipc::FetchKind::Worker;
  check.url = url;
  if (check.url.starts_with("http:") && policies_.upgradesRequests()) check.url.insert(4, 1, 's');
  return mayLoad(check);
}

}  // namespace twb::renderer
