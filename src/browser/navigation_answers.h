#pragma once

#include <cstddef>
#include <cstdint>
#include <functional>
#include <map>

#include "browser/service_fetches.h"
#include "ipc/network_messages.h"

namespace twb::browser {

// The bodies of navigations that a service worker answers, relayed from the worker to the network. A body lives on
// after the tab has moved on: it ends with its End, with the cancel or failure of its navigation at the network, when
// the page it was delivered to is gone, or when the network process is. Without processes: unit tested.
class NavigationAnswers {
 public:
  class Host {
   public:
    virtual ~Host() = default;
    virtual void answerData(ipc::NavigationId navigation, ipc::Bytes data) = 0;
    virtual void answerEnd(ipc::NavigationId navigation, bool isOk) = 0;
    // A piece of the body was used by the network: the worker is told.
    virtual void pieceUsed(uint32_t asker) = 0;
    // The body stops before its end: the worker is told to stop, and nothing more goes to the receiver.
    virtual void stopAsker(uint32_t asker) = 0;
    // The body is over: nothing more goes to the receiver.
    virtual void endAsker(uint32_t asker) = 0;
  };

  explicit NavigationAnswers(Host& host) : host_(host) {}

  // The response of `asker` is the navigation's: from now on its body is relayed to the navigation.
  void start(ipc::NavigationId navigation, uint32_t asker);
  // The receiver of a fetch of the service workers, for a relayed body.
  std::function<void(ServiceFetches::ToAsker)> receiver(uint32_t asker);
  // The network delivers the navigation to a page, which is `client`.
  void delivered(ipc::NavigationId navigation, uint32_t client);
  // The network has used a piece of the navigation's body.
  void used(ipc::NavigationId navigation);
  // The navigation is cancelled, or failed, at the network.
  void ended(ipc::NavigationId navigation);
  // The page `client` is gone: the bodies delivered to it stop.
  void clientGone(uint32_t client);
  // The network process is gone: every body stops.
  void networkGone();
  // The number of bodies that are relayed.
  size_t size() const { return byAsker_.size(); }

 private:
  struct Relay {
    ipc::NavigationId navigation = 0;
    uint32_t client = 0;  // the page it was delivered to, or zero
  };
  void on(uint32_t asker, ServiceFetches::ToAsker message);
  // Ends a relay: the worker is told to stop, unless the body has ended already.
  void stop(uint32_t asker);
  void forget(uint32_t asker);

  Host& host_;
  std::map<uint32_t, Relay> byAsker_;
  std::map<ipc::NavigationId, uint32_t> byNavigation_;
};

}  // namespace twb::browser
