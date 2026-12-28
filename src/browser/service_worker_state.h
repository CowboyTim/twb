#pragma once

#include <cstddef>
#include <chrono>
#include <cstdint>
#include <deque>
#include <map>
#include <optional>
#include <string>
#include <variant>
#include <vector>

namespace twb::browser {

// The life cycle of the service workers of one session, without processes or
// timers. The caller reports what happened, and carries out the Actions that
// come back. Every call that may need the time takes a Time; the caller asks
// nextTimer() when timePasses() has something to do next.
//
// Everything a page may ask for is checked against the page's own origin, which
// is derived from its URL here. A call that names another origin's registration
// answers with EndPage, and nothing of that origin is ever sent to the page.

using RegistrationId = uint32_t;
using VersionId = uint32_t;  // one per script version, never used again
using PageId = uint32_t;     // a page or frame document, numbered by the caller
using RequestId = uint32_t;  // a promise of a page, answered once
using JobId = uint32_t;

// steady: milliseconds of a steady clock, for timers. wall: milliseconds since
// the epoch, for lastCheck, which is kept on disk.
struct Time {
  int64_t steady = 0;
  int64_t wall = 0;
};

// The clock of the calls that have no time of their own.
inline Time currentTime() {
  using namespace std::chrono;
  return Time{duration_cast<milliseconds>(steady_clock::now().time_since_epoch()).count(),
              duration_cast<milliseconds>(system_clock::now().time_since_epoch()).count()};
}

// Limits of the contract.
inline constexpr size_t kMaxRecordString = size_t{64} << 10;  // a string in a stored record
inline constexpr size_t kMaxWorkerUrl = size_t{16} << 10;           // a script or scope URL
inline constexpr size_t kMaxWaitingJobs = 100;                // per origin, not started yet
inline constexpr size_t kMaxWaitingEvents = 1000;             // per version, not sent yet

enum class ScriptType { Classic, Module };
enum class UpdateViaCache { Imports, All, None };
// A version is Installing, Installed (waiting), Activating or Activated, and Redundant once it is replaced.
// Parsed is only inside the browser.
enum class WorkerState { Parsed, Installing, Installed, Activating, Activated, Redundant };
// Install and Activate are the lifecycle events; Other is a message or, later, a fetch.
enum class EventKind { Install, Activate, Other };
// The DOMException names: TypeError, SecurityError, InvalidStateError, AbortError, QuotaExceededError.
enum class ErrorType { None, Type, Security, InvalidState, Abort, Quota };

// A script imported with importScripts(). The file is its name in the store.
struct Import {
  std::string url;
  std::string file;
  uint64_t bytes = 0;
};

struct Script {
  std::string url;
  ScriptType type = ScriptType::Classic;
  std::string file;
  std::string mimeType;
  std::string csp;
  std::string referrerPolicy;
  uint64_t bytes = 0;
  std::vector<Import> imports;
  // Whether the script had a listener for `fetch` when it first ran. Records from before this was kept read as true.
  bool hasFetch = true;
};

// An event of a version: queued until it can be sent, then in flight until it is finished.
struct Event {
  EventKind kind = EventKind::Other;
  uint32_t id = 0;  // of the caller, for Other
  bool beforeActive = false;  // Other: may be sent while installing or waiting
  int64_t sentAt = 0;         // steady time it was sent
};

// A version as it is in memory.
struct Version {
  VersionId id = 0;
  RegistrationId registration = 0;
  WorkerState state = WorkerState::Parsed;
  Script script;
  bool running = false;
  std::optional<int64_t> startingAt;  // steady time of the StartWorker not yet answered
  std::deque<Event> queued;
  std::vector<Event> inFlight;
  int64_t usedAt = 0;  // steady time the last event was finished, or the worker became ready
  uint32_t failedStarts = 0;  // in a row
  bool skipWaiting = false;
  bool hasFetchKnown = false;  // setHasFetch() has been called: the first run has told
};

// The script URL and type of a registration are those of its newest version (waiting, else active).
struct Registration {
  RegistrationId id = 0;
  uint64_t key = 0;  // its key in the store
  std::string origin;
  std::string scope;
  UpdateViaCache updateViaCache = UpdateViaCache::Imports;
  int64_t lastCheck = 0;       // wall time of the last check, in memory
  int64_t savedLastCheck = 0;  // the lastCheck that the last Save wrote
  std::optional<VersionId> installing, waiting, active;
  // unregister() ran its job: new pages do not get it, it is not stored again, and it goes once no page uses it.
  bool unregistered = false;
};

// What the store keeps of a registration: only its installed and activated versions.
struct PersistedRegistration {
  uint64_t key = 0;
  std::string scope;
  UpdateViaCache updateViaCache = UpdateViaCache::Imports;
  int64_t lastCheck = 0;
  std::optional<Script> waiting, active;
};

// What the caller learns about the fetch of a script.
struct ScriptResponse {
  bool ok = false;          // false: the network failed (TypeError)
  bool redirected = false;  // redirects are an error
  std::string mimeType;
  // The raw Service-Worker-Allowed header, if the script sent one.
  std::optional<std::string> serviceWorkerAllowed;
  std::string csp;
  std::string referrerPolicy;
  // The bytes equal those of the newest version (waiting, else active) of the registration named by the fetch.
  bool sameAsNewest = false;
  // The body was fetched, but the caller could not write it: a storage failure, not a failed fetch.
  bool storeFailed = false;
  // Where the caller wrote the body; the state removes it if the body is not used.
  std::string file;
  uint64_t bytes = 0;
};

// ---- Actions ----

// Fetch the script of a job. The caller reads the newest version's body of `registration` (0 if none) to compare.
// bypassCache: go around the HTTP cache (the last check is old or in the future, or updateViaCache is not all).
// bypassCacheForImports: the same for the imports: true if updateViaCache is none, or the last check is old or in
// the future; with imports (the default) or all, a fresh check may use the cache.
struct FetchScript {
  JobId job = 0;
  std::string url;
  // The type is part of what makes the script the same as the newest version (see the Update step).
  ScriptType type = ScriptType::Classic;
  RegistrationId registration = 0;
  bool bypassCache = false;
  bool bypassCacheForImports = false;
};
// Start the worker of a version. When it runs, the caller calls workerReady(), or workerFailedToStart().
// workerReady() for a version that was not started (or was given up) is ignored.
struct StartWorker {
  VersionId version = 0;
};
// Send an event to a running worker. Its answer is installFinished(), activateFinished() or eventFinished().
struct SendEvent {
  VersionId version = 0;
  EventKind kind = EventKind::Install;
  uint32_t eventId = 0;
};
struct EndWorker {
  VersionId version = 0;
};
// An Other event that did not run: the worker ended, failed to start, or the version went away.
struct EventFailed {
  VersionId version = 0;
  uint32_t eventId = 0;
};
// A version as it was when its registration changed.
struct VersionSnapshot {
  VersionId id = 0;
  RegistrationId registration = 0;
  WorkerState state = WorkerState::Parsed;
  std::string url;
};
// A registration as it was when it changed. The pages see each change in turn, so the change carries the state it
// made, not the state the registration is in when the message is sent: a later change may come in the same batch.
struct RegistrationSnapshot {
  RegistrationId id = 0;
  std::string scope;
  UpdateViaCache updateViaCache = UpdateViaCache::Imports;
  std::optional<VersionSnapshot> installing, waiting, active;
};
// The installing, waiting or active version of a registration changed, or the registration is gone (no view). The
// caller tells the pages and workers of the origin, which may hold the registration object of any scope.
struct RegistrationChanged {
  RegistrationId registration = 0;
  std::string origin;
  std::optional<RegistrationSnapshot> view;
};
struct ControllerChanged {
  PageId page = 0;
  std::optional<VersionId> controller;  // none: no controller
};
// Answers a request. `registration` and `value` are the result of a successful call.
struct Resolve {
  RequestId request = 0;
  ErrorType error = ErrorType::None;
  std::string message;
  RegistrationId registration = 0;
  bool value = false;
};
// Write the registration with persisted(). Always before the RemoveFiles that come with the same change.
// Only sent when the record changes: a new version, a new updateViaCache, or a lastCheck over 12 h after the
// one that was saved last.
struct Save {
  RegistrationId registration = 0;
};
// Erase the record with `key` (if any), and remove the files. Records go before their files.
struct Remove {
  std::string origin;
  uint64_t key = 0;
  std::vector<std::string> files;
};
struct RemoveFiles {
  std::string origin;
  std::vector<std::string> files;
};
// The page made a call it may not make (another origin's registration). End it.
struct EndPage {
  PageId page = 0;
};

using Action = std::variant<FetchScript, StartWorker, SendEvent, EndWorker, EventFailed, RegistrationChanged,
                            ControllerChanged, Resolve, Save, Remove, RemoveFiles, EndPage>;
using Actions = std::vector<Action>;

// Whether a URL is a secure context, where service workers exist: https, or http
// on localhost, *.localhost, 127.0.0.0/8 and [::1].
bool isSecureContext(const std::string& url);

class ServiceWorkerState {
 public:
  // Adds the registrations of an origin that the store kept. Call before any
  // other call for that origin; registrations without a kept version are ignored.
  void restore(const std::string& origin, const std::vector<PersistedRegistration>& stored);

