#pragma once

#include <cstddef>
#include <cstdint>
#include <deque>
#include <map>
#include <optional>
#include <unordered_map>
#include <utility>
#include <vector>

#include "ipc/messages.h"

namespace twb::browser {

// The message ports of one session, as the browser process knows them. Each end
// belongs to a process: a page or a worker host, numbered with ids from
// Browser::newId(). Two ends that are paired pass messages to each other, which
// the browser forwards without reading them. Pure data: no process is touched.
class WorkerPorts {
 public:
  struct End {
    uint32_t process = 0;
    ipc::PortId port = 0;
    auto operator<=>(const End&) const = default;
  };
  struct Link {
    End peer;
    bool isConnection = false;  // made by a page's SharedWorker, between a page and a host
  };

  // Whether `port` is a new number that the process chooses for a port of its own. These rise, and
  // are below kFirstGivenPort.
  bool claim(uint32_t process, ipc::PortId port);
  // Whether `port` was a number of this process that is not open any more: it was claimed or given and
  // has been closed. False for numbers that never were.
  bool wasClosed(uint32_t process, ipc::PortId port) const;
  // A new number, from kFirstGivenPort on, for a port that comes to this process. Zero if there are no
  // more numbers.
  ipc::PortId give(uint32_t process);

  void pair(End a, End b, bool isConnection);
  // The other end of an open port.
  std::optional<Link> find(End end) const;
  // Takes both ends out. Returns the other one.
  std::optional<Link> remove(End end);
  // Takes out every port of the process, and the other ends with them.
  std::vector<std::pair<End, Link>> removeAll(uint32_t process);
  size_t openCount(uint32_t process) const;

  // A port that travels with a message which is not sent yet, to a service worker that is not running, say. It is
  // claimed, but has no other end yet: what is sent to it waits here, in order, until it is linked (take()).
  void hold(End end);
  bool isHeld(End end) const;
  // Keeps a message that was sent to a held end. It counts against the process that sent it, see waitingOf().
  void wait(End end, ipc::SendToPort m);
  bool isHeldClosed(End end) const;
  // The port was closed while it is held: it closes once what waits for it has been passed on.
  void closeHeld(End end);
  struct Held {
    std::vector<ipc::SendToPort> waiting;  // in order
    bool closed = false;
  };
  // Takes a held end out, with what waited for it. Empty if the end is not held.
  Held take(End end);
  // The held ends of a process, in order.
  std::vector<End> heldOf(uint32_t process) const;
  // Drops the counters of a process that is gone, once none of its ports is open. Kept while it is there, as its
  // numbers must keep rising.
  void forget(uint32_t process);
  bool hasCounters(uint32_t process) const;
  // Whether no link, held end or waiting message is kept.
  bool holdsNothing() const;
  // The messages that wait for the held ends of a process, and how many of them are large.
  size_t waitingOf(uint32_t process) const;
  size_t largeWaitingOf(uint32_t process) const;

 private:
  struct Counters {
    ipc::PortId highestClaimed = 0;
    ipc::PortId nextGiven = ipc::kFirstGivenPort;
    size_t open = 0;
  };
  struct Waiting {
    size_t messages = 0, large = 0;
  };

  std::map<End, Link> links_;
  std::unordered_map<uint32_t, Counters> counters_;
  // Kept apart from counters_: a process that is gone may still have a message waiting for its ports.
  std::map<End, Held> held_;
  std::unordered_map<uint32_t, Waiting> waiting_;
};

}  // namespace twb::browser
