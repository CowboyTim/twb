#pragma once

#include <cstdint>
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <string>
#include <utility>
#include <vector>

#include "browser/worker_ports.h"
#include "ipc/messages.h"

namespace twb::browser {

class Browser;
class Session;
class Tab;

// The shared workers of one session. Each runs in a worker host: a renderer with an empty page at the address
// of its script, which pages cannot see. Pages and hosts exchange messages through ports that this passes on
// without reading them. Hosts end when no page is connected to them any more, and when they fail.
//
// Every entry point takes the id of the process that sent the message. Nothing keeps a pointer to a page
// or host: both are found again by their id, as the page or host may be gone after any call.
class WorkerHosts {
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
  struct Host;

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
  };
  // Creates a host for the script, and returns its id, or zero if it cannot be started.
  uint32_t launch(Spec spec);
  Host* findHost(uint32_t id);
  Host* findKnownHost(const std::string& origin, const std::string& url, const std::string& name);
  // Connects the page's port to the host, which gets a new number. False if there are too many ports.
  bool attach(Host& host, uint32_t page, ipc::PortId port);
  // How many messages wait for this process, or nothing if it is not there.
  std::optional<size_t> queued(uint32_t process);
  // Ends the host. Each page that connected to it is told, unless it is told already: that it has failed, if `failed`.
  void endHost(uint32_t id, bool failed);
  void onHostMessage(uint32_t id, ipc::RendererToBrowser m);
  template <typename T> void onHostMessage(uint32_t id, T&&) { endHost(id, true); }
  void onHostMessage(uint32_t, ipc::Loaded) {}
  void onHostMessage(uint32_t, ipc::Painted) {}
  void onHostMessage(uint32_t, ipc::TitleChanged) {}
  void onHostMessage(uint32_t id, ipc::ConnectWorker m);
  void onHostMessage(uint32_t id, ipc::SendToPort m);
  void onHostMessage(uint32_t id, ipc::ClosePort m);
  void onHostMessage(uint32_t id, ipc::WorkerGone m);
  void onHostMessage(uint32_t id, ipc::ConsoleMessage m);
  void onHostMessage(uint32_t id, ipc::Broadcast m);
  // Takes the link at `end` away, and tells the other end that it is closed.
  void close(WorkerPorts::End end);
  void scheduleEnd(Host& host);
  // Sends to a host or to a page of this session. False if there is none.
  bool sendTo(uint32_t process, ipc::BrowserToRenderer m);
  // The tab that has this page, in this session.
  Tab* tabOf(uint32_t process);

  Browser& browser_;
  Session& session_;
  WorkerPorts ports_;
  std::map<uint32_t, std::shared_ptr<Host>> hosts_;
  // Per receiving process: the large messages that may still wait in its channel. Zero while it has none queued.
  std::map<uint32_t, size_t> largeWaiting_;
};

}  // namespace twb::browser
