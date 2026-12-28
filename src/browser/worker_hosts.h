#pragma once

#include <cstdint>
#include <string>
#include <vector>

#include "browser/worker_ports.h"
#include "browser/worker_processes.h"
#include "ipc/messages.h"

namespace twb::browser {

class Browser;
struct Session;

// The shared workers of one session. Each runs in a worker host: a renderer with an empty page at the address
// of its script, which pages cannot see. Pages and hosts exchange messages through ports that this passes on
// without reading them (WorkerProcesses does that, for service workers as well). Hosts end when no page is
// connected to them any more, and when they fail.
//
// Every entry point takes the id of the process that sent the message. Nothing keeps a pointer to a page
// or host: both are found again by their id, as the page or host may be gone after any call.
class WorkerHosts : private WorkerProcesses::Owner {
 public:
  WorkerHosts(Browser& browser, Session& session);
  // Ends all hosts.
  ~WorkerHosts();
  WorkerHosts(const WorkerHosts&) = delete;
  WorkerHosts& operator=(const WorkerHosts&) = delete;

  // Each returns false if the page has misbehaved, and the caller ends it.
  bool connect(uint32_t page, const std::string& origin, ipc::ConnectWorker m);
  bool sendToPort(uint32_t from, ipc::SendToPort m);
  bool closePort(uint32_t from, ipc::ClosePort m);

  // A page is gone: its ports are closed, and the hosts it was connected to may end.
  void onPageGone(uint32_t page);
  // Passes a broadcast on to the hosts of the origin, other than `from`.
  void onBroadcast(uint32_t from, const std::string& origin, const std::string& name, const std::string& message);
  // Ends every host, for instance when scripts are switched off.
  void endAll();

 private:
  // What a host is started with. The script of a blob: or data: address is given by its page, or decoded
  // by the host itself; `origin` is the key, which for an opaque host is that of the page.
  struct Spec {
    std::string origin, url, name, pageUrl;
    bool isModule = false;
    uint8_t credentials = 0;
    bool isOpaque = false;
    ipc::Bytes source;
    std::string mimeType;
    std::vector<ipc::PolicyText> policies;
    url::ReferrerPolicy referrerPolicy = url::ReferrerPolicy::Default;
  };
  // Creates a host for the script, and returns its id, or zero if it cannot be started.
  uint32_t launch(Spec spec);
  WorkerProcesses::Process* findKnownHost(const std::string& origin, const std::string& url, const std::string& name);
  // Connects the page's port to the host, which gets a new number. False if there are too many ports.
  bool attach(WorkerProcesses::Process& host, uint32_t page, ipc::PortId port);
  // The hosts of this session, which are not the other kind.
  size_t hostCount();
  // A host that no page is connected to any more ends, after a while.
  void scheduleEnd(WorkerProcesses::Process& host);

  // WorkerProcesses::Owner: the messages of a host that are not the common ones.
  void onMessage(uint32_t id, ipc::RendererToBrowser m) override;

  Browser& browser_;
  Session& session_;
  WorkerPorts& ports_;
  WorkerProcesses& processes_;
};

}  // namespace twb::browser
