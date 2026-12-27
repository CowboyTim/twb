#include "browser/worker_hosts.h"

#include <chrono>
#include <utility>
#include <vector>

#include "base/log.h"
#include "browser/browser.h"
#include "browser/session.h"
#include "browser/settings.h"
#include "browser/tab.h"
#include "browser/window.h"
#include "browser/worker_script.h"
#include "ipc/channel.h"
#include "url/url.h"

namespace twb::browser {
namespace {

using namespace ipc;

constexpr size_t kMaxHosts = 50;
// Per process, as many ports as are open at once; beyond that a connection fails, and the ports that come along are closed.
constexpr size_t kMaxPorts = 1000;
// Large messages hold a file descriptor each, and a process has few. This many may wait for one receiver.
constexpr size_t kMaxLargeWaiting = 200;
// A process that has this many messages queued does not get more. Its ports are closed instead of growing.
constexpr size_t kMaxWaitingPorts = 10000;
// Broadcasts are dropped for a host that is this busy, as for pages.
constexpr size_t kMaxWaitingBroadcasts = 1000;
constexpr size_t kMaxWorkerUrl = 16 * 1024;
constexpr size_t kMaxWorkerName = 1024;
// A host that has no page left waits this long, so that a reload finds it again.
constexpr auto kEndDelay = std::chrono::milliseconds(1000);

std::string oneLine(std::string text) {
  for (char& c : text) {
    if (static_cast<unsigned char>(c) < 0x20) c = ' ';
  }
  return text;
}

// Whether the bytes are valid and not longer than `maxSize`. Nothing is copied.
bool fits(const Bytes& b, size_t maxSize) {
  if (b.large.empty()) return b.small.size() <= maxSize;
  return b.large.size() == 1 && b.large[0].map(maxSize).has_value();
}

}  // namespace

struct WorkerHosts::Host {
  uint32_t id = 0;
  std::string origin, url, name;
  bool isModule = false;
  uint8_t credentials = 0;
  // The pages that connected, with their own ports, until they are gone or told that the host failed.
  std::set<std::pair<uint32_t, PortId>> pages;
  EventLoop::TimerId endTimer = 0;  // while it waits to end
  std::unique_ptr<sandbox::Process> process, decoder;
  std::unique_ptr<Channel<RendererToBrowser, BrowserToRenderer>> channel;
};

WorkerHosts::WorkerHosts(Browser& browser, Session& session) : browser_(browser), session_(session) {}

WorkerHosts::~WorkerHosts() {
  for (const auto& [id, host] : hosts_) {
    if (host->endTimer) browser_.loop().cancelTimer(host->endTimer);
  }
  // Not posted: the loop may be gone by then. The processes end here.
  hosts_.clear();
}

bool WorkerHosts::connect(uint32_t page, const std::string& origin, ConnectWorker m) {
  if (!ports_.claim(page, m.port)) return false;
  // Any script can ask for a name or address of any length, so the page only fails that worker.
  if (m.name.size() > kMaxWorkerName || m.url.size() > kMaxWorkerUrl) {
    sendTo(page, WorkerFailed{m.port});
    return true;
  }
  if (m.credentials > static_cast<uint8_t>(Credentials::kLast)) return false;
  auto url = url::Url::parse(m.url);
  // A frame of another origin of the same site may start one, for the origin of its own script.
  const auto pageUrl = url::Url::parse(origin);
  if (!url || !url->isHttp() || !pageUrl || !mayStartWorker(*pageUrl, *url)) return false;
  const std::string scriptOrigin = url->origin();
  const std::string href = url->href();
  // A page may keep its scripts but not start a worker once they are switched off.
  if (!browser_.options().javascript || !browser_.profile().settings().runsScripts()) {
    sendTo(page, WorkerFailed{m.port});
    return true;
  }
  if (Host* known = findKnownHost(scriptOrigin, href, m.name)) {
    if (known->isModule != m.isModule || known->credentials != m.credentials) {
      sendTo(page, WorkerFailed{m.port});
    } else if (!attach(*known, page, m.port)) {
      sendTo(page, WorkerFailed{m.port});
    }
    return true;
  }
  if (hosts_.size() >= kMaxHosts) {
    sendTo(page, WorkerFailed{m.port});
    return true;
  }
  const uint32_t id = launch(scriptOrigin, href, m.name, m.isModule, m.credentials);
  if (!id) return true;  // the browser is quitting
  Host* host = findHost(id);
  if (!attach(*host, page, m.port)) sendTo(page, WorkerFailed{m.port});
  return true;
}

bool WorkerHosts::attach(Host& host, uint32_t page, PortId port) {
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
  sendTo(host.id, WorkerConnected{given});
  return true;
}

uint32_t WorkerHosts::launch(const std::string& origin, const std::string& url, const std::string& name, bool isModule,
                             uint8_t credentials) {
  auto [ours, theirs] = createSocketPair();
  auto [networkEnd, rendererNetworkEnd] = createSocketPair();
  auto [decoderEnd, rendererDecoderEnd] = createSocketPair();
  auto host = std::make_shared<Host>();
  const uint32_t id = host->id = browser_.newId();
  host->origin = origin;
  host->url = url;
  host->name = name;
  host->isModule = isModule;
  host->credentials = credentials;
  host->process = browser_.launch("twb-renderer", Browser::Isolation::Full, {}, std::move(theirs),
                                  [this, id](const std::string& how) {
                                    TWB_LOG(Error) << "a worker host ended with " << how;
                                    endHost(id, true);
                                  });
  // Without its decoder a worker still runs, only without images.
  host->decoder = browser_.launch("twb-decoder", Browser::Isolation::Full, {}, std::move(decoderEnd),
                                  [](const std::string& how) { TWB_LOG(Info) << "a decoder ended with " << how; });
  if (!host->process || !host->decoder) {
    browser_.quit(1);
    return 0;
  }
  host->channel = std::make_unique<Channel<RendererToBrowser, BrowserToRenderer>>(
      browser_.loop(), std::move(ours),
      [this, id](RendererToBrowser m) {
        if (!findHost(id)) return;  // ended, while its messages were still on the way
        std::visit([this, id](auto&& message) { onHostMessage(id, std::move(message)); }, std::move(m));
      },
      [this, id](std::string_view reason) {
        TWB_LOG(Info) << "worker host channel: " << reason;
        endHost(id, true);
      });
  session_.network.addClient(id, std::move(networkEnd));
  session_.network.hostPage(id, url);
  host->channel->send(StartWorker{.network = std::move(rendererNetworkEnd),
                                  .decoder = std::move(rendererDecoderEnd),
                                  .url = url,
                                  .name = name,
                                  .isModule = isModule,
                                  .credentials = credentials});
  hosts_.emplace(id, std::move(host));
  return id;
}

WorkerHosts::Host* WorkerHosts::findHost(uint32_t id) {
  const auto it = hosts_.find(id);
  return it == hosts_.end() ? nullptr : it->second.get();
}

WorkerHosts::Host* WorkerHosts::findKnownHost(const std::string& origin, const std::string& url, const std::string& name) {
  for (const auto& [id, host] : hosts_) {
    if (host->origin == origin && host->url == url && host->name == name) return host.get();
  }
  return nullptr;
}

void WorkerHosts::endHost(uint32_t id, bool failed) {
  const auto it = hosts_.find(id);
  if (it == hosts_.end()) return;
  std::shared_ptr<Host> host = std::move(it->second);
  hosts_.erase(it);
  if (host->endTimer) browser_.loop().cancelTimer(host->endTimer);
  largeWaiting_.erase(id);
  for (const auto& [end, link] : ports_.removeAll(id)) {
    // The pages that connected are told below.
    if (!link.isConnection) sendTo(link.peer.process, PortClosed{link.peer.port});
  }
  for (const auto& [page, port] : host->pages) {
    if (failed) {
      sendTo(page, WorkerFailed{port});
    } else {
      sendTo(page, PortClosed{port});
    }
  }
  // The caller may be one of the host's own callbacks, so its processes end later.
  browser_.loop().post([keep = std::move(host)] {});
}

void WorkerHosts::onHostMessage(uint32_t id, ConnectWorker) {
  // Hosts have no SharedWorker of their own.
  endHost(id, true);
}

void WorkerHosts::onHostMessage(uint32_t id, SendToPort m) {
  if (!sendToPort(id, std::move(m))) endHost(id, true);
}

void WorkerHosts::onHostMessage(uint32_t id, ClosePort m) {
  if (!closePort(id, m)) endHost(id, true);
}

void WorkerHosts::onHostMessage(uint32_t id, WorkerGone m) { endHost(id, m.hasFailed); }

void WorkerHosts::onHostMessage(uint32_t, ConsoleMessage m) {
  browser_.onEvent("console " + oneLine(m.level.substr(0, 20)) + " " + oneLine(std::move(m.text)));
}

void WorkerHosts::onHostMessage(uint32_t id, Broadcast m) {
  const Host* host = findHost(id);
  const std::string origin = host->origin;
  const auto name = m.name.take(kMaxBroadcast), message = m.message.take(kMaxBroadcast);
  if (!name || !message) return endHost(id, true);
  browser_.onBroadcast(session_, id, origin, *name, *message);
}

bool WorkerHosts::sendToPort(uint32_t from, SendToPort m) {
  if (m.port == 0 || !fits(m.message, kMaxPortMessage) || m.ports.size() > kMaxPortsInMessage) return false;
  // The sender's new numbers rise, as its own do.
  for (const PortId x : m.ports) {
    if (!ports_.claim(from, x)) return false;
  }
  const auto link = ports_.find({from, m.port});
  if (!link) {
    // Closed meanwhile: the ports that come along are closed, too.
    if (!ports_.wasClosed(from, m.port)) return false;
    for (const PortId x : m.ports) sendTo(from, PortClosed{x});
    return true;
  }
  const WorkerPorts::End to = link->peer;
  // Nothing waits in an empty queue, so the large messages counted for it before are gone.
  const size_t waiting = queued(to.process).value_or(0);
  if (waiting == 0) largeWaiting_.erase(to.process);
  const bool isLarge = !m.message.large.empty();
  if (waiting >= kMaxWaitingPorts || (isLarge && largeWaiting_[to.process] >= kMaxLargeWaiting)) {
    close({from, m.port});
    sendTo(from, PortClosed{m.port});
    for (const PortId x : m.ports) sendTo(from, PortClosed{x});
    return true;
  }
  // The receiver gets a new number for each port that comes along. Those that do not fit are closed at once.
  std::vector<PortId> given, refused;
  for (const PortId x : m.ports) {
    const PortId g = ports_.give(to.process);
    if (g == 0) return false;
    given.push_back(g);
    if (ports_.openCount(from) >= kMaxPorts || ports_.openCount(to.process) >= kMaxPorts) {
      refused.push_back(g);
      sendTo(from, PortClosed{x});
    } else {
      ports_.pair({from, x}, {to.process, g}, false);
    }
  }
  if (isLarge) ++largeWaiting_[to.process];
  sendTo(to.process, PortMessage{to.port, std::move(m.message), std::move(given)});
  for (const PortId g : refused) sendTo(to.process, PortClosed{g});
  return true;
}

bool WorkerHosts::closePort(uint32_t from, ClosePort m) {
  if (m.port == 0) return false;
  if (ports_.find({from, m.port})) {
    close({from, m.port});
    return true;
  }
  return ports_.wasClosed(from, m.port);
}

void WorkerHosts::close(WorkerPorts::End end) {
  const auto link = ports_.remove(end);
  if (!link) return;
  sendTo(link->peer.process, PortClosed{link->peer.port});
}

void WorkerHosts::onPageGone(uint32_t page) {
  // The hosts that this page was connected to are told that it is gone, through their own ports.
  for (const auto& [end, link] : ports_.removeAll(page)) sendTo(link.peer.process, PortClosed{link.peer.port});
  largeWaiting_.erase(page);
  for (const auto& [id, host] : hosts_) {
    std::erase_if(host->pages, [&](const auto& connected) { return connected.first == page; });
    if (host->pages.empty()) scheduleEnd(*host);
  }
}

void WorkerHosts::scheduleEnd(Host& host) {
  if (host.endTimer) return;
  host.endTimer = browser_.loop().addTimer(kEndDelay, [this, id = host.id] {
    Host* h = findHost(id);
    if (!h) return;
    h->endTimer = 0;
    if (h->pages.empty()) endHost(id, false);
  });
}

void WorkerHosts::onBroadcast(uint32_t from, const std::string& origin, const std::string& name, const std::string& message) {
  for (const auto& [id, host] : hosts_) {
    if (id == from || host->origin != origin) continue;
    if (host->channel->queued() < kMaxWaitingBroadcasts) host->channel->send(Broadcast{Bytes::of(name), Bytes::of(message)});
  }
}

void WorkerHosts::endAll() {
  std::vector<uint32_t> ids;
  for (const auto& [id, host] : hosts_) ids.push_back(id);
  for (const uint32_t id : ids) endHost(id, true);
}

bool WorkerHosts::sendTo(uint32_t process, BrowserToRenderer m) {
  if (Host* host = findHost(process)) {
    host->channel->send(std::move(m));
    return true;
  }
  Tab* tab = tabOf(process);
  return tab && tab->sendTo(process, std::move(m));
}

std::optional<size_t> WorkerHosts::queued(uint32_t process) {
  if (Host* host = findHost(process)) return host->channel->queued();
  Tab* tab = tabOf(process);
  return tab ? tab->queuedFor(process) : std::nullopt;
}

Tab* WorkerHosts::tabOf(uint32_t process) {
  for (const auto& w : browser_.windows()) {
    if (&w->session() != &session_) continue;
    for (const auto& t : w->tabs()) {
      if (t->hasPage(process)) return t.get();
    }
  }
  return nullptr;
}

}  // namespace twb::browser
