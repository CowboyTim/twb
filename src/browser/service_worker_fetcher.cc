#include "browser/service_worker_fetcher.h"

#include <chrono>
#include <utility>
#include <variant>

#include "base/log.h"
#include "base/strings.h"
#include "url/url.h"
#include "browser/browser.h"
#include "ipc/channel.h"

namespace twb::browser {
namespace {

// A store of one origin, for the comparison and the write of a fetched body.
class OriginBodies : public BodyStore {
 public:
  OriginBodies(ServiceWorkers& workers, std::string origin) : workers_(workers), origin_(std::move(origin)) {}
  std::optional<std::string> read(const std::string& file) override { return workers_.readBody(origin_, file); }
  std::string write(std::string_view body) override { return workers_.storeBody(origin_, body); }

 private:
  ServiceWorkers& workers_;
  std::string origin_;
};

}  // namespace

// ---- Pure decisions ----

ipc::StartFetch startFor(ipc::FetchId fetch, const std::string& url, bool isImport, bool bypassCache) {
  ipc::StartFetch m;
  m.fetch = fetch;
  m.url = url;
  m.document = 0;  // the page of the job's client, which is the origin of the scope
  // "no-cache" of the Update step is a validation: the server is asked, with the stored ETag, and may say the copy is
  // still good. Bypass would load everything again, which the spec does not ask for.
  m.cacheMode = bypassCache ? ipc::CacheMode::Validate : ipc::CacheMode::Normal;
  m.credentials = ipc::Credentials::SameOrigin;
  if (isImport) {
    m.kind = ipc::FetchKind::Script;
    m.mode = ipc::RequestMode::NoCors;  // importScripts() of another origin works without CORS: its body is still read
    m.redirect = ipc::RedirectMode::Follow;
  } else {
    m.kind = ipc::FetchKind::Fetch;
    m.mode = ipc::RequestMode::SameOrigin;
    m.redirect = ipc::RedirectMode::Error;
    m.headers = {{"Service-Worker", "script"}};
  }
  return m;
}

bool importFailed(const ipc::ResponseStart& start) { return start.status < 200 || start.status > 299; }

std::string joinPolicies(const std::vector<std::string>& values) {
  std::string out;
  for (const std::string& v : values) {
    if (!out.empty()) out += '\n';
    out += v;
  }
  return out;
}

ScriptResponse headOf(const ipc::ResponseStart& start) {
  ScriptResponse out;
  out.redirected = start.isRedirected;
  out.ok = start.status >= 200 && start.status <= 299 && !start.isRedirected;
  out.mimeType = start.mimeType;
  std::vector<std::string> policies;
  for (const ipc::HttpHeader& h : start.headers) {
    if (equalsIgnoreAsciiCase(h.name, "Content-Security-Policy")) {
      policies.push_back(h.value);
    } else if (equalsIgnoreAsciiCase(h.name, "Service-Worker-Allowed")) {
      out.serviceWorkerAllowed = h.value;
    } else if (equalsIgnoreAsciiCase(h.name, "Referrer-Policy")) {
      out.referrerPolicy = h.value;  // the last one, as the page's policy is
    }
  }
  out.csp = joinPolicies(policies);
  const bool tooLong = out.csp.size() > kMaxPolicyBytes || out.referrerPolicy.size() > kMaxPolicyBytes ||
                       (out.serviceWorkerAllowed && out.serviceWorkerAllowed->size() > kMaxPolicyBytes);
  if (tooLong) out.ok = false;
  return out;
}

bool exceedsLimit(size_t bytes) { return bytes > kMaxScriptBytes; }

bool timedOut(int64_t startedAt, int64_t steady) { return steady - startedAt >= kFetchTimeoutMs; }

bool sameAsNewest(const FetchedScript& fetched, const std::optional<Script>& newest, BodyStore& store) {
  if (!fetched.head.ok || !newest) return false;
  const std::optional<std::string> stored = store.read(newest->file);
  return stored && *stored == fetched.body;
}

std::optional<Script> reusable(const std::optional<Script>& newest, const std::string& url, ScriptType type) {
  if (!newest || newest->url != url || newest->type != type) return std::nullopt;
  return newest;
}

ScriptResponse decide(const FetchedScript& fetched, const std::optional<Script>& newest,
                      const std::vector<FetchedImport>& imports, BodyStore& store) {
  ScriptResponse out = fetched.head;
  if (!out.ok) return out;  // nothing is written for a failed fetch
  bool same = sameAsNewest(fetched, newest, store);
  if (same) {
    for (size_t i = 0; same && i < newest->imports.size(); ++i) {
      // An import that failed to load is taken as unchanged; one that differs, or cannot be compared, is changed.
      if (i >= imports.size() || !imports[i].ok) continue;
      const std::optional<std::string> stored = store.read(newest->imports[i].file);
      same = stored && *stored == imports[i].body;
    }
  }
  out.sameAsNewest = same;
  if (same) return out;
  out.file = store.write(fetched.body);
  if (out.file.empty()) {
    TWB_LOG(Error) << "a service worker script cannot be stored";
    out.storeFailed = true;
    return out;
  }
  out.bytes = fetched.body.size();
  return out;
}

// ---- The network side ----

struct ServiceWorkerFetcher::Job {
  std::string origin, url;
  bool bypassCache = false;
  bool bypassCacheForImports = false;
  RegistrationId registration = 0;
  bool running = false;          // given a slot; a job that waits has no start time
  int64_t startedAt = 0;         // steady time, when it started running
  ScriptType type = ScriptType::Classic;
  std::optional<Script> newest;  // the newest version when the job started running
  // The newest version, if the script is the same URL and type as it: only then can its body be the same.
  std::optional<Script> reuse;
  std::unique_ptr<ipc::Channel<ipc::NetworkToRenderer, ipc::RendererToNetwork>> channel;
  ipc::FetchId fetch = 0;  // the fetch in progress: 1 for the script, then one more for each import
  bool isImport = false;   // the fetch in progress is one of the imports
  bool started = false;    // its ResponseStart came
  ScriptResponse head;     // of the script
  std::string script;      // the body of the script, once it has come
  std::string body;        // the body of the fetch in progress
  size_t bytes = 0;        // of all the bodies so far, for the limit
  std::vector<FetchedImport> imports;
};

ServiceWorkerFetcher::ServiceWorkerFetcher(Browser& browser, Connect connect, ServiceWorkers& workers)
    : ServiceWorkerFetcher(browser.loop(), [&browser] { return browser.newId(); }, std::move(connect), workers) {}

ServiceWorkerFetcher::ServiceWorkerFetcher(EventLoop& loop, NewId newId, Connect connect, ServiceWorkers& workers)
    : loop_(loop), newId_(std::move(newId)), connect_(std::move(connect)), workers_(workers) {}

ServiceWorkerFetcher::~ServiceWorkerFetcher() = default;

void ServiceWorkerFetcher::start(JobId job, const std::string& origin, const std::string& url, ScriptType type,
                                 RegistrationId registration, bool bypassCache, bool bypassCacheForImports, Time now) {
  if (jobs_.count(job)) return;
  auto created = std::make_shared<Job>();
  created->origin = origin;
  created->url = url;
  created->type = type;
  created->bypassCache = bypassCache;
  created->bypassCacheForImports = bypassCacheForImports;
  created->registration = registration;
  jobs_[job] = std::move(created);
  // Behind the waiting jobs, a job waits too, even if a slot is free: the slot is theirs.
  if (running() >= kMaxScriptJobs || !waiting_.empty()) {
    waiting_.push_back(job);
    return;
  }
  run(job, now);
}

size_t ServiceWorkerFetcher::running() const {
  size_t n = 0;
  for (const auto& [job, j] : jobs_) n += j->running;
  return n;
}

// Starts a job in a slot. Nothing is answered here: the Host may not be answered in its own call.
void ServiceWorkerFetcher::run(JobId job, Time now) {
  Job& j = *jobs_.at(job);
  j.running = true;
  j.startedAt = now.steady;
  j.newest = workers_.newestScript(j.registration);
  j.reuse = reusable(j.newest, j.url, j.type);
  // A job that cannot be asked is answered from the loop.
  const auto u = url::Url::parse(j.url);
  const auto page = url::Url::parse(j.origin);
  const std::weak_ptr<int> alive = alive_;
  if (!u || !u->isHttp() || !page || !page->isHttp()) {
    loop_.post([this, job, alive] {
      if (!alive.expired()) end(job, ScriptResponse{});
    });
    return;
  }
  auto [ours, theirs] = ipc::createSocketPair();
  const ipc::ClientId client = newId_();
  connect_(client, std::move(theirs), j.origin);
  j.channel = std::make_unique<ipc::Channel<ipc::NetworkToRenderer, ipc::RendererToNetwork>>(
      loop_, std::move(ours),
      [this, job, alive](ipc::NetworkToRenderer m) {
        if (!alive.expired()) onMessage(job, std::move(m));
      },
      [this, job, alive](std::string_view) {
        if (!alive.expired()) end(job, ScriptResponse{});
      });
  sendFetch(j, false);
}

void ServiceWorkerFetcher::startWaiting(Time now) {
  while (!waiting_.empty() && running() < kMaxScriptJobs) {
    const JobId next = waiting_.front();
    waiting_.pop_front();
    if (jobs_.count(next)) run(next, now);
  }
}

// The script is fetched first; its imports follow, one at a time, if it is the same as the newest version.
void ServiceWorkerFetcher::sendFetch(Job& job, bool isImport) {
  job.isImport = isImport;
  job.started = false;
  job.body.clear();
  job.fetch += 1;
  const std::string& url = isImport ? job.newest->imports[job.imports.size()].url : job.url;
  const bool bypass = isImport ? job.bypassCacheForImports : job.bypassCache;
  job.channel->send(startFor(job.fetch, url, isImport, bypass));
}

void ServiceWorkerFetcher::onMessage(JobId job, ipc::NetworkToRenderer message) {
  if (!jobs_.count(job)) return;  // ended while its messages were on the way
  std::visit([this, job](auto&& m) { on(job, std::move(m)); }, std::move(message));
  if (changed_) changed_();
}

void ServiceWorkerFetcher::on(JobId job, ipc::ResponseStart m) {
  const auto it = jobs_.find(job);
  if (it == jobs_.end() || m.fetch != it->second->fetch) return;
  Job& j = *it->second;
  if (j.started) return end(job, ScriptResponse{});  // a second head is a network that misbehaves
  j.started = true;
  if (!j.isImport) {
    j.head = headOf(m);
    if (!j.head.ok) end(job, ScriptResponse{});
    return;
  }
  // An import that is not a 2xx counts as unchanged. A redirect is followed, so its body is compared like any other.
  if (importFailed(m)) stageFailed(job);
}

void ServiceWorkerFetcher::on(JobId job, ipc::ResponseData m) {
  const auto it = jobs_.find(job);
  if (it == jobs_.end() || m.fetch != it->second->fetch) return;
  Job& j = *it->second;
  if (!j.started || m.bytes.size() > (32u << 10)) return end(job, ScriptResponse{});
  const size_t size = m.bytes.size();
  j.bytes += size;
  // The limit is for the script and its imports together, so a large one fails the whole job.
  if (exceedsLimit(j.bytes)) return end(job, ScriptResponse{});
  j.body.append(reinterpret_cast<const char*>(m.bytes.data()), size);
  j.channel->send(ipc::DataUsed{j.fetch, static_cast<uint32_t>(size)});
}

void ServiceWorkerFetcher::on(JobId job, ipc::ResponseEnd m) {
  const auto it = jobs_.find(job);
  if (it == jobs_.end() || m.fetch != it->second->fetch) return;
  // An error from the network, or an end without a head, is a failed fetch.
  if (!m.error.empty() || !it->second->started) return stageFailed(job);
  stageDone(job);
}

// The fetch in progress failed. The script's failure fails the job; an import's counts as unchanged.
void ServiceWorkerFetcher::stageFailed(JobId job) {
  const auto it = jobs_.find(job);
  if (it == jobs_.end()) return;
  Job& j = *it->second;
  if (!j.isImport) return end(job, ScriptResponse{});
  // Nothing more of this fetch is wanted; a CancelFetch for one that has ended has no effect.
  j.channel->send(ipc::CancelFetch{j.fetch});
  j.imports.push_back(FetchedImport{});
  nextStage(job);
}

void ServiceWorkerFetcher::stageDone(JobId job) {
  const auto it = jobs_.find(job);
  if (it == jobs_.end()) return;
  Job& j = *it->second;
  if (j.isImport) {
    j.imports.push_back(FetchedImport{true, std::move(j.body)});
    return nextStage(job);
  }
  j.script = std::move(j.body);
  j.body.clear();
  OriginBodies bodies(workers_, j.origin);
  const FetchedScript fetched{j.head, j.script};
  if (sameAsNewest(fetched, j.reuse, bodies) && !j.reuse->imports.empty()) return sendFetch(j, true);
  end(job, decide(fetched, j.reuse, {}, bodies));
}

// Fetches the next import, or answers once all of them are in.
void ServiceWorkerFetcher::nextStage(JobId job) {
  const auto it = jobs_.find(job);
  if (it == jobs_.end()) return;
  Job& j = *it->second;
  if (j.imports.size() < j.newest->imports.size()) return sendFetch(j, true);
  OriginBodies bodies(workers_, j.origin);
  end(job, decide(FetchedScript{j.head, j.script}, j.reuse, j.imports, bodies));
}

void ServiceWorkerFetcher::end(JobId job, ScriptResponse response) { endAt(job, std::move(response), currentTime()); }

// The slot of the job is free before the state hears of it, so the next waiting job starts first.
void ServiceWorkerFetcher::endAt(JobId job, ScriptResponse response, Time now) {
  const auto it = jobs_.find(job);
  if (it == jobs_.end()) return;
  // Closing the channel ends the network's fetch. The job is kept until the loop is back, as this may be one
  // of its own callbacks.
  std::shared_ptr<Job> j = std::move(it->second);
  jobs_.erase(it);
  loop_.post([keep = std::move(j)] {});
  std::erase(waiting_, job);
  startWaiting(now);
  workers_.fetched(job, response, now);
}

void ServiceWorkerFetcher::timePasses(Time now) {
  std::vector<JobId> late;
  for (const auto& [job, j] : jobs_) {
    if (j->running && timedOut(j->startedAt, now.steady)) late.push_back(job);
  }
  for (const JobId job : late) endAt(job, ScriptResponse{}, now);
}

std::optional<int64_t> ServiceWorkerFetcher::nextTimer() const {
  std::optional<int64_t> next;
  for (const auto& [job, j] : jobs_) {
    if (!j->running) continue;
    const int64_t at = j->startedAt + kFetchTimeoutMs;
    if (!next || at < *next) next = at;
  }
  return next;
}

}  // namespace twb::browser
