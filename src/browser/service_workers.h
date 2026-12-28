#pragma once

#include <cstddef>
#include <cstdint>
#include <deque>
#include <functional>
#include <map>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "browser/service_worker_state.h"
#include "browser/service_worker_store.h"
#include "ipc/messages.h"
#include "ipc/service_worker_messages.h"

namespace twb::browser {

// The service workers of one session: the state machine of service_worker_state.h, carried out. It keeps the
// registrations on disk (or in memory, for incognito), numbers the requests and events of the state, and gives
// every document a random client id. The processes are the Host's: this class starts, ends and talks to them
// through it, and needs none itself.
//
// A document is named by its process and its ipc::DocumentId, which are unique only together: two processes may
// both have a document 1. A worker is named by its version; its process and its calls come from the Host.
//
// The calls of documents return false when the document broke the contract; the caller ends its process. The
// calls of workers return false when the worker did; the caller ends the worker. Nothing a page does ends another page.
//
// The Host must not call back synchronously. Its calls (startWorker, toWorker, ...) may return before anything
// was done; it reports later, through the methods of this class, from its own event loop. A call made while the
// Actions of an earlier call are being carried out is not run at once: the Actions are queued, and the outermost
// call drains the queue. So a Host that calls back synchronously does not cause recursion, but it sees its own
// calls answered only after they return.
// Whether a document at `url` may have service workers, given the URL of its top page: a secure context, and the
// same site (scheme and registrable domain) as the top page, which is secure too.
bool serviceWorkersAllowed(const std::string& url, const std::string& topPageUrl);

class ServiceWorkers {
 public:
  class Host {  // the process side; all calls are made from inside a ServiceWorkers method
   public:
    virtual ~Host() = default;
    // Fetch the script for a job (see FetchScript). Answer later with fetched(job, response, now).
    virtual void fetchScript(JobId job, const std::string& origin, const std::string& url, ScriptType type,
                             RegistrationId registration, bool bypassCache, bool bypassCacheForImports) = 0;
    // Start the worker of a version, with its message (no descriptors: the Host adds them) and its imports.
    // Answer later with serviceWorkerReady / workerGone.
    // Taken by value: the Host keeps them as they are, and moves them on, without a copy.
    virtual void startWorker(VersionId version, ipc::StartServiceWorker message, std::vector<ipc::StoredImport> imports) = 0;
    virtual void endWorker(VersionId version) = 0;
    // A message to a document of a process, and one to every document of a process at once (RegistrationChanged,
    // which names no document). A message to a worker goes to its version.
    virtual void toDocument(uint32_t process, uint32_t document, ipc::BrowserToRenderer message) = 0;
    virtual void toProcess(uint32_t process, ipc::BrowserToRenderer message) = 0;
    virtual void toWorker(VersionId version, ipc::BrowserToRenderer message) = 0;
    virtual uint32_t processOf(VersionId version) = 0;
    // Whether a document may have service workers: http(s), a secure context, and the same site as its tab's top
    // page. Called by addClient.
    virtual bool mayHaveWorkers(uint32_t process, uint32_t document, const std::string& url) = 0;
    // Whether the document is visible, and whether it is focused. Called when a client is described.
    virtual void clientState(uint32_t process, uint32_t document, bool& isVisible, bool& isFocused) = 0;
    // The ports of a message that arrives from a process. False: the process misbehaved.
    virtual bool holdPorts(uint32_t process, const std::vector<uint32_t>& ports) = 0;
    // The ports of a held message, as they are numbered in the receiving process, when the message is sent on.
    virtual std::vector<ipc::PortId> passPorts(uint32_t fromProcess, const std::vector<uint32_t>& ports,
                                               uint32_t toProcess) = 0;
    // The ports of a message that will not be sent: they are closed.
    virtual void dropPorts(uint32_t process, const std::vector<uint32_t>& ports) = 0;
  };

  // An empty directory keeps everything in memory (incognito).
  ServiceWorkers(Host& host, const std::string& directory);
  ~ServiceWorkers();
  ServiceWorkers(const ServiceWorkers&) = delete;
  ServiceWorkers& operator=(const ServiceWorkers&) = delete;

