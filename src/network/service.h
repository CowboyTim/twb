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
  void on(ipc::ClearData m);
  void on(ipc::NavigationAnswerData m);
  void on(ipc::NavigationAnswerEnd m);
  // The answer of a navigation is wrong, or the browser has sent more than it may: the navigation fails.
  void abortAnswer(ipc::NavigationId id, const std::string& why);

  Session& session_;
  std::unordered_map<ipc::ClientId, std::unique_ptr<Client>> clients_;
  std::unordered_map<ipc::NavigationId, std::unique_ptr<Navigation>> navigations_;
  std::unordered_map<ipc::NavigationId, std::unique_ptr<Download>> downloads_;
  // The bodies of the answers that navigations have, until their end. They go on after a page is delivered or saved.
  std::unordered_map<ipc::NavigationId, std::shared_ptr<AnswerFeed>> answers_;
  ipc::NavigationId lastFound_ = ipc::kFirstFound;
  ipc::Channel<ipc::BrowserToNetwork, ipc::NetworkToBrowser> browser_;
  // Reset first when the service is destroyed, so that no acknowledgement goes to the browser after that.
  std::shared_ptr<int> alive_ = std::make_shared<int>(0);
};

}  // namespace twb::network
