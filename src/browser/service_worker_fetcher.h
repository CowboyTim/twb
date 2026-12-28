#pragma once

#include <cstddef>
#include <cstdint>
#include <deque>
#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "browser/service_worker_state.h"
#include "browser/service_workers.h"
#include "ipc/channel.h"
#include "ipc/network_messages.h"
#include "base/unique_fd.h"

namespace twb {
class EventLoop;
}

namespace twb::browser {

class Browser;

inline constexpr size_t kMaxScriptBytes = size_t{16} << 20;  // of the bodies of one job: its script and its imports
inline constexpr int64_t kFetchTimeoutMs = 60'000;           // for all the fetches of one job
inline constexpr size_t kMaxPolicyBytes = size_t{64} << 10;  // of each header that is kept: policies, scope, referrer
inline constexpr size_t kMaxScriptJobs = 6;                 // running at once per fetcher: the others wait, in order

// The bodies of the scripts of one origin, as the store keeps them.
class BodyStore {
 public:
  virtual ~BodyStore() = default;
  virtual std::optional<std::string> read(const std::string& file) = 0;  // nullopt if it cannot be read
  virtual std::string write(std::string_view body) = 0;                  // the file's name; "" if it cannot be written
};

// What came back for one script: the head of its response, and its body.
struct FetchedScript {
  ScriptResponse head;  // ok, redirected, mimeType and the headers; not file, bytes or sameAsNewest
  std::string body;
};

// An imported script, in the order of the newest version's imports. ok false: it could not be fetched.
struct FetchedImport {
  bool ok = false;
  std::string body;
};

// ---- Pure decisions: no processes, unit tested ----

// The request for a script (FetchKind::Fetch, same origin, redirects refused, Service-Worker: script) or for an
// import (FetchKind::Script, Cors, as importScripts() asks, no header, redirects followed). Both are sent on the
// client of the job, whose page is the origin of the scope (document 0). bypassCache asks for the server's copy
// (CacheMode::Bypass).
ipc::StartFetch startFor(ipc::FetchId fetch, const std::string& url, bool isImport, bool bypassCache);
// Whether the response to an import failed: it is not a 2xx. A redirect is followed, so it does not fail.
bool importFailed(const ipc::ResponseStart& start);

// The head of the response to a script: ok only for a 2xx that did not redirect. The headers that the
// script's update needs are kept raw: Service-Worker-Allowed, Referrer-Policy (the last one), and every
// Content-Security-Policy (not Report-Only), joined with newlines. Too long a header fails the response.
ScriptResponse headOf(const ipc::ResponseStart& start);
std::string joinPolicies(const std::vector<std::string>& values);

// Whether the bytes of a job are more than the limit: the script, and its imports together.
bool exceedsLimit(size_t bytes);
// Whether a job that started at `startedAt` (steady time) has run its 60 s.
bool timedOut(int64_t startedAt, int64_t steady);

// The body is the body of the newest version (waiting, else active) of the registration. False if there is none,
// if the body cannot be read, or if it is not the same.
bool sameAsNewest(const FetchedScript& fetched, const std::optional<Script>& newest, BodyStore& store);

// The newest version, if the script has its URL and type too (the Update step: the bytes alone are not enough, since
// a script that is stored under another URL or type is a different script). Otherwise none: its body is written.
std::optional<Script> reusable(const std::optional<Script>& newest, const std::string& url, ScriptType type);

// The answer for ServiceWorkers::fetched. An import that failed counts as unchanged; one that differs from the
// stored import makes the script changed. The body is written, through the store, only when the script changed
// (or there is no newest version); the answer is not ok if it cannot be written.
ScriptResponse decide(const FetchedScript& fetched, const std::optional<Script>& newest,
                      const std::vector<FetchedImport>& imports, BodyStore& store);

// The network side. Each job has a network client of its own: a socket pair, its page at the origin of the scope,
// and a channel that is closed when the job ends. The answer goes to ServiceWorkers::fetched, never from inside
// start(): the job is answered from the event loop.
class ServiceWorkerFetcher {
 public:
  // Gives a job its network client: `connect` adds the client with its socket, and makes its page the origin given.
  // It is the process side's (Network::addClient with its page), which is not part of this library.
  using Connect = std::function<void(ipc::ClientId client, UniqueFd socket, const std::string& origin)>;
  using NewId = std::function<ipc::ClientId()>;  // a number for each client, unique in the session
  ServiceWorkerFetcher(Browser& browser, Connect connect, ServiceWorkers& workers);
  // The same, with the loop and the numbers given: what the fetcher uses of the browser.
  ServiceWorkerFetcher(EventLoop& loop, NewId newId, Connect connect, ServiceWorkers& workers);
  ~ServiceWorkerFetcher();
  ServiceWorkerFetcher(const ServiceWorkerFetcher&) = delete;
  ServiceWorkerFetcher& operator=(const ServiceWorkerFetcher&) = delete;

  // ServiceWorkers::Host::fetchScript. `origin` is the scope's origin, which the client is given as its page. A job
  // that finds kMaxScriptJobs running waits, and starts when one of them ends; its 60 s count from then.
  // bypassCache is for the script; bypassCacheForImports for its imports.
  void start(JobId job, const std::string& origin, const std::string& url, ScriptType type, RegistrationId registration,
             bool bypassCache, bool bypassCacheForImports, Time now);
  // Fails the jobs that have run 60 s. The caller calls it at nextTimer().
  void timePasses(Time now);
  std::optional<int64_t> nextTimer() const;  // steady time, if a job runs
  size_t running() const;                    // the jobs that run
  size_t waiting() const { return waiting_.size(); }
  // Called after each message of the network, which may have ended a job. Not called from start().
  void onChange(std::function<void()> changed) { changed_ = std::move(changed); }

 private:
  struct Job;

  void run(JobId job, Time now);            // starts a job that is given a slot
  void startWaiting(Time now);              // starts the waiting jobs, in order, while there are slots
  void endAt(JobId job, ScriptResponse response, Time now);
  void onMessage(JobId job, ipc::NetworkToRenderer message);
  void on(JobId job, ipc::ResponseStart m);
  void on(JobId job, ipc::ResponseData m);
  void on(JobId job, ipc::ResponseEnd m);
  // Any other message is not sent for a fetch of ours: the network has misbehaved.
  template <typename T> void on(JobId job, T&&) { end(job, ScriptResponse{}); }

  void sendFetch(Job& job, bool isImport);
  void stageFailed(JobId job);  // the fetch in progress failed; an import counts as unchanged
  void stageDone(JobId job);    // the fetch in progress gave its body
  void nextStage(JobId job);    // after an import: the next one, or the answer
  void end(JobId job, ScriptResponse response);  // endAt at the current time

  EventLoop& loop_;
  NewId newId_;
  Connect connect_;
  ServiceWorkers& workers_;
  std::map<JobId, std::shared_ptr<Job>> jobs_;  // shared: a job is kept while the loop has a task for it
  std::deque<JobId> waiting_;                   // the jobs that wait for a slot, in the order they were given
  std::function<void()> changed_;
  // The callbacks that the loop or the channels hold capture this weak token, as Page::poster does: they do nothing
  // once the fetcher is gone.
  std::shared_ptr<int> alive_ = std::make_shared<int>(0);
};

}  // namespace twb::browser