  // Document calls. `document` is the ipc::DocumentId of the sender, never 0: that is a worker.
  bool addClient(uint32_t process, uint32_t document, const ipc::AddServiceClient& m, Time now);
  bool removeClient(uint32_t process, uint32_t document, Time now);
  bool registerWorker(uint32_t process, uint32_t document, const ipc::RegisterServiceWorker& m, Time now);  // answer later
  bool updateRegistration(uint32_t process, uint32_t document, const ipc::UpdateRegistration& m, Time now);
  bool unregister(uint32_t process, uint32_t document, const ipc::Unregister& m, Time now);
  bool getRegistrations(uint32_t process, uint32_t document, const ipc::GetRegistrations& m, Time now);  // answered at once
  bool waitForReady(uint32_t process, uint32_t document, const ipc::WaitForReady& m, Time now);          // answered when active
  bool postToServiceWorker(uint32_t process, uint32_t document, ipc::PostToServiceWorker m, Time now);
  // Every document of a process is gone, as its process ended.
  void processGone(uint32_t process, Time now);

  // Worker calls. `version` is the version of the worker, whose process the Host knows.
  bool serviceWorkerReady(VersionId version, Time now);
  bool serviceWorkerEventDone(VersionId version, const ipc::ServiceWorkerEventDone& m, Time now);
  bool keepImport(VersionId version, ipc::KeepImport m, Time now);
  bool skipWaiting(VersionId version, const ipc::SkipWaiting& m, Time now);
  bool claimClients(VersionId version, const ipc::ClaimClients& m, Time now);
  bool findClients(VersionId version, const ipc::FindClients& m, Time now);
  bool postToClient(VersionId version, ipc::PostToClient m, Time now);
  // The same calls as the documents', for the worker itself. They answer the worker.
  bool updateRegistration(VersionId version, const ipc::UpdateRegistration& m, Time now);
  bool unregister(VersionId version, const ipc::Unregister& m, Time now);
  bool getRegistrations(VersionId version, const ipc::GetRegistrations& m, Time now);
  bool postToServiceWorker(VersionId version, ipc::PostToServiceWorker m, Time now);
  // The process ended or failed; a version that was starting failed to start.
  bool workerGone(VersionId version, Time now);

  // Keeps the body of a script that the Host fetched, for ScriptResponse::file. "" if it cannot be written.
  std::string storeBody(const std::string& origin, std::string_view body);
  // The script of the newest version (waiting, else active) of a registration: what a fetch is compared with.
  std::optional<Script> newestScript(RegistrationId registration) const;
  // The body of a stored script of an origin, for the same comparison. nullopt if it cannot be read.
  std::optional<std::string> readBody(const std::string& origin, const std::string& file);
  // Answer of Host::fetchScript.
  void fetched(JobId job, const ScriptResponse& response, Time now);
  void timePasses(Time now);                  // the caller calls it at nextTimer()
  std::optional<int64_t> nextTimer() const;   // steady time
  void clear(const std::string& origin, Time now);  // the site data of an origin: its registrations, workers and files
  void clearAll(Time now);
  // Loads the registrations of an origin from the store, once per origin, before its first use. Called by addClient.
  void restore(const std::string& origin, Time now);

 private:
  using DocKey = std::pair<uint32_t, uint32_t>;  // process, document
  struct Document {
    uint32_t process = 0;
    uint32_t document = 0;
    PageId page = 0;     // the state's name for it; never reused
    uint64_t order = 0;  // of addition, for the order of clients
    std::string origin;  // empty: the document may not have service workers
    std::string url;     // without fragment
    std::string client;  // its id as scripts see it
    bool isNested = false;
  };
  // Who made a call, and whom its answer goes to: a document, or a worker (by its version).
  struct Caller {
    uint32_t process = 0;
    uint32_t document = 0;  // 0 for a worker
    bool isWorker = false;
    VersionId version = 0;
    PageId page = 0;
    std::string origin;  // empty: may not have service workers
  };
  struct Reply {
    Caller to;
    uint32_t request = 0;            // the number of the sender
    bool withRegistration = false;   // register and update answer with the registration
  };
  // A message or lifecycle event from the state, until its answer.
  struct Pending {
    ipc::ServiceWorkerEventKind kind = ipc::ServiceWorkerEventKind::Message;
    VersionId version = 0;
    uint32_t process = 0;  // of the sender: the ports are its numbers
    bool sent = false;
    bool fromWorker = false;
    size_t size = 0;  // of the message
    ipc::Bytes message;
    std::vector<uint32_t> ports;
    ipc::ClientInfo client;
    ipc::ServiceWorkerInfo worker;
  };
  struct Waiter {
    DocKey document;
    uint32_t request = 0;
  };
  struct Waiting {
    size_t messages = 0;  // not yet sent, per version
    size_t bytes = 0;
  };

