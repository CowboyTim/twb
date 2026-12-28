#pragma once

#include <cstdint>
#include <deque>
#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <vector>

#include "bindings/wrapper.h"
#include "ipc/messages.h"
#include "ipc/service_worker_messages.h"

// Service workers as a page sees them: navigator.serviceWorker, registrations and the workers themselves. The browser
// holds the state. A document keeps a copy of it (ServiceWorkers) that only what the browser says changes, and asks
// the browser for everything else. Where the page may not have service workers, none of this exists.
namespace twb::bindings {

class Context;
class Event;
class FetchBodyChunks;
struct PortEnd;
struct ServiceFetch;
class ServiceWorkers;
struct ServiceWorkerTable;

// What the document says to the browser, and its number there. The page implements it; tests put a fake browser
// behind it.
class ServiceWorkerClient {
 public:
  virtual ~ServiceWorkerClient() = default;
  virtual uint32_t document() = 0;
  virtual void send(ipc::RendererToBrowser message) = 0;
  // The policy of the page, as for a SharedWorker: whether a service worker may be loaded from this address (worker-src).
  virtual bool mayLoadWorker(const std::string& url) = 0;
  // The ports that a message to the browser carries, as numbers on the wire. Called just before the message is sent,
  // and what was waiting on these ports is sent after that message (as RemotePorts does), or it would overtake it.
  virtual std::vector<uint32_t> numbersOf(const std::vector<std::shared_ptr<PortEnd>>& ends) = 0;
  // The ends of the ports that a message from the browser carries, with the numbers it gave them.
  virtual std::vector<std::shared_ptr<PortEnd>> endsOf(const std::vector<uint32_t>& numbers) = 0;
};

// What a message to another process carries: its bytes and the numbers of its ports. Transferred ports go along; what
// else is moved (canvases, streams, blobs) cannot, and is a DataCloneError. False if it cannot be sent, with the error thrown.
bool packForBrowser(Context& c, ServiceWorkerClient& client, js::Value message, js::Value options, ipc::Bytes& bytes,
                    std::vector<uint32_t>& ports);

class ServiceWorkerContainer final : public EventTarget {
 public:
  using EventTarget::EventTarget;
};

class ServiceWorkerRegistration final : public EventTarget {
 public:
  ServiceWorkerRegistration(js::Shape* shape, Id i, std::shared_ptr<ServiceWorkerTable> table, ipc::RegistrationId number);
  ~ServiceWorkerRegistration() override;

  std::shared_ptr<ServiceWorkerTable> table;
  ipc::RegistrationId number;
};

class ServiceWorker final : public EventTarget {
 public:
  ServiceWorker(js::Shape* shape, Id i, std::shared_ptr<ServiceWorkerTable> table, ipc::ServiceWorkerId number);
  ~ServiceWorker() override;

  std::shared_ptr<ServiceWorkerTable> table;
  ipc::ServiceWorkerId number;
};

// The objects of one document, by number, so that the same number gives the same object while it is alive. An
// object takes itself out when it is collected; one with listeners is kept, as it can still get events.
struct ServiceWorkerTable {
  std::map<ipc::ServiceWorkerId, ServiceWorker*> workers;
  std::map<ipc::RegistrationId, ServiceWorkerRegistration*> registrations;
  void trace(js::Tracer& t);
};

// The copy of the browser's state that one document has, with the events that follow from its changes. Each message of
// the browser is a task of the document of its own: the copy changes in it, and its events follow in it, before the
// next message is looked at. A document that is not fully active gets nothing.
class ServiceWorkers {
 public:
  // What the document asks for. The answer settles the promise that goes with the request.
  enum class Ask : uint8_t { Register, GetOne, GetAll, Update, Unregister, Ready };

  // In a service worker there is no container: its copy holds its own registration and versions only.
  ServiceWorkers(Context& c, ServiceWorkerClient& client);
  ~ServiceWorkers();
  ServiceWorkers(const ServiceWorkers&) = delete;
  ServiceWorkers& operator=(const ServiceWorkers&) = delete;

  void trace(js::Tracer& t);

