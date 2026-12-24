#pragma once

#include <string>

#include "browser/network.h"
#include "browser/site_storage.h"

namespace twb::browser {

// What sites can recognise the user by: one for all normal windows and, while
// there are any, another for all incognito ones.
struct Session {
  // Without directories it keeps everything in memory.
  Session(Browser& browser, const std::string& networkDirectory, const std::string& cacheDirectory,
          const std::string& storageDirectory)
      : network(browser, networkDirectory, cacheDirectory), storage(storageDirectory) {}

  Network network;
  SiteStorage storage;
};

}  // namespace twb::browser
