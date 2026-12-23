#pragma once

#include <functional>
#include <memory>
#include <unordered_map>

#include "base/event_loop.h"
#include "ipc/channel.h"
#include "ipc/network_messages.h"
#include "net/transport.h"
#include "network/loader.h"

namespace twb::network {

class Client;

// The work of the network process: loads pages for the browser, and what
// belongs to a page for the renderer that has it.
class Service {
 public:
  // The loop and the transport must outlive the service.
  Service(EventLoop& loop, net::Transport& transport, UniqueFd browser,
          std::function<void()> onBrowserGone);
  ~Service();
  Service(const Service&) = delete;
  Service& operator=(const Service&) = delete;

 private:
  class Navigation;

  void on(ipc::AddClient m);
  void on(ipc::Navigate m);
  void on(ipc::Deliver m);
  void on(ipc::CancelNavigation m);

  EventLoop& loop_;
  net::Transport& transport_;
  std::unordered_map<ipc::ClientId, std::unique_ptr<Client>> clients_;
  std::unordered_map<ipc::NavigationId, std::unique_ptr<Navigation>> navigations_;
  ipc::Channel<ipc::BrowserToNetwork, ipc::NetworkToBrowser> browser_;
};

}  // namespace twb::network
