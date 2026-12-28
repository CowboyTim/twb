#include "browser/service_worker_hosts.h"

#include <memory>
#include <type_traits>
#include <utility>
#include <variant>

#include "browser/browser.h"
#include "browser/service_worker_fetcher.h"
#include "browser/service_worker_state.h"
#include "browser/settings.h"
#include "browser/tab.h"
#include "url/url.h"

namespace twb::browser {
namespace {

using namespace ipc;

// What a start keeps while it waits: its bytes, which are moved in and are kept as they are.
size_t sizeOf(const Bytes& b) { return b.small.size() + (b.large.empty() ? 0 : b.large[0].size); }

}  // namespace

ServiceWorkerHosts::ServiceWorkerHosts(Browser& browser, WorkerProcesses& processes) : browser_(browser), processes_(processes) {}

void ServiceWorkerHosts::bind(ServiceWorkers& workers, ServiceWorkerFetcher& fetcher, std::function<void()> changed) {
  workers_ = &workers;
  fetcher_ = &fetcher;
  changed_ = std::move(changed);
}

void ServiceWorkerHosts::fetchScript(JobId job, const std::string& origin, const std::string& url, ScriptType type,
                                     RegistrationId registration, bool bypassCache, bool bypassCacheForImports) {
  if (fetcher_) fetcher_->start(job, origin, url, type, registration, bypassCache, bypassCacheForImports, currentTime());
}

void ServiceWorkerHosts::startWorker(VersionId version, StartServiceWorker message, std::vector<StoredImport> imports) {
  // Numbered first: a report about any earlier run of the version is stale from now on, however long it waits.
  const uint64_t number = starts_.begin(version);
  // Workers run only while scripts do: none starts while they are off.
  if (imports.size() > kMaxServiceWorkerImports || !runsScripts()) return reportGone(version, number);
  size_t bytes = sizeOf(message.registration) + sizeOf(message.source) + sizeOf(message.policy) + sizeOf(message.referrerPolicy);
  for (const StoredImport& import : imports) bytes += sizeOf(import.source);
  Start start;
  start.number = number;
  start.message = std::move(message);
  start.imports = std::move(imports);
  // In order: a start that comes while others wait waits behind them.
  if (!waiting_.push(version, std::move(start), bytes)) return reportGone(version, number);
  startWaiting();
}

void ServiceWorkerHosts::startWaiting() {
  while (running_.size() < kMaxServiceWorkerHosts) {
    auto next = waiting_.pop();
    if (!next) return;
    launch(next->version, next->value.number, std::move(next->value.message), std::move(next->value.imports));
  }
}

void ServiceWorkerHosts::launch(VersionId version, uint64_t number, StartServiceWorker message,
                                std::vector<StoredImport> imports) {
  const auto script = url::Url::parse(message.url);
  if (!script || !script->isHttp()) return reportGone(version, number);
  // A worker is of the origin of its script, and its network client is for that origin, as the page of a host is.
  WorkerProcesses::Identity identity;
  identity.origin = script->origin();
  identity.url = message.url;
  identity.pageUrl = identity.origin + "/";
  identity.isModule = message.isModule;
  identity.credentials = static_cast<uint8_t>(Credentials::SameOrigin);
  // A version that starts again has its old process ended, so that only one of them is its process.
  if (const uint32_t old = running_.forgetVersion(version)) processes_.endProcess(old, false);
  UniqueFd network, decoder;
  const uint32_t process = processes_.launch(identity, *this, network, decoder);
  if (!process) return reportGone(version, number);  // the browser is quitting
  message.network = std::move(network);
  message.decoder = std::move(decoder);
  message.importCount = static_cast<uint32_t>(imports.size());
  running_.start(version, process);
  runs_[process] = number;
  processes_.sendTo(process, BrowserToRenderer(std::move(message)));
  for (StoredImport& import : imports) processes_.sendTo(process, std::move(import));
}

void ServiceWorkerHosts::endWorker(VersionId version) {
  waiting_.drop(version);
  starts_.end(version);
  // Forgotten first, so that the exit of the process is not reported to the state: this call is its answer.
  if (const uint32_t process = running_.forgetVersion(version)) processes_.endProcess(process, false);
}

void ServiceWorkerHosts::toDocument(uint32_t process, uint32_t, BrowserToRenderer message) { send(process, std::move(message)); }

void ServiceWorkerHosts::toProcess(uint32_t process, BrowserToRenderer message) { send(process, std::move(message)); }

void ServiceWorkerHosts::toWorker(VersionId version, BrowserToRenderer message) {
  if (const uint32_t process = running_.processOf(version)) send(process, std::move(message));
}

uint32_t ServiceWorkerHosts::processOf(VersionId version) { return running_.processOf(version); }

bool ServiceWorkerHosts::mayHaveWorkers(uint32_t process, uint32_t, const std::string& url) {
  Tab* tab = processes_.tabOf(process);
  return tab && tab->mayHaveServiceWorkers(process, url);
}

void ServiceWorkerHosts::clientState(uint32_t process, uint32_t, bool& isVisible, bool& isFocused) {
  Tab* tab = processes_.tabOf(process);
  isVisible = tab && tab->isShown();
  // There is no window focus of its own yet: the shown tab has the focus.
  isFocused = isVisible;
}

bool ServiceWorkerHosts::holdPorts(uint32_t process, const std::vector<uint32_t>& ports) { return processes_.holdPorts(process, ports); }

std::vector<PortId> ServiceWorkerHosts::passPorts(uint32_t fromProcess, const std::vector<uint32_t>& ports, uint32_t toProcess) {
  return processes_.passPorts(fromProcess, ports, toProcess);
}

void ServiceWorkerHosts::dropPorts(uint32_t process, const std::vector<uint32_t>& ports) { processes_.dropPorts(process, ports); }

bool ServiceWorkerHosts::runsScripts() const {
  return browser_.options().javascript && browser_.profile().settings().runsScripts();
}

void ServiceWorkerHosts::send(uint32_t process, BrowserToRenderer message) {
  processes_.sendTo(process, std::move(message));
  // The ports that waited for the message go on after it.
  processes_.flushPassed();
}

void ServiceWorkerHosts::onMessage(uint32_t process, RendererToBrowser m) {
  // A process that is not the current one of its version is ignored.
  const auto version = running_.versionOf(process);
  if (!version) return;
  if (!handle(process, *version, std::move(m))) processes_.endProcess(process, true);
  settled();
}

void ServiceWorkerHosts::onEnded(uint32_t process, bool) {
  const uint64_t number = takeRun(process);
  if (const auto version = running_.forgetProcess(process)) reportGone(*version, number);
  later([this] {
    startWaiting();
    settled();
  });
}

bool ServiceWorkerHosts::handle(uint32_t process, VersionId version, RendererToBrowser m) {
  if (!workers_) return false;
  const Time now = currentTime();
  ServiceWorkers& workers = *workers_;
  return std::visit(
      [&](auto&& message) -> bool {
        using T = std::decay_t<decltype(message)>;
        // A worker sends document 0 for itself; the other document numbers belong to pages and are refused here.
        if constexpr (std::is_same_v<T, ServiceWorkerReady>) {
          return workers.serviceWorkerReady(version, message.hasFetch, now);
        } else if constexpr (std::is_same_v<T, ServiceWorkerEventDone>) {
          return workers.serviceWorkerEventDone(version, message, now);
        } else if constexpr (std::is_same_v<T, ServiceFetchAnswer>) {
          return workers.fetchAnswer(version, std::move(message), now);
        } else if constexpr (std::is_same_v<T, ServiceFetchData>) {
          return workers.fetchData(version, std::move(message), now);
        } else if constexpr (std::is_same_v<T, ServiceFetchEnd>) {
          return workers.fetchEnd(version, message, now);
        } else if constexpr (std::is_same_v<T, KeepImport>) {
          return workers.keepImport(version, std::move(message), now);
        } else if constexpr (std::is_same_v<T, SkipWaiting>) {
          return workers.skipWaiting(version, message, now);
        } else if constexpr (std::is_same_v<T, ClaimClients>) {
          return workers.claimClients(version, message, now);
        } else if constexpr (std::is_same_v<T, FindClients>) {
          return workers.findClients(version, message, now);
        } else if constexpr (std::is_same_v<T, PostToClient>) {
          return workers.postToClient(version, std::move(message), now);
        } else if constexpr (std::is_same_v<T, UpdateRegistration>) {
          return message.document == 0 && workers.updateRegistration(version, message, now);
        } else if constexpr (std::is_same_v<T, Unregister>) {
          return message.document == 0 && workers.unregister(version, message, now);
        } else if constexpr (std::is_same_v<T, GetRegistrations>) {
          return message.document == 0 && workers.getRegistrations(version, message, now);
        } else if constexpr (std::is_same_v<T, PostToServiceWorker>) {
          return message.document == 0 && workers.postToServiceWorker(version, std::move(message), now);
        } else if constexpr (std::is_same_v<T, WorkerGone>) {
          // The worker has ended itself. It is forgotten before its process ends, so that the exit is not reported twice.
          const uint64_t number = takeRun(process);
          running_.forgetProcess(process);
          processes_.endProcess(process, message.hasFailed);
          reportGone(version, number);
          return true;
        } else {
          // Documents' messages, and anything that a worker may not send.
          return false;
        }
      },
      std::move(m));
}

void ServiceWorkerHosts::reportGone(VersionId version, uint64_t number) {
  later([this, version, number] {
    // A run that is not the latest start of its version is stale: the version has ended, or started again, since.
    if (starts_.isLatest(version, number)) {
      starts_.end(version);
      if (workers_) workers_->workerGone(version, currentTime());
    }
    settled();
  });
}

uint64_t ServiceWorkerHosts::takeRun(uint32_t process) {
  const auto it = runs_.find(process);
  if (it == runs_.end()) return 0;
  const uint64_t number = it->second;
  runs_.erase(it);
  return number;
}

void ServiceWorkerHosts::later(std::function<void()> task) {
  browser_.loop().post([alive = std::weak_ptr<int>(alive_), task = std::move(task)] {
    if (!alive.expired()) task();
  });
}

}  // namespace twb::browser
