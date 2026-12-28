#include "browser/cache_hosts.h"

#include "browser/tab.h"
#include "browser/worker_processes.h"

namespace twb::browser {

bool CacheHosts::mayUseCaches(uint32_t process, const std::string& origin) {
  // A page's origin must be secure and of the site of its tab, as for service workers.
  if (Tab* tab = processes_.tabOf(process)) return tab->mayHaveServiceWorkers(process, origin);
  return processes_.ownsOrigin(process, origin);
}

size_t CacheHosts::queued(uint32_t process) { return processes_.queued(process).value_or(0); }

void CacheHosts::send(uint32_t process, ipc::BrowserToRenderer message) {
  processes_.sendTo(process, std::move(message));
}

}  // namespace twb::browser
