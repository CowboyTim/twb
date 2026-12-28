#pragma once

#include <cstddef>
#include <cstdint>
#include <deque>
#include <map>
#include <optional>
#include <utility>
#include <vector>

#include "browser/worker_ports.h"
#include "ipc/messages.h"

namespace twb::browser {

// Per process, as many ports as are open at once; beyond that a connection fails, and the ports that come along are closed.
inline constexpr size_t kMaxPorts = 1000;

// What the router sends to: the processes and pages of a session. WorkerProcesses is the one that is used; a test
// implements it, so that the routing runs without processes.
class PortSink {
 public:
  virtual ~PortSink() = default;
  // Sends to a process or page. Nothing is sent to one that is not there.
  virtual void send(uint32_t process, ipc::BrowserToRenderer m) = 0;
  // How many messages wait for the process, or nothing if it is not there.
  virtual std::optional<size_t> queued(uint32_t process) = 0;
  // The process sent a message that may not be sent: it is to be ended.
  virtual void misbehaved(uint32_t process) = 0;
};

// Routes the messages of message ports between the processes of a session, on the ports of a WorkerPorts. A port
// that travels with a message is held until the message is passed on to a receiver (passPorts()); the messages sent
// on it meanwhile wait, in order, and go on after the carrying message (flushPassed()).
class PortRouter {
 public:
  PortRouter(WorkerPorts& ports, PortSink& sink);

  // A message of a process that the common part handles. False: the process misbehaved, and the caller ends it.
  bool sendToPort(uint32_t from, ipc::SendToPort m);
  bool closePort(uint32_t from, ipc::ClosePort m);
  // The ports of a message that arrives from `process`, for a receiver that is not there yet. They are claimed here,
  // and False if they are not numbers that may come: the process misbehaved.
  bool holdPorts(uint32_t process, const std::vector<uint32_t>& ports);
  // Links held ports of `from` with new numbers of `to`, which are returned: 0 for a port that cannot be linked, which
  // is then closed. What was sent to these ports meanwhile goes on after the message that carries them, once
  // flushPassed() is called. Nothing is linked to a receiver that is not there.
  std::vector<ipc::PortId> passPorts(uint32_t from, const std::vector<uint32_t>& ports, uint32_t to);
  // Sends what passPorts() held back, in order. The caller calls it right after the message that carries the ports.
  void flushPassed();
  // The ports of a message that will not be sent: they are closed, and what waits for them is dropped.
  void dropPorts(uint32_t process, const std::vector<uint32_t>& ports);
  // The process or page is gone. Its links are taken out and returned, for the caller to tell their peers. Its held
  // ports are closed, so that what waits for them still goes out once they are passed on, and then they close.
  std::vector<std::pair<WorkerPorts::End, WorkerPorts::Link>> gone(uint32_t process);

 private:
  // Sends a message whose ports are claimed. False if the sender misbehaved. A message to a held port waits.
  bool route(uint32_t from, ipc::SendToPort m);
  // Links a port of `from` with `number` of `to`. What waited for the port is passed on after this, in order.
  void linkPort(uint32_t from, ipc::PortId port, uint32_t to, ipc::PortId number);
  // Refuses the ports of a message that is not sent: see the definition.
  void refuse(uint32_t from, const std::vector<ipc::PortId>& ports);
  // Closes a held port and what waits for it, and the ports that those messages carry, without recursion.
  void dropHeld(WorkerPorts::End first);
  // Takes the link at `at` away, and tells the other end that it is closed.
  void close(WorkerPorts::End at);

  WorkerPorts& ports_;
  PortSink& sink_;
  // Per receiving process: the large messages that may still wait in its channel. Zero while it has none queued.
  std::map<uint32_t, size_t> largeWaiting_;
  // Messages to be routed after the message that carries their ports, in order; a close is a message with `closes`.
  struct Pending {
    uint32_t from = 0;
    ipc::SendToPort message;
    bool closes = false;
  };
  std::deque<Pending> passed_;
};

}  // namespace twb::browser
