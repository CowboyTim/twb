#include "browser/port_router.h"

#include <cstddef>
#include <utility>
#include <vector>

#include "ipc/serialize.h"

namespace twb::browser {
namespace {

using namespace ipc;

// Large messages hold a file descriptor each, and a process has few. This many may wait for one receiver.
constexpr size_t kMaxLargeWaiting = 200;
// A process that has this many messages queued does not get more. Its ports are closed instead of growing.
constexpr size_t kMaxWaitingPorts = 10000;

}  // namespace

PortRouter::PortRouter(WorkerPorts& ports, PortSink& sink) : ports_(ports), sink_(sink) {}

bool PortRouter::sendToPort(uint32_t from, SendToPort m) {
  if (m.port == 0 || !fits(m.message, kMaxPortMessage) || m.ports.size() > kMaxPortsInMessage) return false;
  // The sender's new numbers rise, as its own do.
  for (const PortId x : m.ports) {
    if (!ports_.claim(from, x)) return false;
  }
  const bool ok = route(from, std::move(m));
  flushPassed();
  return ok;
}

bool PortRouter::route(uint32_t from, SendToPort m) {
  const WorkerPorts::End sender{from, m.port};
  if (ports_.isHeld(sender)) {
    // A message to a port that waits for its link: it waits too, in order, and the ports it carries are held as well.
    if (ports_.isHeldClosed(sender)) {
      refuse(from, m.ports);
      return true;
    }
    const bool isLarge = !m.message.large.empty();
    if (ports_.waitingOf(from) >= kMaxWaitingPorts || (isLarge && ports_.largeWaitingOf(from) >= kMaxLargeWaiting)) {
      dropHeld(sender);
      refuse(from, m.ports);
      return true;
    }
    for (const PortId x : m.ports) ports_.hold({from, x});
    ports_.wait(sender, std::move(m));
    return true;
  }
  const auto link = ports_.find(sender);
  if (!link) {
    // Closed meanwhile: the ports that come along are closed, too. A sender that is gone keeps no record of its
    // ports, so this is refused as well, and its message is misbehaviour.
    refuse(from, m.ports);
    return ports_.wasClosed(from, m.port);
  }
  const WorkerPorts::End to = link->peer;
  // Nothing waits in an empty queue, so the large messages counted for it before are gone.
  const size_t waiting = sink_.queued(to.process).value_or(0);
  if (waiting == 0) largeWaiting_.erase(to.process);
  const bool isLarge = !m.message.large.empty();
  if (waiting >= kMaxWaitingPorts || (isLarge && largeWaiting_[to.process] >= kMaxLargeWaiting)) {
    close(sender);
    sink_.send(from, PortClosed{m.port});
    refuse(from, m.ports);
    return true;
  }
  // The receiver gets a new number for each port that comes along. Those that do not fit are closed at once.
  std::vector<PortId> given, refused;
  for (size_t i = 0; i < m.ports.size(); ++i) {
    const PortId x = m.ports[i];
    const PortId g = ports_.give(to.process);
    if (g == 0) {
      // No number is left: the ports from here on are refused, and so is the message.
      refuse(from, std::vector<PortId>(m.ports.begin() + static_cast<ptrdiff_t>(i), m.ports.end()));
      return false;
    }
    given.push_back(g);
    if (ports_.openCount(from) >= kMaxPorts || ports_.openCount(to.process) >= kMaxPorts) {
      refused.push_back(g);
      refuse(from, {x});
    } else {
      linkPort(from, x, to.process, g);
    }
  }
  if (isLarge) ++largeWaiting_[to.process];
  sink_.send(to.process, PortMessage{to.port, std::move(m.message), std::move(given)});
  for (const PortId g : refused) sink_.send(to.process, PortClosed{g});
  return true;
}

// Refuses ports of a message that is not sent: a held one is closed with what waits for it, and what waits behind it
// is refused in turn; any other gets a PortClosed. Ports that are linked are not passed here.
void PortRouter::refuse(uint32_t from, const std::vector<PortId>& ports) {
  for (const PortId x : ports) {
    if (ports_.isHeld({from, x})) {
      dropHeld({from, x});
    } else {
      sink_.send(from, PortClosed{x});
    }
  }
}

void PortRouter::linkPort(uint32_t from, PortId port, uint32_t to, PortId number) {
  // What waited for the port goes on after the message that carries it, in order, and a close comes last.
  WorkerPorts::Held held = ports_.take({from, port});
  ports_.pair({from, port}, {to, number}, false);
  for (SendToPort& m : held.waiting) passed_.push_back({from, std::move(m), false});
  if (held.closed) {
    SendToPort closing;
    closing.port = port;
    passed_.push_back({from, std::move(closing), true});
  }
}

bool PortRouter::holdPorts(uint32_t process, const std::vector<uint32_t>& ports) {
  for (const PortId x : ports) {
    if (!ports_.claim(process, x)) return false;
  }
  for (const PortId x : ports) ports_.hold({process, x});
  return true;
}

std::vector<PortId> PortRouter::passPorts(uint32_t from, const std::vector<uint32_t>& ports, uint32_t to) {
  std::vector<PortId> numbers;
  // A receiver that is not there gets no numbers, so no links or counters are made for it.
  const bool toThere = sink_.queued(to).has_value();
  for (const PortId x : ports) {
    const WorkerPorts::End held{from, x};
    const bool room = ports_.openCount(from) < kMaxPorts && ports_.openCount(to) < kMaxPorts;
    if (!ports_.isHeld(held) || !toThere || !room) {
      // Not linked, so nothing will ever come for it: it is closed, and what waits for it is dropped.
      dropHeld(held);
      numbers.push_back(0);
      continue;
    }
    const PortId number = ports_.give(to);
    if (number == 0) {
      dropHeld(held);
      numbers.push_back(0);
      continue;
    }
    linkPort(from, x, to, number);
    numbers.push_back(number);
  }
  return numbers;
}

void PortRouter::flushPassed() {
  while (!passed_.empty()) {
    Pending next = std::move(passed_.front());
    passed_.pop_front();
    if (next.closes) {
      close({next.from, next.message.port});
    } else if (!route(next.from, std::move(next.message))) {
      sink_.misbehaved(next.from);
    }
  }
}

void PortRouter::dropPorts(uint32_t process, const std::vector<uint32_t>& ports) {
  for (const PortId x : ports) dropHeld({process, x});
}

void PortRouter::dropHeld(WorkerPorts::End first) {
  // Worklist, not recursion: a dropped message may carry ports that hold messages too, to any depth.
  std::vector<WorkerPorts::End> todo{first};
  while (!todo.empty()) {
    const WorkerPorts::End end = todo.back();
    todo.pop_back();
    if (!ports_.isHeld(end)) continue;
    const WorkerPorts::Held held = ports_.take(end);
    for (const SendToPort& m : held.waiting) {
      for (const PortId x : m.ports) todo.push_back({end.process, x});
    }
    sink_.send(end.process, PortClosed{end.port});
  }
}

bool PortRouter::closePort(uint32_t from, ClosePort m) {
  if (m.port == 0) return false;
  if (ports_.isHeld({from, m.port})) {
    ports_.closeHeld({from, m.port});
    return true;
  }
  if (ports_.find({from, m.port})) {
    close({from, m.port});
    return true;
  }
  return ports_.wasClosed(from, m.port);
}

void PortRouter::close(WorkerPorts::End at) {
  const auto link = ports_.remove(at);
  if (!link) return;
  sink_.send(link->peer.process, PortClosed{link->peer.port});
  // A process that is gone keeps no counters once its last port is closed, as a passed port may have made some.
  for (const uint32_t process : {at.process, link->peer.process}) {
    if (!sink_.queued(process)) ports_.forget(process);
  }
}

std::vector<std::pair<WorkerPorts::End, WorkerPorts::Link>> PortRouter::gone(uint32_t process) {
  for (const WorkerPorts::End end : ports_.heldOf(process)) ports_.closeHeld(end);
  largeWaiting_.erase(process);
  return ports_.removeAll(process);
}

}  // namespace twb::browser
