#pragma once

#include <string>

#include "base/event_loop.h"
#include "browser/cache_hosts.h"
#include "browser/cache_storage.h"
#include "browser/navigation_answers.h"
#include "browser/network.h"
#include "browser/service_worker_fetcher.h"
#include "browser/service_worker_hosts.h"
#include "browser/service_workers.h"
#include "browser/site_storage.h"
#include "browser/worker_hosts.h"
#include "browser/worker_ports.h"
#include "browser/worker_processes.h"

namespace twb::browser {

// The bodies of answers to navigations: the network gets them, and the service workers are told what the network used.
class NavigationAnswerHost : public NavigationAnswers::Host {
 public:
  NavigationAnswerHost(Network& network, ServiceWorkers& workers) : network_(network), workers_(workers) {}
  void answerData(ipc::NavigationId navigation, ipc::Bytes data) override { network_.answer(navigation, std::move(data)); }
  void answerEnd(ipc::NavigationId navigation, bool isOk) override { network_.answerEnd(navigation, isOk); }
  void pieceUsed(uint32_t asker) override { workers_.tabPieceUsed(asker); }
  void stopAsker(uint32_t asker) override { workers_.removeTabAsker(asker); }
  void endAsker(uint32_t asker) override { workers_.endTabAsker(asker); }

 private:
  Network& network_;
  ServiceWorkers& workers_;
};

// What sites can recognise the user by: one for all normal windows and, while
// there are any, another for all incognito ones.
//
// The members are declared in the order they are made: the ports and processes before the owners that use them, and
// the service workers before the fetcher, so that they are destroyed in the other order.
struct Session {
  // Without directories it keeps everything in memory.
  Session(Browser& browser, const std::string& networkDirectory, const std::string& cacheDirectory,
          const std::string& storageDirectory, const std::string& serviceWorkersDirectory,
          const std::string& cachesDirectory);
  // Cancels the timer of the service workers: nothing of them is called after the session is gone.
  ~Session();
  Session(const Session&) = delete;
  Session& operator=(const Session&) = delete;

  // Arms the one timer of the service workers and their script fetches, for the earliest of the times they need.
  void scheduleServiceWorkers();

 private:
  Browser& browser_;

 public:
  Network network;
  SiteStorage storage;
  WorkerPorts ports;
  WorkerProcesses processes;
  WorkerHosts workers;
  ServiceWorkerHosts serviceHosts;
  ServiceWorkers serviceWorkers;
  ServiceWorkerFetcher serviceFetcher;
  NavigationAnswerHost answerHost;
  NavigationAnswers navigationAnswers;
  CacheHosts cacheHosts;
  CacheStorage caches;

 private:
  EventLoop::TimerId serviceTimer_ = 0;
};

}  // namespace twb::browser
