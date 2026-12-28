#pragma once

#include <cstddef>
#include <cstdint>
#include <deque>
#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <vector>

#include "browser/service_worker_running.h"
#include "browser/service_workers.h"
#include "browser/worker_processes.h"
#include "ipc/messages.h"
#include "ipc/service_worker_messages.h"

namespace twb::browser {

class Browser;
class ServiceWorkerFetcher;

// The worker hosts of a session that run at once. A further start waits its turn.
inline constexpr size_t kMaxServiceWorkerHosts = 50;
inline constexpr size_t kMaxWaitingStarts = 1000;
inline constexpr size_t kMaxWaitingStartBytes = size_t{64} << 20;  // of the scripts that wait, which are copies

// The processes of the service workers of one session: the Host of ServiceWorkers, with real processes. Each running
// version has a worker host of its own; its ports and messages are WorkerProcesses'.
class ServiceWorkerHosts : public ServiceWorkers::Host, private WorkerProcesses::Owner {
 public:
  ServiceWorkerHosts(Browser& browser, WorkerProcesses& processes);
  ServiceWorkerHosts(const ServiceWorkerHosts&) = delete;
  ServiceWorkerHosts& operator=(const ServiceWorkerHosts&) = delete;

  // The state that the hosts report to, and the fetcher of the scripts. They are made after this object, so they are
  // given here, before any call.
  // `changed` is called after each entry from the outside (a message, an exit, a task): the state may have changed.
  void bind(ServiceWorkers& workers, ServiceWorkerFetcher& fetcher, std::function<void()> changed);

  // ServiceWorkers::Host
  void fetchScript(JobId job, const std::string& origin, const std::string& url, ScriptType type, RegistrationId registration,
                   bool bypassCache, bool bypassCacheForImports) override;
  void startWorker(VersionId version, ipc::StartServiceWorker message, std::vector<ipc::StoredImport> imports) override;
  void endWorker(VersionId version) override;
  void toDocument(uint32_t process, uint32_t document, ipc::BrowserToRenderer message) override;
  void toProcess(uint32_t process, ipc::BrowserToRenderer message) override;
  void toWorker(VersionId version, ipc::BrowserToRenderer message) override;
  uint32_t processOf(VersionId version) override;
  bool mayHaveWorkers(uint32_t process, uint32_t document, const std::string& url) override;
  void clientState(uint32_t process, uint32_t document, bool& isVisible, bool& isFocused) override;
  bool holdPorts(uint32_t process, const std::vector<uint32_t>& ports) override;
  std::vector<ipc::PortId> passPorts(uint32_t fromProcess, const std::vector<uint32_t>& ports, uint32_t toProcess) override;
  void dropPorts(uint32_t process, const std::vector<uint32_t>& ports) override;

 private:
  // A start that waits for room: its message without descriptors, and its imports.
  struct Start {
    uint64_t number = 0;  // of StartNumbers: the start is stale once a newer one of its version is asked
    ipc::StartServiceWorker message;
    std::vector<ipc::StoredImport> imports;
  };

  // WorkerProcesses::Owner
  void onMessage(uint32_t process, ipc::RendererToBrowser m) override;
  void onEnded(uint32_t process, bool failed) override;
  // Handles a message of the worker of `version`. False if the worker broke the contract.
  bool handle(uint32_t process, VersionId version, ipc::RendererToBrowser m);
  void launch(VersionId version, uint64_t number, ipc::StartServiceWorker message, std::vector<ipc::StoredImport> imports);
  // Runs the waiting starts, while there is room for them.
  void startWaiting();
  // Tells the state that the run `number` of the version is gone, unless that run is stale by then.
  void reportGone(VersionId version, uint64_t number);
  // The start number of the run of a process, which is taken away: zero if the process runs no start.
  uint64_t takeRun(uint32_t process);
  // Sends to a process, and then sends on the ports that waited for the message.
  void send(uint32_t process, ipc::BrowserToRenderer message);
  // Runs a task from the loop, unless this object is gone by then.
  void later(std::function<void()> task);
  bool runsScripts() const;
  void settled() {
    if (changed_) changed_();
  }

  Browser& browser_;
  WorkerProcesses& processes_;
  ServiceWorkers* workers_ = nullptr;
  ServiceWorkerFetcher* fetcher_ = nullptr;
  std::function<void()> changed_;
  RunningVersions running_;
  StartNumbers starts_;
  std::map<uint32_t, uint64_t> runs_;  // process -> start number of its run
  StartQueue<Start> waiting_{kMaxWaitingStarts, kMaxWaitingStartBytes};
  // The tasks that the loop runs for this object check that it is still there.
  std::shared_ptr<int> alive_ = std::make_shared<int>(0);
};

}  // namespace twb::browser
