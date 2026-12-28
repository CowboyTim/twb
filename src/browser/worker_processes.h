#pragma once

#include <cstddef>
#include <cstdint>
#include <deque>
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <string>
#include <utility>
#include <vector>

#include "base/event_loop.h"
#include "base/unique_fd.h"
#include "browser/port_router.h"
#include "browser/worker_ports.h"
#include "ipc/channel.h"
#include "ipc/messages.h"
#include "sandbox/process.h"

namespace twb::browser {

class Browser;
struct Session;
class Tab;

// The worker host processes of one session, for every kind of worker: a renderer with an empty page, and a decoder,
// with a channel to each and a network client of their own. The message ports of the session are in one WorkerPorts,
// as a page's port may go to either kind. What the common messages do (ports, broadcasts, console) is done here; the
// owner of a process gets the rest.
//
// Every entry point takes the id of a process, which may be gone after any call: nothing keeps a pointer to a process
// beyond a call, except the shared_ptr that a process holds while it ends.
class WorkerProcesses : private PortSink {
 public:
  // Gets the messages of a process that are not handled here. Called only for a process that is there; the owner
  // ends the process if the message is not one that it may send.
  class Owner {
   public:
    virtual ~Owner() = default;
    virtual void onMessage(uint32_t process, ipc::RendererToBrowser m) = 0;
    // The process has ended, for any reason: it is gone from the processes already.
    virtual void onEnded(uint32_t, bool) {}
  };

  // Who a process is, as its network client sees it.
  struct Identity {
    std::string origin, url, pageUrl, name;
    bool isModule = false;
    uint8_t credentials = 0;
    bool isOpaque = false;  // of a data: address: its origin is its own
  };

  struct Process {
    uint32_t id = 0;
    Owner* owner = nullptr;
    std::string origin, url, name;
    bool isModule = false;
    uint8_t credentials = 0;
    bool isOpaque = false;
    // The pages that connected, with their own ports, until they are gone or told that the process failed.
    std::set<std::pair<uint32_t, ipc::PortId>> pages;
    EventLoop::TimerId endTimer = 0;  // while it waits to end
    std::unique_ptr<sandbox::Process> process, decoder;
    std::unique_ptr<ipc::Channel<ipc::RendererToBrowser, ipc::BrowserToRenderer>> channel;
  };

  WorkerProcesses(Browser& browser, Session& session, WorkerPorts& ports);
  // Ends all processes at once: the loop may be gone by then.
  ~WorkerProcesses();
  WorkerProcesses(const WorkerProcesses&) = delete;
  WorkerProcesses& operator=(const WorkerProcesses&) = delete;

  // Starts a process whose messages go to `owner`. The renderer's ends of its network and decoder sockets are
  // returned in `network` and `decoder`, for the owner's start message. Returns 0 if the browser is quitting.
  uint32_t launch(const Identity& identity, Owner& owner, UniqueFd& network, UniqueFd& decoder);
  Process* find(uint32_t id);
  std::vector<uint32_t> ids() const;
  // The tab that has this page, in this session.
  Tab* tabOf(uint32_t process);
  // Whether a worker host is of this origin: an opaque one has none.
  bool ownsOrigin(uint32_t id, const std::string& origin);
  // Sends to a process of this session, or to a page of it. False if there is none.
  bool sendTo(uint32_t process, ipc::BrowserToRenderer m);
  // How many messages wait for the process, or nothing if it is not there.
  std::optional<size_t> queued(uint32_t process) override;
  // Ends the process: its ports are closed, and the pages that connected to it are told, with WorkerFailed if
  // `failed`. The process is destroyed later, from the loop, so that this may be called from its own callbacks.
  void endProcess(uint32_t id, bool failed);
  // Ends every process, for instance when scripts are switched off.
  void endAll();

  // A message of a process that the common part handles. False: the process misbehaved, and the caller ends it.
  bool sendToPort(uint32_t from, ipc::SendToPort m);
  bool closePort(uint32_t from, ipc::ClosePort m);
  // The ports of a message that arrives from `process`, for a receiver that is not there yet; see PortRouter.
  bool holdPorts(uint32_t process, const std::vector<uint32_t>& ports);
  // Links held ports of `from` with new numbers of `to`; see PortRouter. Sends what it held back once flushPassed()
  // is called, right after the message that carries the ports.
  std::vector<ipc::PortId> passPorts(uint32_t from, const std::vector<uint32_t>& ports, uint32_t to);
  void flushPassed();
  // The ports of a message that will not be sent: they are closed, and what waits for them is dropped.
  void dropPorts(uint32_t process, const std::vector<uint32_t>& ports);
  // Every port of a page is closed, as the page is gone. Its connections to processes are told here.
  void pageGone(uint32_t page);
  // Passes a broadcast on to the processes of the origin, other than `from`.
  void onBroadcast(uint32_t from, const std::string& origin, const std::string& name, const std::string& message);

 private:
  void receive(uint32_t id, ipc::RendererToBrowser m);
  // PortSink: the messages of the routing go to the processes and pages of the session.
  void send(uint32_t process, ipc::BrowserToRenderer m) override;
  void misbehaved(uint32_t process) override;

  Browser& browser_;
  Session& session_;
  PortRouter router_;
  std::map<uint32_t, std::shared_ptr<Process>> processes_;
};

}  // namespace twb::browser