  std::optional<Caller> documentCaller(uint32_t process, uint32_t document) const;
  std::optional<Caller> workerCaller(VersionId version);
  bool updateFrom(const Caller& c, const ipc::UpdateRegistration& m, Time now);
  bool unregisterFrom(const Caller& c, const ipc::Unregister& m, Time now);
  bool getRegistrationsFrom(const Caller& c, const ipc::GetRegistrations& m);
  bool postFrom(const Caller& c, ipc::PostToServiceWorker& m, Time now);

  bool carryOut(const Actions& actions, Time now);  // false if the state ended a page
  void carry(const Action& action, Time now, bool& keepFiles);
  void fetchScript(const FetchScript& f);
  void startWorker(const StartWorker& s, Time now);
  void sendEvent(const SendEvent& s);
  void endWorker(const EndWorker& e);
  void eventFailed(const EventFailed& f);
  void registrationChanged(const RegistrationChanged& c);
  void controllerChanged(const ControllerChanged& c);
  void resolve(const Resolve& r);
  bool save(const Save& s);
  void remove(const Remove& r);
  bool startMessage(VersionId version, ipc::StartServiceWorker& message, std::vector<ipc::StoredImport>& imports);

  void sendTo(const DocKey& key, ipc::BrowserToRenderer message);
  void sendAnswer(const Caller& to, ipc::BrowserToRenderer message);
  void refuse(const Caller& to, uint32_t request);
  uint32_t track(Reply reply);
  void forgetRequests(const std::function<bool(const Caller&)>& isOf);
  void forgetLifecycle(VersionId version);
  void ensureRestored(const std::string& origin);
  void answerReady();
  bool tryReady(const DocKey& key, uint32_t request);
  void dropDocument(const DocKey& key, Actions& out, Time now);
  std::optional<RegistrationId> matchFor(const std::string& origin, const std::string& url) const;
  std::string originOfVersion(VersionId version) const;
  void addWaiting(VersionId version, size_t bytes);
  void removeWaiting(VersionId version, size_t bytes);
  std::optional<ipc::ServiceWorkerInfo> versionInfo(VersionId version) const;
  std::vector<ipc::ServiceWorkerInfo> controllerInfo(PageId page) const;
  ipc::RegistrationInfo registrationInfo(const Registration& r) const;
  ipc::RegistrationInfo registrationInfoOf(const RegistrationSnapshot& view) const;
  ipc::ClientInfo clientInfo(const Document& d) const;
  uint32_t nextRequest();
  uint32_t nextEvent();

  Host& host_;
  ServiceWorkerState state_;
  ServiceWorkerStore store_;
  std::map<DocKey, Document> documents_;
  std::map<PageId, DocKey> pages_;
  std::set<std::string> restored_;
  std::map<RequestId, Reply> requests_;
  std::vector<Waiter> waiters_;                   // WaitForReady, not yet answered
  std::map<uint32_t, Pending> events_;            // by the event id, which is the state's for messages
  std::map<VersionId, Waiting> waiting_;          // messages not yet sent, per version
  std::map<JobId, std::string> fetching_;         // the origin of each job asked for
  std::map<VersionId, std::string> running_;      // the origin of each worker the host runs
  std::deque<Actions> queue_;                     // Actions not yet carried out, in order
  bool draining_ = false;
  uint32_t nextRequest_ = 0;
  uint32_t nextEvent_ = 0;
  PageId nextPage_ = 0;
  uint64_t nextOrder_ = 0;
};

}  // namespace twb::browser
