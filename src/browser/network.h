#pragma once

#include <functional>
#include <memory>
#include <string>
#include <unordered_map>

#include "ipc/channel.h"
#include "ipc/network_messages.h"
#include "sandbox/process.h"

namespace twb::browser {

class Browser;

// A network process with its cookies and cache: one for all normal windows and,
// while there are any, another for all incognito ones. It is started when
// needed, also after a crash.
class Network {
 public:
  // Without directories it keeps everything in memory.
  Network(Browser& browser, std::string dataDirectory, std::string cacheDirectory);

  struct Handler {
    std::function<void(ipc::NavigationReady)> onReady;
    std::function<void(ipc::NavigationFailed)> onFailed;
  };
  // Calls one of the handlers later, unless the navigation is cancelled.
  ipc::NavigationId navigate(ipc::Navigate request, Handler handler);
  void cancel(ipc::NavigationId id);
  void deliver(ipc::NavigationId id, ipc::ClientId client);
  void addClient(ipc::ClientId client, UniqueFd channel);

  void applySettings();
  void clear(bool cookies, bool cache);

 private:
  void send(ipc::BrowserToNetwork m);
  void start();

  void on(ipc::NavigationReady m);
  void on(ipc::NavigationFailed m);
  void on(ipc::ClientMisbehaved m);
  void on(ipc::DataCleared) {}

  Browser& browser_;
  const std::string dataDirectory_, cacheDirectory_;
  std::unordered_map<ipc::NavigationId, Handler> navigations_;
  std::unique_ptr<sandbox::Process> process_;
  std::unique_ptr<ipc::Channel<ipc::NetworkToBrowser, ipc::BrowserToNetwork>> channel_;
};

}  // namespace twb::browser
