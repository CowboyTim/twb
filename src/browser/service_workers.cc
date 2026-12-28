#include "browser/service_workers.h"

#include <sys/random.h>

#include <algorithm>
#include <cctype>
#include <cerrno>
#include <cstring>
#include <iterator>
#include <set>
#include <type_traits>
#include <variant>

#include "base/log.h"
#include "ipc/bytes.h"
#include "ipc/serialize.h"
#include "url/url.h"

namespace twb::browser {
namespace {

constexpr size_t kMaxWaitersPerDocument = 100;
constexpr size_t kMaxWaitingBytes = size_t{64} << 20;  // of messages that wait for a version to run
constexpr size_t kMaxWaitingMessages = 200;           // per version, not yet sent
constexpr size_t kMaxMimeType = 256;                  // the essence of a MIME type that a worker is started with

ipc::ServiceWorkerError errorOf(ErrorType error) {
  switch (error) {
    case ErrorType::None: return ipc::ServiceWorkerError::None;
    case ErrorType::Type: return ipc::ServiceWorkerError::Type;
    case ErrorType::Security: return ipc::ServiceWorkerError::Security;
    case ErrorType::InvalidState: return ipc::ServiceWorkerError::InvalidState;
    case ErrorType::Abort: return ipc::ServiceWorkerError::Abort;
    case ErrorType::Quota: return ipc::ServiceWorkerError::Quota;
  }
  return ipc::ServiceWorkerError::Abort;
}

ipc::ServiceWorkerCache cacheOf(UpdateViaCache cache) {
  switch (cache) {
    case UpdateViaCache::Imports: return ipc::ServiceWorkerCache::Imports;
    case UpdateViaCache::All: return ipc::ServiceWorkerCache::All;
    case UpdateViaCache::None: return ipc::ServiceWorkerCache::None;
  }
  return ipc::ServiceWorkerCache::Imports;
}

UpdateViaCache cacheFrom(ipc::ServiceWorkerCache cache) {
  switch (cache) {
    case ipc::ServiceWorkerCache::Imports: return UpdateViaCache::Imports;
    case ipc::ServiceWorkerCache::All: return UpdateViaCache::All;
    case ipc::ServiceWorkerCache::None: return UpdateViaCache::None;
  }
  return UpdateViaCache::Imports;
}

// The stage a version shows to scripts. Parsed and redundant versions are not shown.
std::optional<ipc::ServiceWorkerStage> stageOf(WorkerState state) {
  switch (state) {
    case WorkerState::Installing: return ipc::ServiceWorkerStage::Installing;
    case WorkerState::Installed: return ipc::ServiceWorkerStage::Installed;
    case WorkerState::Activating: return ipc::ServiceWorkerStage::Activating;
    case WorkerState::Activated: return ipc::ServiceWorkerStage::Activated;
    case WorkerState::Parsed:
    case WorkerState::Redundant: return std::nullopt;
  }
  return std::nullopt;
}

// A random UUID, version 4, from the kernel.
std::string randomUuid() {
  uint8_t b[16];
  for (size_t at = 0; at < sizeof b;) {
    const ssize_t n = ::getrandom(b + at, sizeof b - at, 0);
    if (n < 0 && errno == EINTR) continue;
    TWB_CHECK(n > 0);
    at += static_cast<size_t>(n);
  }
  b[6] = (b[6] & 0x0f) | 0x40;  // version 4
  b[8] = (b[8] & 0x3f) | 0x80;  // RFC 4122 variant
  static constexpr char kDigits[] = "0123456789abcdef";
  std::string out;
  for (size_t i = 0; i < sizeof b; ++i) {
    if (i == 4 || i == 6 || i == 8 || i == 10) out += '-';
    out += kDigits[b[i] >> 4];
    out += kDigits[b[i] & 15];
  }
  return out;
}

std::string withoutFragment(const url::Url& u) { return u.href(false); }

// An encoded value for a message. A list over the contract's limit is refused.
template <typename T>
bool encodeList(const T& list, ipc::Bytes& out) {
  const auto bytes = ipc::encode(list);
  if (bytes.size() > ipc::kMaxServiceWorkerList) return false;
  out = ipc::Bytes::of(std::string(bytes.begin(), bytes.end()));
  return true;
}

// The essence of a MIME type: lower case, without parameters, at most kMaxMimeType bytes.
std::string essenceOf(const std::string& mime) {
  std::string out = mime.substr(0, mime.find(';'));
  const auto first = out.find_first_not_of(" \t");
  out = first == std::string::npos ? std::string() : out.substr(first, out.find_last_not_of(" \t") - first + 1);
  for (char& ch : out) ch = static_cast<char>(std::tolower(static_cast<unsigned char>(ch)));
  if (out.size() > kMaxMimeType) out.resize(kMaxMimeType);
  return out;
}

// The bytes of a body, as the store writes them. Only their size is looked at elsewhere.
size_t sizeOf(const ipc::Bytes& b) { return b.large.empty() ? b.small.size() : static_cast<size_t>(b.large[0].size); }

ipc::Bytes encodeOne(const ipc::RegistrationInfo& info) {
  const auto bytes = ipc::encode(info);
  return ipc::Bytes::of(std::string(bytes.begin(), bytes.end()));
}

}  // namespace

ServiceWorkers::ServiceWorkers(Host& host, const std::string& directory) : host_(host), store_(directory) {}

ServiceWorkers::~ServiceWorkers() = default;

// ---- Callers ----

// A document is found by its process and number. Number 0 is the top page of a process, so it is a document too; a
// worker is never found here, because its calls come by version (workerCaller).
std::optional<ServiceWorkers::Caller> ServiceWorkers::documentCaller(uint32_t process, uint32_t document) const {
  const auto it = documents_.find({process, document});
  if (it == documents_.end()) return std::nullopt;
  return Caller{process, document, false, 0, it->second.page, it->second.origin};
}

// A worker that names an origin it has no version of is misbehaving: nullopt.
std::optional<ServiceWorkers::Caller> ServiceWorkers::workerCaller(VersionId version) {
  const std::string origin = originOfVersion(version);
  if (origin.empty()) return std::nullopt;
  return Caller{host_.processOf(version), 0, true, version, 0, origin};
}

bool serviceWorkersAllowed(const std::string& url, const std::string& topPageUrl) {
  if (!isSecureContext(url) || !isSecureContext(topPageUrl)) return false;
  const auto u = url::Url::parse(url);
  const auto top = url::Url::parse(topPageUrl);
  return u && top && u->isHttp() && top->isHttp() && u->site() == top->site();
}

// ---- Documents ----

bool ServiceWorkers::addClient(uint32_t process, uint32_t document, const ipc::AddServiceClient& m, Time now) {
  const DocKey key{process, document};
  if (documents_.count(key) || m.url.size() > ipc::kMaxServiceWorkerUrl) return false;
  Document d;
  d.process = process;
  d.document = document;
  d.page = ++nextPage_ == 0 ? ++nextPage_ : nextPage_;
  d.order = nextOrder_++;
  d.isNested = m.isNested;
  d.url = m.url;
  const auto u = url::Url::parse(m.url);
  if (u) d.url = withoutFragment(*u);
  // A document that may not have workers is still answered, so that it does not wait; it has no client record.
  if (u && u->isHttp() && host_.mayHaveWorkers(process, document, m.url)) d.origin = u->origin();
  // The id that its fetch reserved for it, if the document is where the fetch went; otherwise a new one.
  d.client = takeReservation(key, d.origin).value_or(randomUuid());
  if (d.origin.empty()) {
    const ipc::ClientAdded added{document, d.client, {}};
    documents_[key] = std::move(d);
    sendTo(key, added);
    return true;
  }
  ensureRestored(d.origin);
  const PageId page = d.page;
  const std::string url = d.url;
  pages_[page] = key;
  documents_[key] = std::move(d);
  const Actions actions = state_.pageCreated(page, url, now);
  // The answer comes before what the navigation does: its first script or file waits for it.
  ipc::ClientAdded added;
  added.document = document;
  added.id = documents_[key].client;
  added.controller = controllerInfo(page);
  sendTo(key, added);
  return carryOut(actions, now);
}

// Forgets a document, appending what the state does about its page to `out`.
void ServiceWorkers::dropDocument(const DocKey& key, Actions& out, Time now) {
  const auto it = documents_.find(key);
  if (it == documents_.end()) return;
  const PageId page = it->second.page;
  const Actions gone = state_.pageGone(page, now);
  out.insert(out.end(), gone.begin(), gone.end());
  pages_.erase(page);
  documents_.erase(it);
  forgetRequests([&](const Caller& c) { return !c.isWorker && c.process == key.first && c.document == key.second; });
  for (auto w = waiters_.begin(); w != waiters_.end();) {
    w = w->document == key ? waiters_.erase(w) : w + 1;
  }
}

bool ServiceWorkers::removeClient(uint32_t process, uint32_t document, Time now) {
  const DocKey key{process, document};
  if (!documents_.count(key)) return false;
  Actions out;
  dropDocument(key, out, now);
  return carryOut(out, now);
}

void ServiceWorkers::processGone(uint32_t process, Time now) {
  std::vector<DocKey> keys;
  for (const auto& [key, d] : documents_) {
    if (key.first == process) keys.push_back(key);
  }
  std::erase_if(reservations_, [process](const auto& entry) { return entry.first.first == process; });
  Actions out;
  for (const DocKey& key : keys) dropDocument(key, out, now);
  fetches_.processGone(process);
  flushAskers();
  carryOut(out, now);
}

namespace {
constexpr size_t kMaxReservationsPerProcess = 1000;
}

void ServiceWorkers::reserveClient(uint32_t process, uint32_t document, const std::string& origin, const std::string& client) {
  reservations_[DocKey{process, document}] = Reservation{origin, client, ++nextReservation_};
  size_t count = 0;
  for (const auto& [key, r] : reservations_) count += key.first == process;
  // The oldest of the process go, so that a page cannot keep the reservations of a process without end.
  while (count > kMaxReservationsPerProcess) {
    auto oldest = reservations_.end();
    for (auto it = reservations_.begin(); it != reservations_.end(); ++it) {
      if (it->first.first == process && (oldest == reservations_.end() || it->second.order < oldest->second.order)) oldest = it;
    }
    reservations_.erase(oldest);
    --count;
  }
}

std::optional<std::string> ServiceWorkers::takeReservation(const DocKey& key, const std::string& origin) {
  const auto it = reservations_.find(key);
  if (it == reservations_.end()) return std::nullopt;
  Reservation reserved = std::move(it->second);
  reservations_.erase(it);
  if (origin.empty() || reserved.origin != origin) return std::nullopt;
  return reserved.client;
}

std::string ServiceWorkers::clientOf(uint32_t process, const std::string& origin) const {
  const auto it = documents_.find(DocKey{process, 0});
  if (it == documents_.end() || origin.empty() || it->second.origin != origin) return {};
  return it->second.client;
}

bool ServiceWorkers::registerWorker(uint32_t process, uint32_t document, const ipc::RegisterServiceWorker& m, Time now) {
  const auto c = documentCaller(process, document);
  if (!c || m.scope.size() > 1) return false;
  if (c->origin.empty()) {
    refuse(*c, m.request);
    return true;
  }
  std::optional<std::string> scope;
  if (!m.scope.empty()) scope = m.scope[0];
  const ScriptType type = m.isModule ? ScriptType::Module : ScriptType::Classic;
  const RequestId id = track({*c, m.request, true});
  return carryOut(state_.registerWorker(c->page, id, m.url, scope, type, cacheFrom(m.updateViaCache), now), now);
}

bool ServiceWorkers::updateRegistration(uint32_t process, uint32_t document, const ipc::UpdateRegistration& m, Time now) {
  const auto c = documentCaller(process, document);
  return c && updateFrom(*c, m, now);
}

bool ServiceWorkers::updateRegistration(VersionId version, const ipc::UpdateRegistration& m, Time now) {
  const auto c = workerCaller(version);
  return c && updateFrom(*c, m, now);
}

bool ServiceWorkers::updateFrom(const Caller& c, const ipc::UpdateRegistration& m, Time now) {
  if (c.origin.empty()) {
    refuse(c, m.request);
    return true;
  }
  const RequestId id = track({c, m.request, true});
  const Actions actions = c.isWorker ? state_.updateFor(c.origin, id, m.registration, now)
                                     : state_.update(c.page, id, m.registration, now);
  return carryOut(actions, now);
}

bool ServiceWorkers::unregister(uint32_t process, uint32_t document, const ipc::Unregister& m, Time now) {
  const auto c = documentCaller(process, document);
  return c && unregisterFrom(*c, m, now);
}

bool ServiceWorkers::unregister(VersionId version, const ipc::Unregister& m, Time now) {
  const auto c = workerCaller(version);
  return c && unregisterFrom(*c, m, now);
}

bool ServiceWorkers::unregisterFrom(const Caller& c, const ipc::Unregister& m, Time now) {
  if (c.origin.empty()) {
    refuse(c, m.request);
    return true;
  }
  const RequestId id = track({c, m.request, false});
  const Actions actions = c.isWorker ? state_.unregisterFor(c.origin, id, m.registration, now)
                                     : state_.unregister(c.page, id, m.registration, now);
  return carryOut(actions, now);
}

bool ServiceWorkers::getRegistrations(uint32_t process, uint32_t document, const ipc::GetRegistrations& m, Time) {
  const auto c = documentCaller(process, document);
  return c && getRegistrationsFrom(*c, m);
}

bool ServiceWorkers::getRegistrations(VersionId version, const ipc::GetRegistrations& m, Time) {
  const auto c = workerCaller(version);
  return c && getRegistrationsFrom(*c, m);
}

bool ServiceWorkers::getRegistrationsFrom(const Caller& c, const ipc::GetRegistrations& m) {
  if (m.url.size() > 1) return false;
  ipc::ServiceWorkerAnswer answer;
  answer.document = c.document;
  answer.request = m.request;
  if (c.origin.empty()) {
    refuse(c, m.request);
    return true;
  }
  std::vector<ipc::RegistrationInfo> list;
  if (m.url.empty()) {
    for (const RegistrationId id : state_.registrationsOf(c.origin)) list.push_back(registrationInfo(*state_.registration(id)));
  } else {
    if (m.url[0].size() > ipc::kMaxServiceWorkerUrl) return false;
    const auto u = url::Url::parse(m.url[0]);
    if (!u || !u->isHttp()) {
      answer.error = ipc::ServiceWorkerError::Type;
      answer.message = "the URL is not valid";
    } else if (u->origin() != c.origin) {
      answer.error = ipc::ServiceWorkerError::Security;
      answer.message = "the URL is of another origin";
    } else if (const auto id = matchFor(c.origin, withoutFragment(*u))) {
      list.push_back(registrationInfo(*state_.registration(*id)));
    }
  }
  if (answer.error == ipc::ServiceWorkerError::None && !encodeList(list, answer.registrations)) {
    answer.error = ipc::ServiceWorkerError::Abort;
    answer.registrations = {};
  }
  sendAnswer(c, std::move(answer));
  return true;
}

bool ServiceWorkers::waitForReady(uint32_t process, uint32_t document, const ipc::WaitForReady& m, Time) {
  const auto c = documentCaller(process, document);
  if (!c) return false;
  if (c->origin.empty()) {
    refuse(*c, m.request);
    return true;
  }
  const DocKey key{process, document};
  if (tryReady(key, m.request)) return true;
  size_t waiting = 0;
  for (const Waiter& w : waiters_) waiting += w.document == key;
  if (waiting >= kMaxWaitersPerDocument) return false;
  waiters_.push_back({key, m.request});
  return true;
}

bool ServiceWorkers::postToServiceWorker(uint32_t process, uint32_t document, ipc::PostToServiceWorker m, Time now) {
  const auto c = documentCaller(process, document);
  return c && postFrom(*c, m, now);
}

bool ServiceWorkers::postToServiceWorker(VersionId version, ipc::PostToServiceWorker m, Time now) {
  const auto c = workerCaller(version);
  return c && postFrom(*c, m, now);
}

// A message to a version: it waits until the version runs, and its ports are the sender's until then.
bool ServiceWorkers::postFrom(const Caller& c, ipc::PostToServiceWorker& m, Time now) {
  if (m.ports.size() > ipc::kMaxPortsInMessage || !ipc::fits(m.message, ipc::kMaxServiceWorkerMessage)) return false;
  // A message that goes nowhere closes its ports; that is not an error for the sender.
  const auto drop = [&]() {
    if (!host_.holdPorts(c.process, m.ports)) return false;
    host_.dropPorts(c.process, m.ports);
    return true;
  };
  if (c.origin.empty()) return drop();
  const Version* v = state_.version(m.worker);
  const Registration* r = v ? state_.registration(v->registration) : nullptr;
  // A version that is gone (redundant, still held by pages) drops the message; another origin's version is an error.
  if (!r) return drop();
  if (r->origin != c.origin) return false;
  const auto queued = waiting_.find(m.worker);
  const size_t messages = queued == waiting_.end() ? 0 : queued->second.messages;
  const size_t bytes = queued == waiting_.end() ? 0 : queued->second.bytes;
  if (messages >= kMaxWaitingMessages || bytes + sizeOf(m.message) > kMaxWaitingBytes) return drop();
  Pending p;
  p.kind = ipc::ServiceWorkerEventKind::Message;
  p.version = m.worker;
  p.process = c.process;
  p.fromWorker = c.isWorker;
  if (c.isWorker) {
    const auto info = versionInfo(c.version);
    if (!info) return false;
    p.worker = *info;
  } else {
    const auto d = documents_.find({c.process, c.document});
    if (d == documents_.end()) return false;
    p.client = clientInfo(d->second);
  }
  if (!host_.holdPorts(c.process, m.ports)) return false;
  p.size = sizeOf(m.message);
  p.message = std::move(m.message);
  p.ports = m.ports;
  const uint32_t event = nextEvent();
  events_[event] = std::move(p);
  addWaiting(m.worker, events_[event].size);
  return carryOut(state_.post(m.worker, event, true, now), now);
}

// ---- Workers ----

bool ServiceWorkers::serviceWorkerReady(VersionId version, bool hasFetch, Time now) {
  // Only the first run of a version, while it installs, tells whether it listens for fetch: the caller checks nothing more.
  state_.setHasFetch(version, hasFetch);
  return carryOut(state_.workerReady(version, now), now);
}

bool ServiceWorkers::serviceWorkerEventDone(VersionId version, const ipc::ServiceWorkerEventDone& m, Time now) {
  const auto it = events_.find(m.event);
  if (it == events_.end() || it->second.version != version || !it->second.sent) return false;
  const ipc::ServiceWorkerEventKind kind = it->second.kind;
  events_.erase(it);
  // A fetch event is over with its answer and end; it is answered as a failure if it has neither.
  if (fetches_.isOpen(m.event)) {
    fetches_.eventDone(version, m.event);
    flushAskers();
  }
  switch (kind) {
    case ipc::ServiceWorkerEventKind::Install: return carryOut(state_.installFinished(version, m.isOk, now), now);
    case ipc::ServiceWorkerEventKind::Activate: return carryOut(state_.activateFinished(version, now), now);
    case ipc::ServiceWorkerEventKind::Message: return carryOut(state_.eventFinished(version, m.event, now), now);
  }
  return false;
}

// A script that importScripts() loaded while the version installs. A failure ends the install, not the worker.
bool ServiceWorkers::keepImport(VersionId version, ipc::KeepImport m, Time now) {
  const Version* v = state_.version(version);
  if (!v || v->state != WorkerState::Installing || m.url.size() > ipc::kMaxServiceWorkerUrl) return false;
  for (const Import& i : v->script.imports) {
    if (i.url == m.url) return true;  // known: the file kept is the one that counts
  }
  const std::string origin = originOfVersion(version);
  const auto failInstall = [&]() { return carryOut(state_.installFinished(version, false, now), now); };
  if (!ipc::fits(m.source, ipc::kMaxServiceWorkerScript)) return failInstall();
  const auto body = m.source.take(ipc::kMaxServiceWorkerScript);
  if (!body) return failInstall();
  const std::string file = store_.writeBody(origin, *body);
  if (file.empty()) return failInstall();
  if (!state_.importScripts(version, m.url, file, body->size())) {
    store_.removeFiles(origin, {file});
    return failInstall();
  }
  return true;
}

bool ServiceWorkers::skipWaiting(VersionId version, const ipc::SkipWaiting& m, Time now) {
  const bool ok = carryOut(state_.skipWaiting(version, now), now);
  ipc::ServiceWorkerAnswer answer;
  answer.document = 0;  // a worker
  answer.request = m.request;
  host_.toWorker(version, std::move(answer));
  return ok;
}

bool ServiceWorkers::claimClients(VersionId version, const ipc::ClaimClients& m, Time now) {
  const Caller to{host_.processOf(version), 0, true, version, 0, originOfVersion(version)};
  return carryOut(state_.claim(version, track({to, m.request, false}), now), now);
}

// Clients of the origin: with an id, that one; otherwise the ones the version controls, or all of them. The
// focused come first, then the visible ones, then the rest in the order they were added.
bool ServiceWorkers::findClients(VersionId version, const ipc::FindClients& m, Time) {
  if (m.id.size() > 1) return false;
  const std::string origin = originOfVersion(version);
  struct Found {
    ipc::ClientInfo info;
    uint64_t order = 0;
  };
  std::vector<Found> found;
  for (const auto& [key, d] : documents_) {
    if (origin.empty() || d.origin != origin) continue;
    if (!m.id.empty()) {
      if (m.id[0] != d.client) continue;
    } else if (!m.withUncontrolled && state_.controller(d.page) != std::optional<VersionId>(version)) {
      continue;
    }
    found.push_back({clientInfo(d), d.order});
  }
  std::stable_sort(found.begin(), found.end(), [](const Found& a, const Found& b) {
    if (a.info.isFocused != b.info.isFocused) return a.info.isFocused;
    if (a.info.isVisible != b.info.isVisible) return a.info.isVisible;
    return a.order < b.order;
  });
  std::vector<ipc::ClientInfo> list;
  for (const Found& f : found) list.push_back(f.info);
  ipc::ClientsFound out;
  out.request = m.request;
  while (!encodeList(list, out.clients) && !list.empty()) list.pop_back();
  host_.toWorker(version, std::move(out));
  return true;
}

bool ServiceWorkers::postToClient(VersionId version, ipc::PostToClient m, Time) {
  const auto c = workerCaller(version);
  if (!c || m.ports.size() > ipc::kMaxPortsInMessage || !ipc::fits(m.message, ipc::kMaxServiceWorkerMessage)) return false;
  if (!host_.holdPorts(c->process, m.ports)) return false;
  const auto info = versionInfo(version);
  const DocKey* target = nullptr;
  for (const auto& [key, d] : documents_) {
    if (!d.origin.empty() && d.origin == c->origin && d.client == m.client) {
      target = &key;
      break;
    }
  }
  // The client is gone, or of another origin: the message is dropped, as a port of a closed page is.
  if (!target || !info) {
    host_.dropPorts(c->process, m.ports);
    return true;
  }
  ipc::MessageFromServiceWorker message;
  message.document = target->second;
  message.source = {*info};
  message.message = std::move(m.message);
  message.ports = host_.passPorts(c->process, m.ports, target->first);
  sendTo(*target, std::move(message));
  return true;
}

bool ServiceWorkers::workerGone(VersionId version, Time now) {
  const Version* v = state_.version(version);
  // A process that never said it was ready failed to start; the state counts that.
  const bool failedToStart = v && !v->running && v->startingAt;
  running_.erase(version);
  forgetLifecycle(version);
  forgetRequests([&](const Caller& c) { return c.isWorker && c.version == version; });
  fetches_.versionGone(version);
  flushAskers();
  return carryOut(failedToStart ? state_.workerFailedToStart(version, now) : state_.workerEnded(version, now), now);
}

// ---- Fetch events ----

namespace {

// The fetch event of a request, without its number: the head is passed on as it was encoded.
bool headFits(const ipc::Bytes& head) { return ipc::fits(head, ipc::kMaxServiceFetchHead); }

}  // namespace

void ServiceWorkers::Askers::toAsker(FetchAsker asker, ServiceFetches::ToAsker message) {
  owner_.outbox_.emplace_back(asker, std::move(message));
}

void ServiceWorkers::Askers::toWorker(VersionId version, ServiceFetches::ToWorker message) {
  owner_.host_.toWorker(version, std::visit([](auto&& m) { return ipc::BrowserToRenderer(std::move(m)); }, std::move(message)));
}

void ServiceWorkers::flushAskers() {
  if (flushing_) return;  // the outermost call goes on with what the receivers queue
  flushing_ = true;
  while (!outbox_.empty()) {
    auto [asker, message] = std::move(outbox_.front());
    outbox_.pop_front();
    if (asker.process != 0) {
      host_.toProcess(asker.process, std::visit([](auto&& m) { return ipc::BrowserToRenderer(std::move(m)); }, std::move(message)));
    } else if (const auto it = tabAskers_.find(asker.request); it != tabAskers_.end()) {
      // Copied: the receiver may remove itself.
      const auto receive = it->second;
      receive(std::move(message));
    }
  }
  flushing_ = false;
}

// A page's request that no worker answers goes to the network, as an answer it can see.
void ServiceWorkers::answerNetwork(uint32_t process, uint32_t request) {
  ipc::ServiceFetchAnswer answer;
  answer.number = request;
  answer.result = ipc::ServiceFetchResult::Network;
  host_.toProcess(process, std::move(answer));
}

bool ServiceWorkers::startFetch(uint32_t process, uint32_t document, ipc::StartServiceFetch m, Time now) {
  const FetchAsker asker{process, m.request};
  if (m.url.size() > ipc::kMaxServiceFetchUrl || m.body.size() > 1 || !fetches_.mayOpen(asker) || !headFits(m.head)) return false;
  const auto u = url::Url::parse(m.url);
  if (!u || !u->isHttp()) return false;
  const auto key = DocKey{process, document};
  const auto d = documents_.find(key);
  // Only a client may ask, and a frame only where its tab may have workers. Anything else is the network's.
  const bool isClient = d != documents_.end() && !d->second.origin.empty();
  std::optional<VersionId> version;
  if (m.frame == 0) {
    if (isClient) version = state_.controller(d->second.page);
  } else if (isClient && host_.mayHaveWorkers(process, document, m.url)) {
    // A frame has no controller yet: its registration is the one that matches its address.
    ensureRestored(u->origin());
    if (const auto id = matchFor(u->origin(), m.url)) {
      const Registration* r = state_.registration(*id);
      if (r) version = r->active;
    }
  }
  const Version* v = version ? state_.version(*version) : nullptr;
  if (!v || !v->script.hasFetch || (v->state != WorkerState::Activating && v->state != WorkerState::Activated)) {
    answerNetwork(process, m.request);
    return true;
  }
  const uint32_t event = nextEvent();
  ipc::ServiceWorkerFetch fetch;
  fetch.event = event;
  fetch.url = m.url;
  fetch.head = std::move(m.head);
  fetch.body = std::move(m.body);
  // A subresource is for its document; a frame's document is new, and its id is reserved for it.
  if (m.frame == 0) {
    fetch.client = d->second.client;
  } else {
    fetch.resultingClient = randomUuid();
    reserveClient(process, m.frame, u->origin(), fetch.resultingClient);
  }
  Pending p;
  p.kind = ipc::ServiceWorkerEventKind::Message;
  p.version = *version;
  p.process = process;
  p.size = sizeOf(fetch.head) + m.url.size();
  p.fetch = std::move(fetch);
  const bool hasBody = !p.fetch->body.empty();
  const VersionId target = *version;
  events_[event] = std::move(p);
  fetches_.open(asker, target, event, false, hasBody);
  addWaiting(target, events_[event].size);
  const bool ok = carryOut(state_.post(target, event, false, now), now);
  flushAskers();
  return ok;
}

bool ServiceWorkers::cancelFetch(uint32_t process, uint32_t request) {
  fetches_.cancel({process, request});
  flushAskers();
  return true;
}

bool ServiceWorkers::fetchPieceUsed(uint32_t process, const ipc::ServiceFetchUsed& m) {
  const bool ok = fetches_.fromAsker({process, m.request}, m);
  flushAskers();
  return ok;
}

void ServiceWorkers::declineFetch(uint32_t process, uint32_t request) { answerNetwork(process, request); }

bool ServiceWorkers::startNavigationFetch(uint32_t tab, const std::string& url, const ipc::ServiceFetchHead& head,
                                          std::vector<ipc::RequestBody> body, std::optional<uint32_t> replacedProcess,
                                          std::string& resultingClient, Time now) {
  resultingClient = randomUuid();
  const auto u = url::Url::parse(url);
  if (!u || !serviceWorkersAllowed(url, url) || url.size() > ipc::kMaxServiceFetchUrl || body.size() > 1) return false;
  const FetchAsker asker{0, tab};
  if (!fetches_.mayOpen(asker) || !tabAskers_.count(tab)) return false;
  ensureRestored(u->origin());
  const auto id = matchFor(u->origin(), url);
  const Registration* r = id ? state_.registration(*id) : nullptr;
  const Version* v = r && r->active ? state_.version(*r->active) : nullptr;
  if (!v || !v->script.hasFetch || (v->state != WorkerState::Activating && v->state != WorkerState::Activated)) return false;
  const std::string encoded = [&] {
    const auto bytes = ipc::encode(head);
    return std::string(bytes.begin(), bytes.end());
  }();
  ipc::Bytes encodedHead = ipc::Bytes::of(encoded);
  if (!headFits(encodedHead)) return false;
  const VersionId version = *r->active;
  const uint32_t event = nextEvent();
  ipc::ServiceWorkerFetch fetch;
  fetch.event = event;
  fetch.url = url;
  fetch.head = std::move(encodedHead);
  fetch.body = std::move(body);
  fetch.resultingClient = resultingClient;
  fetch.replacedClient = replacedProcess ? clientOf(*replacedProcess, u->origin()) : std::string();
  Pending p;
  p.kind = ipc::ServiceWorkerEventKind::Message;
  p.version = version;
  p.size = sizeOf(fetch.head) + url.size();
  const bool hasBody = !fetch.body.empty();
  p.fetch = std::move(fetch);
  events_[event] = std::move(p);
  fetches_.open(asker, version, event, true, hasBody);
  addWaiting(version, events_[event].size);
  // The event is made whatever the state says: a receiver may already have been answered, and the tab must not load
  // the navigation again.
  carryOut(state_.post(version, event, false, now), now);
  flushAskers();
  return true;
}

void ServiceWorkers::addTabAsker(uint32_t tab, std::function<void(ServiceFetches::ToAsker)> receive) {
  tabAskers_[tab] = std::move(receive);
}

void ServiceWorkers::removeTabAsker(uint32_t tab) {
  fetches_.cancel({0, tab});
  tabAskers_.erase(tab);
  flushAskers();
}

void ServiceWorkers::endTabAsker(uint32_t tab) { tabAskers_.erase(tab); }

bool ServiceWorkers::tabPieceUsed(uint32_t tab) {
  const bool ok = fetches_.fromAsker({0, tab}, ipc::ServiceFetchUsed{tab});
  flushAskers();
  return ok;
}

bool ServiceWorkers::fetchAnswer(VersionId version, ipc::ServiceFetchAnswer m, Time) {
  const bool ok = fetches_.fromWorker(version, std::move(m));
  flushAskers();
  return ok;
}

bool ServiceWorkers::fetchData(VersionId version, ipc::ServiceFetchData m, Time) {
  const bool ok = fetches_.fromWorker(version, std::move(m));
  flushAskers();
  return ok;
}

bool ServiceWorkers::fetchEnd(VersionId version, const ipc::ServiceFetchEnd& m, Time) {
  const bool ok = fetches_.fromWorker(version, m);
  flushAskers();
  return ok;
}

// ---- Host answers and timers ----

std::string ServiceWorkers::storeBody(const std::string& origin, std::string_view body) {
  return store_.writeBody(origin, body);
}

std::optional<Script> ServiceWorkers::newestScript(RegistrationId registration) const {
  const Registration* r = state_.registration(registration);
  if (!r) return std::nullopt;
  const std::optional<VersionId> newest = r->waiting ? r->waiting : r->active;
  const Version* version = newest ? state_.version(*newest) : nullptr;
  if (!version) return std::nullopt;
  return version->script;
}

std::optional<std::string> ServiceWorkers::readBody(const std::string& origin, const std::string& file) {
  return store_.readBody(origin, file);
}

void ServiceWorkers::fetched(JobId job, const ScriptResponse& response, Time now) {
  const auto it = fetching_.find(job);
  if (it == fetching_.end()) return;
  const std::string origin = it->second;
  fetching_.erase(it);
  const Actions actions = state_.scriptFetched(job, response, now);
  // The state answers every job it still has with something; nothing back means the job was dropped (its origin
  // was cleared), so the body it was given is not used by anyone.
  if (actions.empty() && !response.file.empty()) store_.removeFiles(origin, {response.file});
  carryOut(actions, now);
}

void ServiceWorkers::timePasses(Time now) {
  fetches_.timePasses(now);
  flushAskers();
  carryOut(state_.timePasses(now), now);
}

std::optional<int64_t> ServiceWorkers::nextTimer() const {
  const auto state = state_.nextTimer();
  const auto fetch = fetches_.nextTimer();
  if (!fetch) return state;
  return state ? std::min(*state, *fetch) : fetch;
}

void ServiceWorkers::clear(const std::string& origin, Time now) {
  carryOut(state_.clear(origin), now);
  store_.clear(origin);
}

void ServiceWorkers::clearAll(Time now) {
  carryOut(state_.clear(), now);
  store_.clear();
}

void ServiceWorkers::restore(const std::string& origin, [[maybe_unused]] Time now) { ensureRestored(origin); }

// ---- Carrying out the actions ----

// The Actions are queued, and the outermost call drains the queue in order. A call made by a Host while the queue
// drains only adds to it. The result is false if the state ended the page of the call.
bool ServiceWorkers::carryOut(const Actions& actions, Time now) {
  bool ok = true;
  for (const Action& action : actions) {
    if (std::holds_alternative<EndPage>(action)) ok = false;
  }
  queue_.push_back(actions);
  if (draining_) return ok;
  draining_ = true;
  while (!queue_.empty()) {
    const Actions batch = std::move(queue_.front());
    queue_.pop_front();
    // A failed save keeps the files of the change it belongs to: the record that is kept may still name them.
    bool keepFiles = false;
    for (const Action& action : batch) carry(action, now, keepFiles);
  }
  answerReady();
  draining_ = false;
  return ok;
}

void ServiceWorkers::carry(const Action& action, Time now, bool& keepFiles) {
  std::visit(
      [&](const auto& a) {
        using T = std::decay_t<decltype(a)>;
        if constexpr (std::is_same_v<T, FetchScript>) {
          fetchScript(a);
        } else if constexpr (std::is_same_v<T, StartWorker>) {
          startWorker(a, now);
        } else if constexpr (std::is_same_v<T, SendEvent>) {
          sendEvent(a, now);
        } else if constexpr (std::is_same_v<T, EndWorker>) {
          endWorker(a);
        } else if constexpr (std::is_same_v<T, EventFailed>) {
          eventFailed(a);
        } else if constexpr (std::is_same_v<T, RegistrationChanged>) {
          registrationChanged(a);
        } else if constexpr (std::is_same_v<T, ControllerChanged>) {
          controllerChanged(a);
        } else if constexpr (std::is_same_v<T, Resolve>) {
          resolve(a);
        } else if constexpr (std::is_same_v<T, Save>) {
          if (!save(a)) keepFiles = true;
        } else if constexpr (std::is_same_v<T, Remove>) {
          remove(a);
        } else if constexpr (std::is_same_v<T, RemoveFiles>) {
          if (!keepFiles) store_.removeFiles(a.origin, a.files);
        }
        // EndPage: the caller's result says so; nothing to carry out.
      },
      action);
}

void ServiceWorkers::fetchScript(const FetchScript& f) {
  const auto u = url::Url::parse(f.url);
  const std::string origin = u ? u->origin() : std::string();
  fetching_[f.job] = origin;
  host_.fetchScript(f.job, origin, f.url, f.type, f.registration, f.bypassCache, f.bypassCacheForImports);
}

// The start message is built from the store and the state. A body that cannot be read fails the start.
void ServiceWorkers::startWorker(const StartWorker& s, Time now) {
  ipc::StartServiceWorker message;
  std::vector<ipc::StoredImport> imports;
  if (!startMessage(s.version, message, imports)) {
    carryOut(state_.workerFailedToStart(s.version, now), now);
    return;
  }
  running_[s.version] = originOfVersion(s.version);
  host_.startWorker(s.version, std::move(message), std::move(imports));
}

bool ServiceWorkers::startMessage(VersionId version, ipc::StartServiceWorker& message, std::vector<ipc::StoredImport>& imports) {
  const Version* v = state_.version(version);
  const Registration* r = v ? state_.registration(v->registration) : nullptr;
  if (!v || !r) return false;
  auto source = store_.readBody(r->origin, v->script.file);
  if (!source) return false;
  for (const Import& i : v->script.imports) {
    auto body = store_.readBody(r->origin, i.file);
    if (!body) return false;
    ipc::StoredImport stored;
    stored.url = i.url;
    stored.source = ipc::Bytes::of(std::move(*body));
    imports.push_back(std::move(stored));
  }
  message.url = v->script.url;
  message.isModule = v->script.type == ScriptType::Module;
  message.worker = version;
  message.registration = encodeOne(registrationInfo(*r));
  message.source = ipc::Bytes::of(std::move(*source));
  message.mimeType = essenceOf(v->script.mimeType);
  message.policy = ipc::Bytes::of(v->script.csp);
  message.referrerPolicy = ipc::Bytes::of(v->script.referrerPolicy);
  message.importCount = static_cast<uint32_t>(imports.size());
  return true;
}

void ServiceWorkers::sendEvent(const SendEvent& s, Time now) {
  ipc::ServiceWorkerEvent event;
  if (s.kind == EventKind::Other) {
    // A message: its body was kept by postFrom. The host gets the event with its body and its ports as they are
    // numbered in the worker's process.
    const auto it = events_.find(s.eventId);
    if (it == events_.end() || it->second.version != s.version || it->second.sent) return;
    Pending& p = it->second;
    p.sent = true;
    removeWaiting(s.version, p.size);
    // A fetch event goes as it was made; the fetch waits for its answer from the sending of the event on.
    if (p.fetch) {
      host_.toWorker(s.version, ipc::BrowserToRenderer(std::move(*p.fetch)));
      p.fetch.reset();
      fetches_.sent(s.eventId, now);
      flushAskers();
      return;
    }
    event.event = s.eventId;
    event.kind = ipc::ServiceWorkerEventKind::Message;
    event.message = std::move(p.message);
    event.ports = host_.passPorts(p.process, p.ports, host_.processOf(s.version));
    if (p.fromWorker) {
      event.worker.push_back(p.worker);
    } else {
      event.client.push_back(p.client);
    }
    host_.toWorker(s.version, std::move(event));
    return;
  }
  // The lifecycle events get their own numbers: the worker answers with them.
  Pending p;
  p.kind = s.kind == EventKind::Install ? ipc::ServiceWorkerEventKind::Install : ipc::ServiceWorkerEventKind::Activate;
  p.version = s.version;
  p.sent = true;
  event.event = nextEvent();
  event.kind = p.kind;
  events_[event.event] = std::move(p);
  host_.toWorker(s.version, std::move(event));
}

void ServiceWorkers::endWorker(const EndWorker& e) {
  running_.erase(e.version);
  forgetLifecycle(e.version);
  // The worker is stopped: its fetches are answered, as no EventDone comes.
  fetches_.versionGone(e.version);
  flushAskers();
  host_.endWorker(e.version);
}

// An event that did not run: its ports are closed, unless they were passed on already.
void ServiceWorkers::eventFailed(const EventFailed& f) {
  const auto it = events_.find(f.eventId);
  if (it == events_.end() || it->second.version != f.version) return;
  if (!it->second.sent) {
    removeWaiting(f.version, it->second.size);
    host_.dropPorts(it->second.process, it->second.ports);
  }
  events_.erase(it);
  // A fetch that will not run is answered as a failure of the worker.
  fetches_.refused(f.eventId);
  flushAskers();
}

// Once to each process that has a document of the origin, and once to each running worker of it. A registration
// that is still in the state is described, even if it is unregistered, so that the pages that hold it keep it.
void ServiceWorkers::registrationChanged(const RegistrationChanged& c) {
  // Each receiver gets its own message: the info may be in shared memory, which cannot be copied.
  const auto message = [&] {
    ipc::RegistrationChanged m;
    m.registration = c.registration;
    if (c.view) m.info = encodeOne(registrationInfoOf(*c.view));
    return m;
  };
  std::set<uint32_t> processes;
  for (const auto& [key, d] : documents_) {
    if (!d.origin.empty() && d.origin == c.origin) processes.insert(key.first);
  }
  for (const uint32_t process : processes) host_.toProcess(process, message());
  for (const auto& [version, origin] : running_) {
    if (origin == c.origin) host_.toWorker(version, message());
  }
}

void ServiceWorkers::controllerChanged(const ControllerChanged& c) {
  const auto it = pages_.find(c.page);
  if (it == pages_.end()) return;
  ipc::ControllerChanged message;
  message.document = it->second.second;
  if (c.controller) {
    if (const auto info = versionInfo(*c.controller)) message.controller.push_back(*info);
  }
  sendTo(it->second, std::move(message));
}

void ServiceWorkers::resolve(const Resolve& r) {
  const auto it = requests_.find(r.request);
  if (it == requests_.end()) return;
  const Reply reply = it->second;
  requests_.erase(it);
  ipc::ServiceWorkerAnswer answer;
  answer.document = reply.to.document;  // the one that asked, which the request was tracked with
  answer.request = reply.request;
  answer.error = errorOf(r.error);
  answer.message = r.message;
  answer.value = r.value;
  if (r.error == ErrorType::None && reply.withRegistration) {
    const Registration* reg = state_.registration(r.registration);
    if (reg && !reg->unregistered) {
      if (!encodeList(std::vector<ipc::RegistrationInfo>{registrationInfo(*reg)}, answer.registrations)) {
        answer.error = ipc::ServiceWorkerError::Abort;
      }
    }
  }
  sendAnswer(reply.to, std::move(answer));
}

// Writes the record. False if it cannot be written; the caller keeps the files it would have removed.
bool ServiceWorkers::save(const Save& s) {
  const Registration* r = state_.registration(s.registration);
  const auto p = state_.persisted(s.registration);
  if (!r || !p || store_.save(r->origin, *p)) return true;
  TWB_LOG(Error) << "a service worker registration could not be saved; its old files are kept";
  return false;
}

void ServiceWorkers::remove(const Remove& r) {
  store_.erase(r.origin, r.key);
  store_.removeFiles(r.origin, r.files);
}

// ---- Helpers ----

void ServiceWorkers::sendTo(const DocKey& key, ipc::BrowserToRenderer message) {
  if (documents_.count(key)) host_.toDocument(key.first, key.second, std::move(message));
}

// The answer goes to a document, or to a worker while it runs.
void ServiceWorkers::sendAnswer(const Caller& to, ipc::BrowserToRenderer message) {
  if (to.isWorker) {
    if (running_.count(to.version)) host_.toWorker(to.version, std::move(message));
    return;
  }
  sendTo({to.process, to.document}, std::move(message));
}

// A document that may not have workers gets an answer, and no other one.
void ServiceWorkers::refuse(const Caller& to, uint32_t request) {
  ipc::ServiceWorkerAnswer answer;
  answer.document = to.document;
  answer.request = request;
  answer.error = ipc::ServiceWorkerError::Security;
  answer.message = "service workers are not available to this document";
  sendAnswer(to, std::move(answer));
}

uint32_t ServiceWorkers::track(Reply reply) {
  const RequestId id = nextRequest();
  requests_[id] = std::move(reply);
  return id;
}

void ServiceWorkers::forgetRequests(const std::function<bool(const Caller&)>& isOf) {
  for (auto it = requests_.begin(); it != requests_.end();) {
    it = isOf(it->second.to) ? requests_.erase(it) : std::next(it);
  }
}

// The events of a version that the state does not report one by one: they are gone with it.
void ServiceWorkers::forgetLifecycle(VersionId version) {
  for (auto it = events_.begin(); it != events_.end();) {
    const bool lifecycle = it->second.kind != ipc::ServiceWorkerEventKind::Message;
    it = it->second.version == version && lifecycle ? events_.erase(it) : std::next(it);
  }
}

void ServiceWorkers::ensureRestored(const std::string& origin) {
  if (restored_.insert(origin).second) state_.restore(origin, store_.load(origin));
}

// Answers the WaitForReady calls that a registration of their document now satisfies.
void ServiceWorkers::answerReady() {
  for (auto w = waiters_.begin(); w != waiters_.end();) {
    if (!documents_.count(w->document) || tryReady(w->document, w->request)) {
      w = waiters_.erase(w);
    } else {
      ++w;
    }
  }
}

bool ServiceWorkers::tryReady(const DocKey& key, uint32_t request) {
  const Document& d = documents_.at(key);
  const auto id = matchFor(d.origin, d.url);
  const Registration* r = id ? state_.registration(*id) : nullptr;
  if (!r || !r->active) return false;
  ipc::ServiceWorkerAnswer answer;
  answer.document = key.second;
  answer.request = request;
  if (!encodeList(std::vector<ipc::RegistrationInfo>{registrationInfo(*r)}, answer.registrations)) {
    answer.error = ipc::ServiceWorkerError::Abort;
  }
  sendTo(key, std::move(answer));
  return true;
}

// The registration whose scope is the longest prefix of the URL.
std::optional<RegistrationId> ServiceWorkers::matchFor(const std::string& origin, const std::string& url) const {
  std::optional<RegistrationId> best;
  size_t length = 0;
  if (origin.empty()) return best;
  for (const RegistrationId id : state_.registrationsOf(origin)) {
    const Registration* r = state_.registration(id);
    if (!r || !url.starts_with(r->scope) || (best && r->scope.size() <= length)) continue;
    best = id;
    length = r->scope.size();
  }
  return best;
}

std::string ServiceWorkers::originOfVersion(VersionId version) const {
  const Version* v = state_.version(version);
  const Registration* r = v ? state_.registration(v->registration) : nullptr;
  return r ? r->origin : std::string();
}

void ServiceWorkers::addWaiting(VersionId version, size_t bytes) {
  Waiting& w = waiting_[version];
  w.messages += 1;
  w.bytes += bytes;
}

void ServiceWorkers::removeWaiting(VersionId version, size_t bytes) {
  const auto it = waiting_.find(version);
  if (it == waiting_.end()) return;
  it->second.messages = it->second.messages > 0 ? it->second.messages - 1 : 0;
  it->second.bytes = bytes >= it->second.bytes ? 0 : it->second.bytes - bytes;
  if (it->second.messages == 0 && it->second.bytes == 0) waiting_.erase(it);
}

std::optional<ipc::ServiceWorkerInfo> ServiceWorkers::versionInfo(VersionId version) const {
  const Version* v = state_.version(version);
  const auto stage = v ? stageOf(v->state) : std::nullopt;
  if (!stage) return std::nullopt;
  ipc::ServiceWorkerInfo info;
  info.id = version;
  info.registration = v->registration;
  info.stage = *stage;
  info.url = v->script.url;
  info.hasFetch = v->script.hasFetch;
  return info;
}

std::vector<ipc::ServiceWorkerInfo> ServiceWorkers::controllerInfo(PageId page) const {
  std::vector<ipc::ServiceWorkerInfo> out;
  const auto controller = state_.controller(page);
  if (controller) {
    if (const auto info = versionInfo(*controller)) out.push_back(*info);
  }
  return out;
}

ipc::RegistrationInfo ServiceWorkers::registrationInfo(const Registration& r) const {
  ipc::RegistrationInfo info;
  info.id = r.id;
  info.scope = r.scope;
  info.updateViaCache = cacheOf(r.updateViaCache);
  if (r.installing) {
    if (const auto v = versionInfo(*r.installing)) info.installing.push_back(*v);
  }
  if (r.waiting) {
    if (const auto v = versionInfo(*r.waiting)) info.waiting.push_back(*v);
  }
  if (r.active) {
    if (const auto v = versionInfo(*r.active)) info.active.push_back(*v);
  }
  return info;
}

// The registration as it was at its change (see RegistrationSnapshot): the stages are those of that time.
ipc::RegistrationInfo ServiceWorkers::registrationInfoOf(const RegistrationSnapshot& view) const {
  const auto describe = [](const std::optional<VersionSnapshot>& v, std::vector<ipc::ServiceWorkerInfo>& out) {
    if (!v) return;
    const auto stage = stageOf(v->state);
    if (!stage) return;
    out.push_back(ipc::ServiceWorkerInfo{.id = v->id, .registration = v->registration, .stage = *stage, .url = v->url});
  };
  ipc::RegistrationInfo info;
  info.id = view.id;
  info.scope = view.scope;
  info.updateViaCache = cacheOf(view.updateViaCache);
  describe(view.installing, info.installing);
  describe(view.waiting, info.waiting);
  describe(view.active, info.active);
  return info;
}

// Whether the document is visible or focused comes from the Host, when the client is described.
ipc::ClientInfo ServiceWorkers::clientInfo(const Document& d) const {
  ipc::ClientInfo info;
  info.id = d.client;
  info.url = d.url;
  info.kind = ipc::ClientKind::Window;
  info.isNested = d.isNested;
  host_.clientState(d.process, d.document, info.isVisible, info.isFocused);
  return info;
}

// Never 0: a number of zero is what the contract uses for "none".
uint32_t ServiceWorkers::nextRequest() {
  if (++nextRequest_ == 0) ++nextRequest_;
  return nextRequest_;
}

uint32_t ServiceWorkers::nextEvent() {
  // The numbers come back after 2^32 events; a number that is still in use is skipped, and 0 is never one.
  do {
    ++nextEvent_;
  } while (nextEvent_ == 0 || events_.count(nextEvent_));
  return nextEvent_;
}

}  // namespace twb::browser
