#pragma once

#include <functional>
#include <memory>
#include <unordered_map>

#include "ipc/channel.h"
#include "ipc/network_messages.h"
#include "network/download.h"
#include "network/loader.h"

namespace twb::network {

class Client;

// The work of the network process: loads pages for the browser, and what
// belongs to a page for the renderer that has it.
class Service {
 public:
  // The session must outlive the service.
  Service(Session& session, UniqueFd browser, std::function<void()> onBrowserGone);
  ~Service();
  Service(const Service&) = delete;
  Service& operator=(const Service&) = delete;

 private:
  class Navigation;

  void on(ipc::AddClient m);
  void on(ipc::Navigate m);
  void on(ipc::Deliver m);
  void on(ipc::SaveNavigation m);
  void on(ipc::CancelNavigation m);
  void on(ipc::SetCookiePolicy m);
  void on(ipc::HostPage m);
  void on(ipc::ClearData m);

  Session& session_;
  std::unordered_map<ipc::ClientId, std::unique_ptr<Client>> clients_;
  std::unordered_map<ipc::NavigationId, std::unique_ptr<Navigation>> navigations_;
  std::unordered_map<ipc::NavigationId, std::unique_ptr<Download>> downloads_;
  ipc::NavigationId lastFound_ = ipc::kFirstFound;
  ipc::Channel<ipc::BrowserToNetwork, ipc::NetworkToBrowser> browser_;
};

}  // namespace twb::network
