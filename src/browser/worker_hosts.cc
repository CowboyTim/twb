#include "browser/worker_hosts.h"

#include <chrono>
#include <string_view>
#include <type_traits>
#include <utility>
#include <vector>

#include "browser/browser.h"
#include "browser/session.h"
#include "browser/settings.h"
#include "browser/worker_script.h"
#include "ipc/serialize.h"
#include "url/url.h"

namespace twb::browser {
namespace {

using namespace ipc;

constexpr size_t kMaxHosts = 50;
// A host that has no page left waits this long, so that a reload finds it again.
constexpr auto kEndDelay = std::chrono::milliseconds(1000);

// The policies that a worker host is started with, encoded as the page sent them.
Bytes encodePolicies(const std::vector<PolicyText>& policies) {
  const std::vector<uint8_t> encoded = encode(policies);
  return Bytes::of(std::string(encoded.begin(), encoded.end()));
}

}  // namespace

WorkerHosts::WorkerHosts(Browser& browser, Session& session)
    : browser_(browser), session_(session), ports_(session.ports), processes_(session.processes) {}

WorkerHosts::~WorkerHosts() {
  // The processes are the session's, and end with it.
  for (const uint32_t id : processes_.ids()) {
    if (auto* host = processes_.find(id); host && host->owner == this && host->endTimer) browser_.loop().cancelTimer(host->endTimer);
  }
}

bool WorkerHosts::connect(uint32_t page, const std::string& origin, ConnectWorker m) {
  if (!ports_.claim(page, m.port)) return false;
  // The bytes of a script are only ever the page's own, and are limited as a message is.
  if (!fits(m.source, kMaxWorkerSource)) return false;
  // A page that sends an address, policies or MIME type that is too long, or policies that are not valid, is misbehaving.
  const auto address = m.url.take(kMaxWorkerSource);
  const auto encodedPolicies = m.policies.take(kMaxWorkerPolicyBytes);
  if (!address || !encodedPolicies || m.mimeType.size() > kMaxWorkerMimeType) return false;
  auto policies = decode<std::vector<PolicyText>>({reinterpret_cast<const uint8_t*>(encodedPolicies->data()), encodedPolicies->size()});
  if (!policies || policies->size() > kMaxWorkerPolicies) return false;
  const bool isData = address->starts_with("data:");
  // Any script can ask for a name or address of any length, so the page only fails that worker, unless it is too long to be.
  if (address->size() > (isData ? kMaxWorkerSource : kMaxWorkerAddress)) {
    if (isData) return false;
    processes_.sendTo(page, WorkerFailed{m.port});
    return true;
  }
  if (m.name.size() > kMaxWorkerName) {
    processes_.sendTo(page, WorkerFailed{m.port});
    return true;
  }
  if (m.credentials > static_cast<uint8_t>(Credentials::kLast)) return false;
  auto url = url::Url::parse(*address);
  const auto pageUrl = url::Url::parse(origin);
  if (!url || !pageUrl) return false;
  Spec spec;
  if (url->scheme() == "blob") {
    // A blob: address is of the origin inside it, and a frame of another origin of the same site may start one.
    const auto inner = url::Url::parse(url->href(false).substr(std::string_view("blob:").size()));
    if (!inner || !inner->isHttp() || !mayStartWorker(*pageUrl, *inner)) return false;
    spec.origin = inner->origin();
    spec.pageUrl = inner->origin() + "/";
    spec.source = std::move(m.source);
  } else if (url->scheme() == "data") {
    // Its origin is opaque: it is shared only between pages of the origin that started it.
    spec.origin = origin;
    spec.pageUrl = "data:,";
    spec.isOpaque = true;
  } else {
    // A frame of another origin of the same site may start one, for the origin of its own script.
    if (!url->isHttp() || !mayStartWorker(*pageUrl, *url)) return false;
    spec.origin = url->origin();
    spec.pageUrl = url->href();
  }
  const std::string href = url->href();
  // A page may keep its scripts but not start a worker once they are switched off.
  if (!browser_.options().javascript || !browser_.profile().settings().runsScripts()) {
    processes_.sendTo(page, WorkerFailed{m.port});
    return true;
  }
  if (WorkerProcesses::Process* known = findKnownHost(spec.origin, href, m.name)) {
    // The script that comes along is not needed then.
    if (known->isModule != m.isModule || known->credentials != m.credentials) {
      processes_.sendTo(page, WorkerFailed{m.port});
    } else if (!attach(*known, page, m.port)) {
      processes_.sendTo(page, WorkerFailed{m.port});
    }
    return true;
  }
  // A blob: address that was revoked after the page connected has no script any more.
  if (url->scheme() == "blob" && spec.source.small.empty() && spec.source.large.empty()) {
    processes_.sendTo(page, WorkerFailed{m.port});
    return true;
  }
  if (hostCount() >= kMaxHosts) {
    processes_.sendTo(page, WorkerFailed{m.port});
    return true;
  }
  spec.url = href;
  spec.name = m.name;
  spec.isModule = m.isModule;
  spec.credentials = m.credentials;
  spec.mimeType = std::move(m.mimeType);
  spec.policies = std::move(*policies);
  spec.referrerPolicy = m.referrerPolicy;
  const uint32_t id = launch(std::move(spec));
  if (!id) return true;  // the browser is quitting
  WorkerProcesses::Process* host = processes_.find(id);
  if (!attach(*host, page, m.port)) processes_.sendTo(page, WorkerFailed{m.port});
  return true;
}

bool WorkerHosts::attach(WorkerProcesses::Process& host, uint32_t page, PortId port) {
  const bool hasRoom = ports_.openCount(page) < kMaxPorts && ports_.openCount(host.id) < kMaxPorts;
  const PortId given = hasRoom ? ports_.give(host.id) : 0;
  if (given == 0) {
    // A host that no page is connected to any more ends.
    if (host.pages.empty()) scheduleEnd(host);
    return false;
  }
  ports_.pair({page, port}, {host.id, given}, true);
  host.pages.insert({page, port});
  if (host.endTimer) {
    browser_.loop().cancelTimer(host.endTimer);
    host.endTimer = 0;
  }
  processes_.sendTo(host.id, WorkerConnected{given});
  return true;
}

uint32_t WorkerHosts::launch(Spec spec) {
  UniqueFd network, decoder;
  const WorkerProcesses::Identity identity{.origin = spec.origin,
                                           .url = spec.url,
                                           .pageUrl = spec.pageUrl,
                                           .name = spec.name,
                                           .isModule = spec.isModule,
                                           .credentials = spec.credentials,
                                           .isOpaque = spec.isOpaque};
  const uint32_t id = processes_.launch(identity, *this, network, decoder);
  if (!id) return 0;
  processes_.sendTo(id, ipc::StartWorker{.network = std::move(network),
                                    .decoder = std::move(decoder),
                                    .url = Bytes::of(spec.url),
                                    .name = spec.name,
                                    .isModule = spec.isModule,
                                    .credentials = spec.credentials,
                                    .pageUrl = spec.pageUrl,
                                    .source = std::move(spec.source),
                                    .mimeType = std::move(spec.mimeType),
                                    .policies = encodePolicies(spec.policies),
                                    .referrerPolicy = spec.referrerPolicy});
  return id;
}

size_t WorkerHosts::hostCount() {
  size_t count = 0;
  for (const uint32_t id : processes_.ids()) {
    if (processes_.find(id)->owner == this) ++count;
  }
  return count;
}

WorkerProcesses::Process* WorkerHosts::findKnownHost(const std::string& origin, const std::string& url, const std::string& name) {
  for (const uint32_t id : processes_.ids()) {
    WorkerProcesses::Process* host = processes_.find(id);
    if (host->owner == this && host->origin == origin && host->url == url && host->name == name) return host;
  }
  return nullptr;
}

void WorkerHosts::onMessage(uint32_t id, RendererToBrowser m) {
  std::visit(
      [this, id](auto&& message) {
        using T = std::decay_t<decltype(message)>;
        if constexpr (std::is_same_v<T, WorkerGone>) {
          processes_.endProcess(id, message.hasFailed);
        } else {
          // Hosts have no SharedWorker of their own, and send nothing else of this kind.
          processes_.endProcess(id, true);
        }
      },
      std::move(m));
}

void WorkerHosts::scheduleEnd(WorkerProcesses::Process& host) {
  if (host.endTimer) return;
  host.endTimer = browser_.loop().addTimer(kEndDelay, [this, id = host.id] {
    WorkerProcesses::Process* h = processes_.find(id);
    if (!h || h->owner != this) return;
    h->endTimer = 0;
    if (h->pages.empty()) processes_.endProcess(id, false);
  });
}

bool WorkerHosts::sendToPort(uint32_t from, SendToPort m) { return processes_.sendToPort(from, std::move(m)); }

bool WorkerHosts::closePort(uint32_t from, ClosePort m) { return processes_.closePort(from, m); }

void WorkerHosts::onPageGone(uint32_t page) {
  processes_.pageGone(page);
  for (const uint32_t id : processes_.ids()) {
    WorkerProcesses::Process* host = processes_.find(id);
    if (host->owner != this) continue;
    std::erase_if(host->pages, [&](const auto& connected) { return connected.first == page; });
    if (host->pages.empty()) scheduleEnd(*host);
  }
}

void WorkerHosts::onBroadcast(uint32_t from, const std::string& origin, const std::string& name, const std::string& message) {
  processes_.onBroadcast(from, origin, name, message);
}

void WorkerHosts::endAll() { processes_.endAll(); }

}  // namespace twb::browser
