#include "browser/worker_ports.h"

#include <utility>

namespace twb::browser {

bool WorkerPorts::claim(uint32_t process, ipc::PortId port) {
  Counters& c = counters_[process];
  if (port == 0 || port >= ipc::kFirstGivenPort || port <= c.highestClaimed) return false;
  c.highestClaimed = port;
  return true;
}

bool WorkerPorts::wasClosed(uint32_t process, ipc::PortId port) const {
  if (port == 0 || links_.contains(End{process, port})) return false;
  const auto it = counters_.find(process);
  if (it == counters_.end()) return false;
  const Counters& c = it->second;
  if (port < ipc::kFirstGivenPort) return port <= c.highestClaimed;
  return port < c.nextGiven;
}

ipc::PortId WorkerPorts::give(uint32_t process) {
  Counters& c = counters_[process];
  if (c.nextGiven == 0) return 0;
  const ipc::PortId port = c.nextGiven;
  // Wraps to zero only after all numbers are used, which then means none.
  c.nextGiven = port + 1;
  return port;
}

void WorkerPorts::pair(End a, End b, bool isConnection) {
  links_[a] = Link{b, isConnection};
  links_[b] = Link{a, isConnection};
  ++counters_[a.process].open;
  ++counters_[b.process].open;
}

std::optional<WorkerPorts::Link> WorkerPorts::find(End end) const {
  const auto it = links_.find(end);
  if (it == links_.end()) return std::nullopt;
  return it->second;
}

std::optional<WorkerPorts::Link> WorkerPorts::remove(End end) {
  const auto it = links_.find(end);
  if (it == links_.end()) return std::nullopt;
  const Link link = it->second;
  links_.erase(it);
  links_.erase(link.peer);
  --counters_[end.process].open;
  --counters_[link.peer.process].open;
  return link;
}

std::vector<std::pair<WorkerPorts::End, WorkerPorts::Link>> WorkerPorts::removeAll(uint32_t process) {
  std::vector<std::pair<End, Link>> out;
  for (;;) {
    const auto it = links_.lower_bound(End{process, 0});
    if (it == links_.end() || it->first.process != process) break;
    const End end = it->first;
    if (const auto link = remove(end)) out.emplace_back(end, *link);
  }
  counters_.erase(process);
  return out;
}

size_t WorkerPorts::openCount(uint32_t process) const {
  const auto it = counters_.find(process);
  return it == counters_.end() ? 0 : it->second.open;
}

void WorkerPorts::hold(End end) { held_[end]; }

bool WorkerPorts::isHeld(End end) const { return held_.contains(end); }

void WorkerPorts::wait(End end, ipc::SendToPort m) {
  Waiting& w = waiting_[end.process];
  ++w.messages;
  if (!m.message.large.empty()) ++w.large;
  held_[end].waiting.push_back(std::move(m));
}

bool WorkerPorts::isHeldClosed(End end) const {
  const auto it = held_.find(end);
  return it != held_.end() && it->second.closed;
}

void WorkerPorts::closeHeld(End end) {
  if (const auto it = held_.find(end); it != held_.end()) it->second.closed = true;
}

WorkerPorts::Held WorkerPorts::take(End end) {
  const auto it = held_.find(end);
  if (it == held_.end()) return {};
  Held out = std::move(it->second);
  held_.erase(it);
  if (const auto w = waiting_.find(end.process); w != waiting_.end()) {
    w->second.messages -= out.waiting.size();
    for (const ipc::SendToPort& m : out.waiting) {
      if (!m.message.large.empty()) --w->second.large;
    }
    if (w->second.messages == 0) waiting_.erase(w);
  }
  return out;
}

std::vector<WorkerPorts::End> WorkerPorts::heldOf(uint32_t process) const {
  std::vector<End> out;
  for (auto it = held_.lower_bound(End{process, 0}); it != held_.end() && it->first.process == process; ++it) {
    out.push_back(it->first);
  }
  return out;
}

void WorkerPorts::forget(uint32_t process) {
  const auto it = counters_.find(process);
  if (it != counters_.end() && it->second.open == 0) counters_.erase(it);
}

bool WorkerPorts::hasCounters(uint32_t process) const { return counters_.contains(process); }

bool WorkerPorts::holdsNothing() const { return links_.empty() && held_.empty() && waiting_.empty(); }

size_t WorkerPorts::waitingOf(uint32_t process) const {
  const auto it = waiting_.find(process);
  return it == waiting_.end() ? 0 : it->second.messages;
}

size_t WorkerPorts::largeWaitingOf(uint32_t process) const {
  const auto it = waiting_.find(process);
  return it == waiting_.end() ? 0 : it->second.large;
}

}  // namespace twb::browser
