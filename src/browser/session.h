#pragma once

#include <string>

#include "browser/network.h"
#include "browser/site_storage.h"
#include "browser/worker_hosts.h"

namespace twb::browser {

// What sites can recognise the user by: one for all normal windows and, while
// there are any, another for all incognito ones.
struct Session {
  // Without directories it keeps everything in memory.
  Session(Browser& browser, const std::string& networkDirectory, const std::string& cacheDirectory,
          const std::string& storageDirectory)
      : network(browser, networkDirectory, cacheDirectory, [this] { workers.endAll(); }),
        storage(storageDirectory),
        workers(browser, *this) {}

  Network network;
  SiteStorage storage;
  WorkerHosts workers;
};

}  // namespace twb::browser
