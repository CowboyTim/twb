#pragma once

#include <functional>
#include <memory>
#include <string>
#include <unordered_map>
#include <vector>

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
  // `onProcessGone` is called each time the process has ended, after its navigations have failed.
  Network(Browser& browser, std::string dataDirectory, std::string cacheDirectory, std::function<void()> onProcessGone);

  struct Handler {
    std::function<void(ipc::NavigationReady)> onReady;
    std::function<void(ipc::NavigationFailed)> onFailed;
  };
  // Told about the answers of navigations (those a service worker gives): a piece of one has been used, or the
  // navigation is cancelled or failed, so that its body ends.
  void setAnswerObservers(std::function<void(ipc::NavigationId)> used, std::function<void(ipc::NavigationId)> ended);
  // Calls one of the handlers later, unless the navigation is cancelled.
  ipc::NavigationId navigate(ipc::Navigate request, Handler handler);
  void cancel(ipc::NavigationId id);
  void deliver(ipc::NavigationId id, ipc::ClientId client);
  // The body of the answer that the request came with: at most kServiceFetchWindow pieces may wait for a used.
  void answer(ipc::NavigationId id, ipc::Bytes data);
  void answerEnd(ipc::NavigationId id, bool isOk);
  struct SaveHandler {
    std::function<void(uint64_t received)> onProgress;
    std::function<void(uint64_t received, const std::string& error)> onEnd;  // unless it is cancelled
  };
  // Writes the response of a navigation into a file.
  void save(ipc::NavigationId id, UniqueFd file, SaveHandler handler);
  // A worker host gives its page with the client: `page` is its address (none for a tab's client).
  void addClient(ipc::ClientId client, UniqueFd channel, std::vector<std::string> page = {}, bool isOpaque = false);

  void applySettings();
  void clear(bool cookies, bool cache);

 private:
  void send(ipc::BrowserToNetwork m);
  void start();

  void on(ipc::NavigationReady m);
  void on(ipc::NavigationFailed m);
  void on(ipc::ClientMisbehaved m);
  void on(ipc::DataCleared) {}
  void on(ipc::DownloadFound m);
  void on(ipc::SaveProgress m);
  void on(ipc::SaveEnded m);
  void on(ipc::NavigationAnswerUsed m);

  Browser& browser_;
  const std::string dataDirectory_, cacheDirectory_;
  const std::function<void()> onProcessGone_;
  std::unordered_map<ipc::NavigationId, Handler> navigations_;
  std::unordered_map<ipc::NavigationId, SaveHandler> saves_;
  std::function<void(ipc::NavigationId)> answerUsed_, answerEnded_;
  std::unique_ptr<sandbox::Process> process_;
  std::unique_ptr<ipc::Channel<ipc::NetworkToBrowser, ipc::BrowserToNetwork>> channel_;
};

}  // namespace twb::browser
