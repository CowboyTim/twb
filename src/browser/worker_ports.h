#pragma once

#include <cstddef>
#include <cstdint>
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

 private:
  struct Counters {
    ipc::PortId highestClaimed = 0;
    ipc::PortId nextGiven = ipc::kFirstGivenPort;
    size_t open = 0;
  };

  std::map<End, Link> links_;
  std::unordered_map<uint32_t, Counters> counters_;
};

}  // namespace twb::browser
