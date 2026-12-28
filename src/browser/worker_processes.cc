#include "browser/worker_processes.h"

#include <chrono>
#include <span>
#include <type_traits>
#include <utility>
#include <vector>

#include "base/log.h"
#include "browser/browser.h"
#include "browser/session.h"
#include "browser/tab.h"
#include "browser/window.h"
#include "ipc/channel.h"
#include "ipc/serialize.h"

namespace twb::browser {
namespace {

using namespace ipc;

// Broadcasts are dropped for a process that is this busy, as for pages.
constexpr size_t kMaxWaitingBroadcasts = 1000;

std::string oneLine(std::string text) {
  for (char& c : text) {
    if (static_cast<unsigned char>(c) < 0x20) c = ' ';
  }
  return text;
}

}  // namespace

WorkerProcesses::WorkerProcesses(Browser& browser, Session& session, WorkerPorts& ports)
    : browser_(browser), session_(session), router_(ports, *this) {}

WorkerProcesses::~WorkerProcesses() {
  for (const auto& [id, process] : processes_) {
    if (process->endTimer) browser_.loop().cancelTimer(process->endTimer);
  }
  // Not posted: the loop may be gone by then. The processes end here.
  processes_.clear();
}

uint32_t WorkerProcesses::launch(const Identity& identity, Owner& owner, UniqueFd& network, UniqueFd& decoder) {
  auto [ours, theirs] = createSocketPair();
  auto [networkEnd, rendererNetworkEnd] = createSocketPair();
  auto [decoderEnd, rendererDecoderEnd] = createSocketPair();
  auto process = std::make_shared<Process>();
  const uint32_t id = process->id = browser_.newId();
  process->owner = &owner;
  process->origin = identity.origin;
  process->url = identity.url;
  process->name = identity.name;
  process->isModule = identity.isModule;
  process->credentials = identity.credentials;
  process->isOpaque = identity.isOpaque;
  process->process = browser_.launch("twb-renderer", Browser::Isolation::Full, {}, std::move(theirs),
                                     [this, id](const std::string& how) {
                                       TWB_LOG(Error) << "a worker host ended with " << how;
                                       endProcess(id, true);
                                     });
  // Without its decoder a worker still runs, only without images.
  process->decoder = browser_.launch("twb-decoder", Browser::Isolation::Full, {}, std::move(decoderEnd),
                                     [](const std::string& how) { TWB_LOG(Info) << "a decoder ended with " << how; });
  if (!process->process || !process->decoder) {
    browser_.quit(1);
    return 0;
  }
  process->channel = std::make_unique<Channel<RendererToBrowser, BrowserToRenderer>>(
      browser_.loop(), std::move(ours),
      [this, id](RendererToBrowser m) {
        if (!find(id)) return;  // ended, while its messages were still on the way
        receive(id, std::move(m));
      },
      [this, id](std::string_view reason) {
        TWB_LOG(Info) << "worker host channel: " << reason;
        endProcess(id, true);
      });
  session_.network.addClient(id, std::move(networkEnd), {identity.pageUrl}, identity.isOpaque);
  network = std::move(rendererNetworkEnd);
  decoder = std::move(rendererDecoderEnd);
  processes_.emplace(id, std::move(process));
  return id;
}

WorkerProcesses::Process* WorkerProcesses::find(uint32_t id) {
  const auto it = processes_.find(id);
  return it == processes_.end() ? nullptr : it->second.get();
}

std::vector<uint32_t> WorkerProcesses::ids() const {
  std::vector<uint32_t> ids;
  for (const auto& [id, process] : processes_) ids.push_back(id);
  return ids;
}

void WorkerProcesses::endProcess(uint32_t id, bool failed) {
  const auto it = processes_.find(id);
  if (it == processes_.end()) return;
  std::shared_ptr<Process> process = std::move(it->second);
  processes_.erase(it);
  if (process->endTimer) browser_.loop().cancelTimer(process->endTimer);
  for (const auto& [gone, link] : router_.gone(id)) {
    // The pages that connected are told below.
    if (!link.isConnection) sendTo(link.peer.process, PortClosed{link.peer.port});
  }
  for (const auto& [page, port] : process->pages) {
    if (failed) {
      sendTo(page, WorkerFailed{port});
    } else {
      sendTo(page, PortClosed{port});
    }
  }
  session_.caches.processGone(id);
  process->owner->onEnded(id, failed);
  // The caller may be one of the process's own callbacks, so its processes end later.
  browser_.loop().post([keep = std::move(process)] {});
}

void WorkerProcesses::endAll() {
  for (const uint32_t id : ids()) endProcess(id, true);
}

bool WorkerProcesses::sendTo(uint32_t process, BrowserToRenderer m) {
  if (Process* p = find(process)) {
    p->channel->send(std::move(m));
    return true;
  }
  Tab* tab = tabOf(process);
  return tab && tab->sendTo(process, std::move(m));
}

std::optional<size_t> WorkerProcesses::queued(uint32_t process) {
  if (Process* p = find(process)) return p->channel->queued();
  Tab* tab = tabOf(process);
  return tab ? tab->queuedFor(process) : std::nullopt;
}

bool WorkerProcesses::ownsOrigin(uint32_t id, const std::string& origin) {
  const Process* process = find(id);
  return process && !process->isOpaque && process->origin == origin;
}

Tab* WorkerProcesses::tabOf(uint32_t process) {
  for (const auto& w : browser_.windows()) {
    if (&w->session() != &session_) continue;
    for (const auto& t : w->tabs()) {
      if (t->hasPage(process)) return t.get();
    }
  }
  return nullptr;
}

void WorkerProcesses::receive(uint32_t id, RendererToBrowser m) {
  std::visit(
      [this, id](auto&& message) {
        using T = std::decay_t<decltype(message)>;
        if constexpr (std::is_same_v<T, Painted> || std::is_same_v<T, Loaded> || std::is_same_v<T, TitleChanged>) {
          return;
        } else if constexpr (std::is_same_v<T, ConsoleMessage>) {
          browser_.onEvent("console " + oneLine(message.level.substr(0, 20)) + " " + oneLine(std::move(message.text)));
        } else if constexpr (std::is_same_v<T, SendToPort>) {
          if (!sendToPort(id, std::move(message))) endProcess(id, true);
        } else if constexpr (std::is_same_v<T, ClosePort>) {
          if (!closePort(id, message)) endProcess(id, true);
        } else if constexpr (std::is_same_v<T, Broadcast>) {
          // The broadcasts of an opaque process reach only itself.
          const Process* process = find(id);
          if (!process || process->isOpaque) return;
          const std::string origin = process->origin;
          const auto name = message.name.take(kMaxBroadcast), text = message.message.take(kMaxBroadcast);
          if (!name || !text) return endProcess(id, true);
          browser_.onBroadcast(session_, id, origin, *name, *text);
        } else if constexpr (ipc::CacheRequest<T>) {
          if (!session_.caches.receive(id, RendererToBrowser(std::move(message)))) endProcess(id, true);
        } else {
          // Anything else is the owner's: it may end the process.
          Process* process = find(id);
          if (process) process->owner->onMessage(id, RendererToBrowser(std::move(message)));
        }
      },
      std::move(m));
}

bool WorkerProcesses::sendToPort(uint32_t from, SendToPort m) { return router_.sendToPort(from, std::move(m)); }

bool WorkerProcesses::closePort(uint32_t from, ClosePort m) { return router_.closePort(from, m); }

bool WorkerProcesses::holdPorts(uint32_t process, const std::vector<uint32_t>& ports) {
  return router_.holdPorts(process, ports);
}

std::vector<PortId> WorkerProcesses::passPorts(uint32_t from, const std::vector<uint32_t>& ports, uint32_t to) {
  return router_.passPorts(from, ports, to);
}

void WorkerProcesses::flushPassed() { router_.flushPassed(); }

void WorkerProcesses::dropPorts(uint32_t process, const std::vector<uint32_t>& ports) {
  router_.dropPorts(process, ports);
}

void WorkerProcesses::send(uint32_t process, BrowserToRenderer m) { sendTo(process, std::move(m)); }

void WorkerProcesses::misbehaved(uint32_t process) { endProcess(process, true); }

void WorkerProcesses::pageGone(uint32_t page) {
  // The processes that this page was connected to are told that it is gone, through their own ports.
  for (const auto& [gone, link] : router_.gone(page)) sendTo(link.peer.process, PortClosed{link.peer.port});
}

void WorkerProcesses::onBroadcast(uint32_t from, const std::string& origin, const std::string& name, const std::string& message) {
  for (const auto& [id, process] : processes_) {
    if (id == from || process->origin != origin || process->isOpaque) continue;
    if (process->channel->queued() < kMaxWaitingBroadcasts) process->channel->send(Broadcast{Bytes::of(name), Bytes::of(message)});
  }
}

}  // namespace twb::browser