  // navigator.serviceWorker.register(). `scopeUrl` empty means the directory of the script.
  Actions registerWorker(PageId page, RequestId request, const std::string& scriptUrl,
                         const std::optional<std::string>& scopeUrl, ScriptType type, UpdateViaCache updateViaCache,
                         Time now);
  // registration.update()
  Actions update(PageId page, RequestId request, RegistrationId registration, Time now);
  // registration.unregister(). Resolves with value false if there is no such registration.
  Actions unregister(PageId page, RequestId request, RegistrationId registration, Time now);
  // The same for a worker, which has no page: `origin` is the origin of the worker. Another origin's registration
  // resolves with InvalidState.
  Actions updateFor(const std::string& origin, RequestId request, RegistrationId registration, Time now);
  Actions unregisterFor(const std::string& origin, RequestId request, RegistrationId registration, Time now);

  // A document is created at `url`. It is controlled from now on if the URL matches an
  // active registration. A navigation in scope checks for an update if the last check is over a minute old.
  Actions pageCreated(PageId page, const std::string& url, Time now);
  // The document is gone (left, or closed).
  Actions pageGone(PageId page, Time now);

  // The answer to FetchScript. An unknown job is ignored: the state has no origin for its file, so the caller
  // removes response.file itself.
  Actions scriptFetched(JobId job, const ScriptResponse& response, Time now);
  // An importScripts() while the version installs. False if it is not allowed: not while installing, too many, or too big.
  // A refused file is the caller's to remove.
  bool importScripts(VersionId version, const std::string& url, const std::string& file, uint64_t bytes);

