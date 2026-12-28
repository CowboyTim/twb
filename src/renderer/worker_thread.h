#pragma once

#include <atomic>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <vector>

#include "bindings/context.h"
#include "renderer/cache_router.h"
#include "ipc/messages.h"
#include "ipc/network_messages.h"
#include "ipc/service_worker_messages.h"

// The threads of workers. Each has an engine, a Context and an event loop of its own, and
// shares nothing with the page but what is made for it. Only the page talks to other
// processes, so what a worker wants from those goes through its thread.
namespace twb::renderer {

class PageLink;
class ServiceSide;

// What the network process knows a worker by. The number belongs to the thread of the page.
struct WorkerDocument {
  explicit WorkerDocument(std::shared_ptr<PageLink> l) : link(std::move(l)) {}
  ~WorkerDocument();
  WorkerDocument(const WorkerDocument&) = delete;
  WorkerDocument& operator=(const WorkerDocument&) = delete;

  const std::shared_ptr<PageLink> link;
  static constexpr ipc::DocumentId kNone = UINT32_MAX;
  ipc::DocumentId id = kNone;
};
using WorkerDocumentPtr = std::shared_ptr<const WorkerDocument>;

// What the page does for workers, on its own thread. Whether their policies allow it has been
// looked at already.
class WorkerServices {
 public:
  struct Fetch {
    std::function<void(uint64_t bytes)> onSent = {};
    std::function<void(const ipc::ResponseStart&, const WorkerDocumentPtr& made)> onStart;  // `made` is for FetchKind::Worker
    std::function<void(const std::vector<uint8_t>&)> onData;
    std::function<void(const ipc::ResponseEnd&)> onEnd;
  };
  virtual ~WorkerServices() = default;
  // The document in the request is that of a worker, or of the page itself. 0: it could not even be asked for, and has ended.
  virtual ipc::FetchId fetchForWorker(ipc::StartFetch request, Fetch fetch) = 0;
  virtual void cancelForWorker(ipc::FetchId id) = 0;
  virtual ipc::SocketId openSocketForWorker(ipc::OpenSocket request, bindings::SocketHandler handler) = 0;
  virtual void sendForWorker(ipc::SocketId id, bool isText, std::string message) = 0;
  virtual void closeSocketForWorker(ipc::SocketId id, uint16_t code, const std::string& reason) = 0;
  virtual void decodeForWorker(const std::string& file, std::function<void(std::shared_ptr<const gfx::Bitmap>)> then) = 0;
  virtual void sayForWorker(const std::string& level, const std::string& text) = 0;
  virtual void broadcastFromWorker(const std::string& name, const std::string& message) = 0;
  // For one whose script did not come from the network. No creator: the page itself.
  virtual ipc::DocumentId ownDocument() const = 0;
  virtual ipc::DocumentId addWorkerDocument(std::optional<ipc::DocumentId> creator, bool isOpaque) = 0;
  virtual void removeWorkerDocument(ipc::DocumentId id) = 0;
  // For a service worker's host and its worker: what the browser is sent, and whether a policy lets a script be loaded.
  // `ends` are the ports that the message carries: they are numbered here, and sent with it in the same task; see ServiceSide.
  virtual void sendForService(ipc::RendererToBrowser message, std::vector<std::shared_ptr<bindings::PortEnd>> ends) = 0;
  virtual bool mayLoadForService(const std::string& url) = 0;
  // The Cache API of the process; see CacheRouter.
  virtual CacheRouter& cacheRouter() = 0;
  // The install of the worker has failed (a script that it keeps is too large): the browser hears of it, once.
  virtual void failInstallForService() = 0;
};

// What a host of a service worker gives its worker, besides the setup: the version, its registration as the browser gave
// it, and the imports that the browser has stored with it, by URL. A worker with one of these is a service worker.
struct ServiceScript {
  ipc::ServiceWorkerId worker = 0;
  ipc::RegistrationInfo registration;
  std::map<std::string, std::string> imports;  // as the browser has them: raw bytes
};

// A task for the context of a service worker, on its thread, with the client that talks to the page.
using ServiceTask = std::function<void(bindings::Context&, ServiceSide&)>;

// The way from any thread to the page.
class PageLink : public std::enable_shared_from_this<PageLink> {
 public:
  PageLink(bindings::Poster post, WorkerServices& page) : post_(std::move(post)), page_(&page) {}
  // Runs it on the thread of the page, unless that is gone by then. In the order of the calls.
  void ask(std::function<void(WorkerServices&)> what);
  // By the page itself.
  void end() { page_ = nullptr; }

  std::atomic<int> workers = 0;  // of the page, also those of others

 private:
  const bindings::Poster post_;
  WorkerServices* page_;  // for its thread only
};

// Reaches the workers that take part in the broadcasts of one origin. For any thread.
class BroadcastHub {
 public:
  using Listener = std::function<void(const std::string& name, const std::string& message)>;
  void add(const void* who, Listener listener);
  void remove(const void* who);
  void tell(const std::string& name, const std::string& message, const void* from = nullptr);

 private:
  std::mutex mutex_;
  std::map<const void*, Listener> listeners_;
};

class WorkerThread;

// The workers that one page or worker has started. For the thread of that one, whose `post` it is.
class WorkerSet {
 public:
  using Report = std::function<void(const std::vector<csp::Violation>&)>;
  // `hub` is null if the one who starts them is like no other.
  // `report` is for what the policies of that one forbid.
  WorkerSet(bindings::Poster post, std::shared_ptr<PageLink> link, std::shared_ptr<BroadcastHub> hub, Report report);
  // Ends them, and waits until they are gone.
  ~WorkerSet();

  // `creator` is null for the page. Returns 0 if there cannot be any more.
  uint32_t start(bindings::WorkerSetup setup, bindings::WorkerHandler handler, const WorkerDocumentPtr& creator);
  void stop(uint32_t id);
  // A page has connected to the shared worker `id`; the worker gets `end` on its own thread.
  void accept(uint32_t id, std::shared_ptr<bindings::PortEnd> end);
  // Starts a service worker: a worker with `service`, whose imports must all be in it already (the page waits for them).
  uint32_t start(bindings::WorkerSetup setup, bindings::WorkerHandler handler, const WorkerDocumentPtr& creator, std::shared_ptr<const ServiceScript> service);
  // Runs `task` in the context of the service worker `id`, in order with the others. False, and the task is dropped, if
  // there is no such worker or it has stopped.
  bool onService(uint32_t id, ServiceTask task);

 private:
  const bindings::Poster post_;
  const std::shared_ptr<PageLink> link_;
  const std::shared_ptr<BroadcastHub> hub_;
  const Report report_;
  std::map<uint32_t, std::unique_ptr<WorkerThread>> threads_;
  uint32_t last_ = 0;
  std::shared_ptr<int> alive_ = std::make_shared<int>(0);
};

}  // namespace twb::renderer
