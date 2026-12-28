#pragma once

#include <cstdint>
#include <string>

#include "browser/cache_storage.h"
#include "ipc/messages.h"

namespace twb::browser {

class WorkerProcesses;

// The processes of the Cache API: a page is told by its tab, and a worker host by its own origin. The calls go to the
// session's CacheStorage, which needs nothing of the processes itself.
class CacheHosts : public CacheStorage::Host {
 public:
  explicit CacheHosts(WorkerProcesses& processes) : processes_(processes) {}

  bool mayUseCaches(uint32_t process, const std::string& origin) override;
  size_t queued(uint32_t process) override;
  void send(uint32_t process, ipc::BrowserToRenderer message) override;

 private:
  WorkerProcesses& processes_;
};

}  // namespace twb::browser