  // The first run of a version, while it installs, tells whether its script listens for `fetch`. Later calls, and calls
  // for a version that is not installing, change nothing. False if nothing was changed.
  bool setHasFetch(VersionId version, bool hasFetch);
  // The worker of a version runs. Its queued events are sent now.
  Actions workerReady(VersionId version, Time now);
  // The worker did not start. Three times in a row, it is not started again before the next navigation.
  Actions workerFailedToStart(VersionId version, Time now);
  // The worker ended, for any reason the caller knows of.
  Actions workerEnded(VersionId version, Time now);

  // The answer to the install event (waitUntil() settled, or rejected).
  Actions installFinished(VersionId version, bool ok, Time now);
  // The answer to the activate event, however it ended: the version is Activated afterwards.
  Actions activateFinished(VersionId version, Time now);
  // The answer to an Other event that was sent.
  Actions eventFinished(VersionId version, uint32_t eventId, Time now);
  // An event of the caller, for the worker of a version. It is sent once the worker runs and the version is
  // Activated; with beforeActive it may also be sent while the version installs or waits. Refused (EventFailed)
  // for a version that is redundant, or with too many waiting.
  Actions post(VersionId version, uint32_t eventId, bool beforeActive, Time now);

  // self.skipWaiting(), called by the worker of a version.
  Actions skipWaiting(VersionId version, Time now);
  // clients.claim(), called by the active worker, also while it activates. Resolves with an InvalidState error
  // if the version is not the active one of its registration. Pages move only if their longest scope is this one.
  Actions claim(VersionId version, RequestId request, Time now);

  // Forgets everything, or the registrations of one origin: the jobs that are dropped are answered with an
  // AbortError, the workers end (also those still starting), and the pages lose their controllers.
  Actions clear();
  Actions clear(const std::string& origin);

