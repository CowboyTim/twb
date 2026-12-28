#include "browser/session.h"

#include <chrono>
#include <cstdint>

#include "browser/browser.h"
#include "browser/service_worker_running.h"

namespace twb::browser {

Session::Session(Browser& browser, const std::string& networkDirectory, const std::string& cacheDirectory,
                 const std::string& storageDirectory, const std::string& serviceWorkersDirectory,
                 const std::string& cachesDirectory)
    : browser_(browser),
      network(browser, networkDirectory, cacheDirectory, [this] { workers.endAll(); }),
      storage(storageDirectory),
      processes(browser, *this, ports),
      workers(browser, *this),
      serviceHosts(browser, processes),
      serviceWorkers(serviceHosts, serviceWorkersDirectory),
      serviceFetcher(
          browser,
          [this](ipc::ClientId client, UniqueFd socket, const std::string& origin) {
            network.addClient(client, std::move(socket), {origin});
          },
          serviceWorkers),
      cacheHosts(processes),
      caches(cacheHosts, cachesDirectory) {
  serviceHosts.bind(serviceWorkers, serviceFetcher, [this] { scheduleServiceWorkers(); });
  serviceFetcher.onChange([this] { scheduleServiceWorkers(); });
}

Session::~Session() {
  if (serviceTimer_) browser_.loop().cancelTimer(serviceTimer_);
}

void Session::scheduleServiceWorkers() {
  if (serviceTimer_) {
    browser_.loop().cancelTimer(serviceTimer_);
    serviceTimer_ = 0;
  }
  const int64_t delay = serviceTimerDelay(serviceWorkers.nextTimer(), serviceFetcher.nextTimer(), currentTime().steady);
  if (delay < 0) return;
  serviceTimer_ = browser_.loop().addTimer(std::chrono::milliseconds(delay), [this] {
    serviceTimer_ = 0;
    const Time now = currentTime();
    serviceWorkers.timePasses(now);
    serviceFetcher.timePasses(now);
    scheduleServiceWorkers();
  });
}

}  // namespace twb::browser