  // From the browser.
  void registrationChanged(const ipc::RegistrationChanged& m);
  void clientAdded(const ipc::ClientAdded& m);  // before any script: no events
  void controllerChanged(const ipc::ControllerChanged& m);
  void answered(const ipc::ServiceWorkerAnswer& m);
  void messageFrom(ipc::MessageFromServiceWorker m);
  // Brings in a registration before anything runs (a service worker's own, from the host): no events.
  void adopt(const ipc::RegistrationInfo& info);

  // From the page. `expect` gives the number that the answer will carry; `send` gives the message to the browser.
  uint32_t expect(Ask kind, js::PromiseObject* promise);
  void send(ipc::RendererToBrowser message) { client_.send(std::move(message)); }
  uint32_t document() { return client_.document(); }
  bool mayLoadWorker(const std::string& url) { return client_.mayLoadWorker(url); }
  ServiceWorkerClient& client() { return client_; }
  // The promise of navigator.serviceWorker.ready. The first call asks the browser.
  js::PromiseObject* ready();
  // navigator.serviceWorker.startMessages(), setting onmessage, and the document reaching DOMContentLoaded.
  void startMessages();

  ServiceWorkerContainer* container() const { return container_; }
  // The objects of the document for these numbers, made the first time. Null if there is no such version or registration.
  ServiceWorker* workerObject(ipc::ServiceWorkerId id);
  ServiceWorkerRegistration* registrationObject(ipc::RegistrationId id);

  // What the copy holds. Versions are kept for as long as the document may see them.
  struct Version {
    ipc::RegistrationId registration = 0;
    std::string url;
    ipc::ServiceWorkerStage stage = ipc::ServiceWorkerStage::Installing;
    bool isRedundant = false;
  };
  struct Registration {
    std::string scope;
    ipc::ServiceWorkerCache updateViaCache = ipc::ServiceWorkerCache::Imports;
    std::optional<ipc::ServiceWorkerId> installing, waiting, active;
    bool isGone = false;  // unregistered, so none of its workers is in it any more
  };
  const Version* version(ipc::ServiceWorkerId id) const;
  const Registration* registration(ipc::RegistrationId id) const;
  std::optional<ipc::ServiceWorkerId> controller() const { return controller_; }

 private:
  struct Pending {
    Ask kind;
    std::shared_ptr<js::Handle<js::PromiseObject>> promise;
  };

  // Changes the copy; the events that follow are queued. Nullopt: the registration is gone.
  void apply(ipc::RegistrationId id, const std::optional<ipc::RegistrationInfo>& info);
  void upsert(const ipc::ServiceWorkerInfo& info);
  // Runs f as a task of the document, unless the document is not fully active by then.
  void task(std::function<void()> f);
  void drainEvents();
  void drainMessages();
  void settle(Ask kind, const std::shared_ptr<js::Handle<js::PromiseObject>>& promise, const std::vector<ipc::RegistrationInfo>& infos, bool value,
              ipc::ServiceWorkerError error, const std::string& message);

  Context& c_;
  ServiceWorkerClient& client_;
  js::VM& vm_;
  ServiceWorkerContainer* container_ = nullptr;  // a single of the context: it is kept there
  std::shared_ptr<ServiceWorkerTable> table_ = std::make_shared<ServiceWorkerTable>();
  std::map<ipc::ServiceWorkerId, Version> versions_;
  std::map<ipc::RegistrationId, Registration> registrations_;
  std::optional<ipc::ServiceWorkerId> controller_;
  std::string clientId_;
  bool started_ = false;
  // Events of the change being made, in the order they are due; they run after the change, in the same task or the next.
  std::deque<std::function<void()>> queued_;
  std::deque<ipc::MessageFromServiceWorker> messages_;
  std::map<uint32_t, Pending> pending_;
  uint32_t lastRequest_ = 0;
  std::shared_ptr<js::Handle<js::PromiseObject>> ready_;
};

// The side of a service worker's own context: its events, which are over once their handlers have returned and the
// promises that they waited for are settled, and the requests that its scripts make of the browser. The host of the
// worker (step 3) gives it the browser's messages; until then tests do.
class ServiceWorkerGlobal {
 public:
  // What the worker asks for: the answers are a ServiceWorkerAnswer, or a ClientsFound for the two finds.
  enum class Ask : uint8_t { Claim, SkipWaiting, FindOne, FindAll };