  // Ends the workers that are idle for 30 s, whose event takes longer than five minutes,
  // or that do not say they are ready within 60 s.
  Actions timePasses(Time now);
  // The steady time at which timePasses() has something to do, if anything runs.
  std::optional<int64_t> nextTimer() const;

  // ---- Queries ----
  const Registration* registration(RegistrationId id) const;
  const Version* version(VersionId id) const;
  // The registration with this scope, if it is not unregistered.
  std::optional<RegistrationId> registrationFor(const std::string& scope) const;
  std::optional<VersionId> controller(PageId page) const;
  // The registrations of an origin that are not unregistered.
  std::vector<RegistrationId> registrationsOf(const std::string& origin) const;
  // What to store of a registration; nullopt if it has no kept version. Not for unregistered ones.
  std::optional<PersistedRegistration> persisted(RegistrationId id) const;

 private:
  enum class JobKind { Register, Update, Unregister };
  struct Job {
    JobKind kind = JobKind::Register;
    std::string origin;
    std::string scope;
    std::string scriptUrl;
    ScriptType type = ScriptType::Classic;
    UpdateViaCache updateViaCache = UpdateViaCache::Imports;
    RegistrationId registration = 0;  // for update and unregister
    std::vector<RequestId> requests;
    bool started = false;
  };
  struct Page {
    std::string origin;
    std::string url;  // without fragment
    std::optional<VersionId> controller;
  };

  const Registration* matching(const std::string& origin, const std::string& url) const;
  Actions clearMatching(const std::string* origin);
  uint32_t countFor(const std::string& origin) const;
  // Requests of the jobs that wait (not started), a job counting max(1, its requests).
  uint32_t waitingRequestsFor(const std::string& origin) const;
  // Whether a request may wait in this scope's queue: it runs at once, or the origin has room.
  bool hasRoom(const std::string& origin, const std::string& scope) const;
  bool updateQueued(RegistrationId id, const std::string& scope) const;
  const Version* newestOf(const Registration& r) const;
  bool hasPendingOther(const Version& v) const;
  bool isUsed(const Registration& r) const;
  uint32_t users(VersionId version) const;
  bool isStale(const Registration& r, Time now) const;
  // Takes the scope by value: an unregister drops the registration that may own the string it was given.
  void enqueue(std::string scope, Job job, Time now, Actions& out);
  void startNext(const std::string& scope, Time now, Actions& out);
  void completeJob(const std::string& scope, Time now, Actions& out);
  void queueEvent(VersionId version, Event event, Time now, Actions& out);
  void deliver(VersionId version, Time now, Actions& out);
  void failAll(VersionId version, Time now, Actions& out);
  void installDone(VersionId version, bool ok, Time now, Actions& out);
  void activateDone(VersionId version, Time now, Actions& out);
  bool mayActivate(const Registration& r) const;
  void activate(RegistrationId id, Time now, Actions& out);
  void maybeActivate(RegistrationId id, Time now, Actions& out);
  void retire(VersionId version, Actions& out);
  // A version's worker ended, or its events finished or failed: drops it if redundant and unused, and lets
  // its registration activate a waiting version.
  void afterEnd(VersionId version, Time now, Actions& out);
  void saveRegistration(RegistrationId id, Actions& out);
  void maybeDrop(VersionId version, Actions& out);
  void dropVersion(VersionId version, Actions& out);
  // Removes an unregistered registration that no page uses, or one that has no version left.
  void settle(RegistrationId id, Actions& out);
  void drop(RegistrationId id, Actions& out);
  void notify(const Registration& r, Actions& out);
  std::string originOf(VersionId version) const;
  static void resolveAll(const std::vector<RequestId>& requests, Actions& out, ErrorType error,
                         const std::string& message, RegistrationId registration = 0, bool value = false);

  std::map<RegistrationId, Registration> registrations_;
  std::map<VersionId, Version> versions_;
  std::map<PageId, Page> pages_;
  std::map<JobId, Job> jobs_;
  std::map<std::string, std::deque<JobId>> queues_;  // by scope
  std::map<std::string, uint64_t> nextKey_;         // by origin
  RegistrationId nextRegistration_ = 1;
  VersionId nextVersion_ = 1;
  JobId nextJob_ = 1;
};

}  // namespace twb::browser
