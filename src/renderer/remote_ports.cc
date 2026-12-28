#include "renderer/remote_ports.h"

#include <algorithm>
#include <cstddef>
#include <deque>
#include <utility>
#include <vector>

#include "base/log.h"
#include "ipc/bytes.h"
#include "ipc/messages.h"

namespace twb::renderer {

using namespace bindings;
using namespace ipc;

namespace {

// Runs `task` on the thread of the page, unless the RemotePorts of that is gone by then. Callable from any thread.
void postGuarded(const Poster& post, const std::weak_ptr<int>& alive, std::function<void()> task) {
  if (!post) return;
  post([alive, task = std::move(task)] {
    if (!alive.expired()) task();
  });
}

}  // namespace

RemotePorts::RemotePorts(Poster post, Send send) : post_(std::move(post)), send_(std::move(send)) {}

RemotePorts::~RemotePorts() = default;

// Makes `end` the forwarded end of `number`. What was waiting for it is returned, to go out after the message that gives it.
std::deque<Message> RemotePorts::attach(const std::shared_ptr<PortEnd>& end, PortId number) {
  ends_[number] = end;
  numberOf_[end.get()] = number;
  auto forward = [this, post = post_, alive = std::weak_ptr(alive_), number](Message m) {
    postGuarded(post, alive, [this, number, m = std::make_shared<Message>(std::move(m))]() mutable { sendOut(number, std::move(*m)); });
  };
  // When nobody has the peer any more, the browser is told. For a peer that is forwarded itself, that is the
  // other side of a relay, which is closed as well.
  if (const auto peer = end->other.lock()) {
    bindings::onRelease(peer, [post = post_, alive = std::weak_ptr(alive_), this, number] {
      postGuarded(post, alive, [this, number] { closeLocal(number); });
    });
  } else {
    // Nobody will ever receive from it. Posted, as the browser must first hear of the number, in sendOut().
    postGuarded(post_, alive_, [this, number] { closeLocal(number); });
  }
  return forwardTo(end, std::move(forward));
}

void RemotePorts::bridge(const std::shared_ptr<PortEnd>& end, PortId number, std::function<void()> onFailed) {
  if (onFailed) onFailed_[number] = std::move(onFailed);
  for (Message& m : attach(end, number)) sendOut(number, std::move(m));
}

std::vector<PortId> RemotePorts::numbersOf(const std::vector<std::shared_ptr<PortEnd>>& ends) {
  std::vector<PortId> numbers;
  numbers.reserve(ends.size());
  for (const std::shared_ptr<PortEnd>& end : ends) {
    // An end that is forwarded already keeps its number.
    if (const auto it = numberOf_.find(end.get()); it != numberOf_.end()) {
      numbers.push_back(it->second);
      continue;
    }
    const PortId number = newNumber();
    // Held back: sent only after the message that carries the number, in releaseDeferred().
    for (Message& m : attach(end, number)) deferred_[number].push_back(std::move(m));
    numbers.push_back(number);
  }
  return numbers;
}

std::vector<std::shared_ptr<PortEnd>> RemotePorts::endsOf(const std::vector<PortId>& numbers) {
  std::vector<std::shared_ptr<PortEnd>> ends;
  ends.reserve(numbers.size());
  for (const PortId number : numbers) {
    auto [stand, end] = makeChannel();
    // A number from the browser is new, and at most once in a message. Otherwise the end gets nothing.
    if (number < kFirstGivenPort || ends_.contains(number)) {
      TWB_LOG(Warning) << "a message with a port that is not new has been dropped";
    } else {
      bridge(stand, number);
    }
    ends.push_back(std::move(end));
  }
  return ends;
}

void RemotePorts::releaseDeferred() {
  // Taken first: sending may attach more ports, and nothing here may touch the map while it is walked.
  auto held = std::exchange(deferred_, {});
  for (auto& [number, messages] : held) {
    for (Message& m : messages) sendOut(number, std::move(m));
  }
}

void RemotePorts::closeNumbers(const std::vector<PortId>& numbers) {
  for (const PortId number : numbers) {
    // What was held for a message that did not go is dropped with it.
    deferred_.erase(number);
    onFailed_.erase(number);
    forget(number);
    send_(ClosePort{.port = number});
  }
}

bool RemotePorts::forget(PortId number) {
  const auto it = ends_.find(number);
  if (it == ends_.end()) return false;
  if (const auto rev = numberOf_.find(it->second.get()); rev != numberOf_.end() && rev->second == number) numberOf_.erase(rev);
  ends_.erase(it);
  return true;
}

void RemotePorts::sendOut(PortId number, Message m) {
  if (!ends_.contains(number)) return;  // closed meanwhile
  SendToPort out{.port = number, .message = {}, .ports = {}};
  // Canvases and streams cannot be taken apart here. The receiver gets a message that it cannot read.
  bool isBroken = !m.contents.empty();
  size_t ports = 0;
  for (const Message::Given& g : m.given) {
    isBroken |= g.canvas != nullptr || g.readable != nullptr || g.writable != nullptr;
    if (g.port) ++ports;
  }
  // The browser refuses more than this, which would end this page as misbehaving.
  isBroken |= m.bytes.size() > kMaxPortMessage || ports > kMaxPortsInMessage;
  std::vector<std::pair<PortId, std::deque<Message>>> waiting;
  if (!isBroken) {
    for (Message::Given& g : m.given) {
      if (!g.port) continue;
      // The number must be there even if the port is nothing any more, or the bytes would point elsewhere.
      const PortId n = ++last_;
      out.ports.push_back(n);
      waiting.emplace_back(n, attach(g.port, n));
    }
    out.message = Bytes::of(std::move(m.bytes));
  }
  send_(std::move(out));
  // What was sent to the new ports before they were handed over goes after the message that gave them.
  for (auto& [n, messages] : waiting) {
    for (Message& w : messages) sendOut(n, std::move(w));
  }
}

void RemotePorts::onPortMessage(const PortMessage& m) {
  if (!ends_.contains(m.port)) return;
  if (m.ports.size() > kMaxPortsInMessage) {
    TWB_LOG(Warning) << "a message with too many ports has been dropped";
    return;
  }
  // The browser gives numbers from kFirstGivenPort on, and never one that is in use.
  for (size_t i = 0; i < m.ports.size(); ++i) {
    const PortId n = m.ports[i];
    const bool isTaken = std::find(m.ports.begin(), m.ports.begin() + static_cast<std::ptrdiff_t>(i), n) != m.ports.begin() + static_cast<std::ptrdiff_t>(i);
    if (n < kFirstGivenPort || ends_.contains(n) || isTaken) {
      TWB_LOG(Warning) << "a message with a port that is not new has been dropped";
      return;
    }
  }
  const auto peer = ends_[m.port]->other.lock();
  Message message;
  // Without bytes that can be read, the receiver gets a message error.
  if (auto bytes = m.message.take(kMaxPortMessage)) message.bytes = std::move(*bytes);
  for (const PortId n : m.ports) {
    auto [stand, end] = makeChannel();
    bridge(stand, n);
    message.given.push_back({.port = end});
  }
  if (peer) sendTo(peer, std::move(message));
}

void RemotePorts::onPortClosed(const PortClosed& m) {
  onFailed_.erase(m.port);
  // The end goes away here, and what is waiting on it with it. Nothing is sent back: the browser knows.
  forget(m.port);
}

void RemotePorts::onWorkerFailed(const WorkerFailed& m) {
  const auto it = onFailed_.find(m.port);
  if (it == onFailed_.end()) return;
  auto failed = std::move(it->second);
  onFailed_.erase(it);
  if (failed) failed();
}

void RemotePorts::closeLocal(PortId number) {
  if (forget(number)) send_(ClosePort{.port = number});
  onFailed_.erase(number);
}

}  // namespace twb::renderer