  ServiceWorkerGlobal(Context& c, ServiceWorkerClient& client);
  ~ServiceWorkerGlobal();
  ServiceWorkerGlobal(const ServiceWorkerGlobal&) = delete;
  ServiceWorkerGlobal& operator=(const ServiceWorkerGlobal&) = delete;

  // From the browser: runs the event (install, activate or message) and reports when it is over.
  void run(const ipc::ServiceWorkerEvent& event);
  void answered(const ipc::ServiceWorkerAnswer& m);
  void clientsFound(const ipc::ClientsFound& m);
  // Runs a FetchEvent. Leads to one ServiceFetchAnswer, for a response any ServiceFetchData and one ServiceFetchEnd, and
  // at the very end a ServiceWorkerEventDone.
  void fetch(ipc::ServiceWorkerFetch event);
  void stopFetch(uint32_t event);
  void pieceUsed(uint32_t event);
  // respondWith() of the FetchEvent `event`, which is being dispatched.
  void respondWith(Event* event, js::Value response);

  // From the scripts. `expect` gives the number the answer carries. For the finds, `filter` is the type that matchAll() was
  // given: "window", "worker", "sharedworker", or nothing or "all" for every client.
  uint32_t expect(Ask kind, js::PromiseObject* promise, const std::string& filter = {});
  void send(ipc::RendererToBrowser message) { client_.send(std::move(message)); }
  uint32_t document() { return client_.document(); }
  Context& context() { return c_; }
  ServiceWorkerClient& client() { return client_; }
  // ExtendableEvent.waitUntil(): throws InvalidStateError unless the event is running.
  void waitUntil(Event* event, js::Value promise);
  // Called as each promise that an event waits for settles.
  void settled(uint32_t event, bool isOk);
  // Calls settled() in a job of its own, which runs after the reactions that were queued before it.
  static void settleLater(js::VM& vm, uint32_t event, bool isOk);

  // The version and registration that this worker is; see start().
  ipc::ServiceWorkerId version = 0;
  ipc::RegistrationId registration = 0;
  // Before its script runs: the version, and its registration as the browser gave it (StartServiceWorker).
  void start(ipc::ServiceWorkerId worker, const ipc::RegistrationInfo& info);

 private:
  struct Running {
    uint32_t number = 0;
    std::shared_ptr<js::Handle<Event>> event;
    bool isDispatched = false;
    uint32_t pending = 0;
    bool isOk = true;
  };
  struct Pending {
    Ask kind;
    std::string filter;
    std::shared_ptr<js::Handle<js::PromiseObject>> promise;
  };

  void finishIfOver(uint32_t number);

  // Fetch events (fetch_event.cc). The state of one stays until its answer has ended, or the browser stops it.
  friend class FetchBodyChunks;
  void answerWith(uint32_t number, js::Value response);
  void answerFailed(uint32_t number);
  void answerWithoutResponse(uint32_t number);
  void answerWithError(uint32_t number, const std::string& message);
  void pumpBody(uint32_t number);
  void bodyChunk(uint32_t number, js::Value chunk);
  void bodyEnded(uint32_t number);
  void bodyFailed(uint32_t number);
  void endAnswer(uint32_t number, bool isOk);
  std::map<uint32_t, std::shared_ptr<ServiceFetch>> fetches_;

  Context& c_;
  ServiceWorkerClient& client_;
  js::VM& vm_;
  std::map<uint32_t, Running> running_;   // by number of the event
  uint32_t lastEvent_ = 0;
  std::map<uint32_t, Pending> pending_;
  // In the range of its own: the copy of a worker and the copy of its page share the answers of a worker, so their numbers do not meet.
  uint32_t lastRequest_ = uint32_t{1} << 31;
};

// The objects of clients, as ExtendableMessageEvent.source and Clients give them. Made in service_worker_clients.cc.
js::Value clientObject(Context& c, const ipc::ClientInfo& info);

}  // namespace twb::bindings
