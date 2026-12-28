#include "browser/service_worker_state.h"

#include <algorithm>
#include <array>
#include <cstdlib>

#include "url/url.h"

namespace twb::browser {
namespace {

constexpr int64_t kIdleLimit = 30'000;          // ms without events
constexpr int64_t kEventLimit = 300'000;        // ms for one event
constexpr int64_t kStartLimit = 60'000;         // ms for a worker to say it is ready
constexpr int64_t kCheckAge = 24 * 60 * 60 * 1000;
constexpr int64_t kNavigationCheck = 60'000;    // ms since the last check, at a navigation in scope
constexpr size_t kMaxRegistrations = 100;       // per origin
constexpr size_t kMaxImports = 200;
constexpr uint64_t kMaxScriptBytes = uint64_t{16} << 20;  // a version, with imports
constexpr uint32_t kMaxFailedStarts = 3;
constexpr int64_t kSaveAge = 12 * 60 * 60 * 1000;  // a lastCheck is written again after this long

std::optional<url::Url> parse(const std::string& input, const url::Url* base = nullptr) {
  return url::Url::parse(input, base);
}

std::string withoutFragment(const url::Url& u) { return u.href(false); }

// The directory of a script, as a scope: "https://a.test/sw/" for "https://a.test/sw/worker.js".
std::string directoryOf(const url::Url& script) {
  std::string path = script.path();
  path.erase(path.rfind('/') + 1);
  return script.origin() + path;
}

std::string lowered(std::string s) {
  for (char& c : s) {
    if (c >= 'A' && c <= 'Z') c = static_cast<char>(c - 'A' + 'a');
  }
  return s;
}

// The spec refuses these in paths, as they would let a scope look like another directory.
bool hasEncodedSlash(const std::string& path) {
  const std::string p = lowered(path);
  return p.find("%2f") != std::string::npos || p.find("%5c") != std::string::npos;
}

// The JavaScript MIME types of the HTML standard, as the same list as the page's own check.
bool isJavaScript(std::string mime) {
  if (const auto semi = mime.find(';'); semi != std::string::npos) mime.erase(semi);
  while (!mime.empty() && (mime.back() == ' ' || mime.back() == '\t')) mime.pop_back();
  while (!mime.empty() && (mime.front() == ' ' || mime.front() == '\t')) mime.erase(mime.begin());
  mime = lowered(mime);
  static constexpr std::array kTypes = {
      "application/ecmascript", "application/javascript", "application/x-ecmascript", "application/x-javascript",
      "text/ecmascript", "text/javascript", "text/javascript1.0", "text/javascript1.1", "text/javascript1.2",
      "text/javascript1.3", "text/javascript1.4", "text/javascript1.5", "text/jscript", "text/livescript",
      "text/x-ecmascript", "text/x-javascript"};
  return std::any_of(kTypes.begin(), kTypes.end(), [&](const char* t) { return mime == t; });
}

// 127.0.0.0/8, written as four decimal numbers.
bool isLoopbackAddress(const std::string& host) {
  if (!host.starts_with("127.")) return false;
  size_t parts = 0;
  size_t start = 0;
  while (start <= host.size()) {
    const size_t dot = std::min(host.find('.', start), host.size());
    const std::string part = host.substr(start, dot - start);
    if (part.empty() || part.size() > 3 || !std::all_of(part.begin(), part.end(), [](char c) { return c >= '0' && c <= '9'; })) {
      return false;
    }
    if (std::atoi(part.c_str()) > 255) return false;
    ++parts;
    start = dot + 1;
  }
  return parts == 4;
}

std::vector<std::string> filesOf(const Script& script) {
  std::vector<std::string> files{script.file};
  for (const Import& i : script.imports) files.push_back(i.file);
  return files;
}

// Whether an event may be sent to a version in this state.
bool deliverable(WorkerState state, const Event& e) {
  switch (e.kind) {
    case EventKind::Install:
      return state == WorkerState::Installing;
    case EventKind::Activate:
      return state == WorkerState::Activating;
    case EventKind::Other:
      // A page and its worker may talk while the worker installs, waits or activates, when flagged.
      return state == WorkerState::Activated ||
             (e.beforeActive && (state == WorkerState::Installing || state == WorkerState::Installed ||
                                 state == WorkerState::Activating));
  }
  return false;
}

}  // namespace

bool isSecureContext(const std::string& input) {
  const auto u = parse(input);
  if (!u) return false;
  if (u->scheme() == "https") return true;
  if (u->scheme() != "http") return false;
  const std::string host = u->host();
  return host == "localhost" || host.ends_with(".localhost") || host == "[::1]" || isLoopbackAddress(host);
}

// ---- Registrations and queries ----

void ServiceWorkerState::restore(const std::string& origin, const std::vector<PersistedRegistration>& stored) {
  for (const PersistedRegistration& p : stored) {
    if (p.key == 0) continue;
    uint64_t& next = nextKey_[origin];
    if (next <= p.key) next = p.key + 1;
    if (!p.waiting && !p.active) continue;
    const auto scope = parse(p.scope);
    if (!scope || !scope->isHttp() || scope->origin() != origin || registrationFor(p.scope)) continue;

    Registration r;
    r.id = nextRegistration_++;
    r.key = p.key;
    r.origin = origin;
    r.scope = p.scope;
    r.updateViaCache = p.updateViaCache;
    r.lastCheck = p.lastCheck;
    r.savedLastCheck = p.lastCheck;
    if (p.waiting) {
      Version v;
      v.id = nextVersion_++;
      v.registration = r.id;
      v.state = WorkerState::Installed;
      v.script = *p.waiting;
      versions_[v.id] = v;
      r.waiting = v.id;
    }
    if (p.active) {
      Version v;
      v.id = nextVersion_++;
      v.registration = r.id;
      v.state = WorkerState::Activated;
      v.script = *p.active;
      versions_[v.id] = v;
      r.active = v.id;
    }
    registrations_[r.id] = r;
  }
}

const Registration* ServiceWorkerState::registration(RegistrationId id) const {
  const auto it = registrations_.find(id);
  return it == registrations_.end() ? nullptr : &it->second;
}

const Version* ServiceWorkerState::version(VersionId id) const {
  const auto it = versions_.find(id);
  return it == versions_.end() ? nullptr : &it->second;
}

std::optional<RegistrationId> ServiceWorkerState::registrationFor(const std::string& scope) const {
  for (const auto& [id, r] : registrations_) {
    if (r.scope == scope && !r.unregistered) return id;
  }
  return std::nullopt;
}

std::vector<RegistrationId> ServiceWorkerState::registrationsOf(const std::string& origin) const {
  std::vector<RegistrationId> ids;
  for (const auto& [id, r] : registrations_) {
    if (!r.unregistered && r.origin == origin) ids.push_back(id);
  }
  return ids;
}

std::optional<VersionId> ServiceWorkerState::controller(PageId page) const {
  const auto it = pages_.find(page);
  return it == pages_.end() ? std::nullopt : it->second.controller;
}

std::optional<PersistedRegistration> ServiceWorkerState::persisted(RegistrationId id) const {
  const Registration* r = registration(id);
  if (!r || r->unregistered) return std::nullopt;
  PersistedRegistration p;
  p.key = r->key;
  p.scope = r->scope;
  p.updateViaCache = r->updateViaCache;
  p.lastCheck = r->lastCheck;
  if (r->waiting) p.waiting = versions_.at(*r->waiting).script;
  if (r->active) p.active = versions_.at(*r->active).script;
  if (!p.waiting && !p.active) return std::nullopt;
  return p;
}

const Registration* ServiceWorkerState::matching(const std::string& origin, const std::string& url) const {
  const Registration* best = nullptr;
  for (const auto& [id, r] : registrations_) {
    if (r.unregistered || r.origin != origin || !url.starts_with(r.scope)) continue;
    if (!best || r.scope.size() > best->scope.size()) best = &r;
  }
  return best;
}

uint32_t ServiceWorkerState::countFor(const std::string& origin) const {
  uint32_t n = 0;
  for (const auto& [id, r] : registrations_) n += r.origin == origin;
  return n;
}

// Requests of the jobs that wait: a job without requests (a navigation's update) counts as one.
uint32_t ServiceWorkerState::waitingRequestsFor(const std::string& origin) const {
  uint32_t n = 0;
  for (const auto& [id, j] : jobs_) {
    if (j.origin == origin && !j.started) n += std::max<uint32_t>(1, static_cast<uint32_t>(j.requests.size()));
  }
  return n;
}

// A request that does not run at once waits behind the queue: it needs room for one more waiting request.
bool ServiceWorkerState::hasRoom(const std::string& origin, const std::string& scope) const {
  const auto q = queues_.find(scope);
  if (q == queues_.end() || q->second.empty()) return true;
  return waitingRequestsFor(origin) < kMaxWaitingJobs;
}

bool ServiceWorkerState::updateQueued(RegistrationId id, const std::string& scope) const {
  const auto q = queues_.find(scope);
  if (q == queues_.end()) return false;
  for (const JobId j : q->second) {
    const Job& job = jobs_.at(j);
    if (job.kind == JobKind::Update && job.registration == id) return true;
  }
  return false;
}

// The newest version: the waiting one, else the active one. Its script is the registration's script.
const Version* ServiceWorkerState::newestOf(const Registration& r) const {
  if (r.waiting) return &versions_.at(*r.waiting);
  if (r.active) return &versions_.at(*r.active);
  return nullptr;
}

bool ServiceWorkerState::hasPendingOther(const Version& v) const {
  for (const Event& e : v.queued) {
    if (e.kind == EventKind::Other) return true;
  }
  for (const Event& e : v.inFlight) {
    if (e.kind == EventKind::Other) return true;
  }
  return false;
}

std::string ServiceWorkerState::originOf(VersionId id) const {
  return registrations_.at(versions_.at(id).registration).origin;
}

// Emits a Save. lastCheck is only written with a Save, so this records which one was written.
void ServiceWorkerState::saveRegistration(RegistrationId id, Actions& out) {
  Registration& r = registrations_.at(id);
  if (r.unregistered) return;
  r.savedLastCheck = r.lastCheck;
  out.push_back(Save{id});
}

uint32_t ServiceWorkerState::users(VersionId version) const {
  uint32_t n = 0;
  for (const auto& [id, p] : pages_) n += p.controller == version;
  return n;
}

bool ServiceWorkerState::isUsed(const Registration& r) const {
  for (const auto& [id, p] : pages_) {
    if (!p.controller) continue;
    const auto v = versions_.find(*p.controller);
    if (v != versions_.end() && v->second.registration == r.id) return true;
  }
  return false;
}

// The last check is over a day old, or in the future: the fetch goes around the HTTP cache.
bool ServiceWorkerState::isStale(const Registration& r, Time now) const {
  return now.wall - r.lastCheck > kCheckAge || r.lastCheck > now.wall;
}

void ServiceWorkerState::notify(const Registration& r, Actions& out) {
  const auto snapshot = [this](const std::optional<VersionId>& id) -> std::optional<VersionSnapshot> {
    const Version* v = id ? version(*id) : nullptr;
    if (!v) return std::nullopt;
    return VersionSnapshot{*id, v->registration, v->state, v->script.url};
  };
  RegistrationSnapshot view;
  view.id = r.id;
  view.scope = r.scope;
  view.updateViaCache = r.updateViaCache;
  view.installing = snapshot(r.installing);
  view.waiting = snapshot(r.waiting);
  view.active = snapshot(r.active);
  out.push_back(RegistrationChanged{r.id, r.origin, std::move(view)});
}

void ServiceWorkerState::resolveAll(const std::vector<RequestId>& requests, Actions& out, ErrorType error,
                                    const std::string& message, RegistrationId registration, bool value) {
  for (const RequestId request : requests) out.push_back(Resolve{request, error, message, registration, value});
}

// ---- Calls of pages ----

Actions ServiceWorkerState::registerWorker(PageId page, RequestId request, const std::string& scriptInput,
                                           const std::optional<std::string>& scopeInput, ScriptType type,
                                           UpdateViaCache updateViaCache, Time now) {
  Actions out;
  const auto pit = pages_.find(page);
  if (pit == pages_.end()) {
    resolveAll({request}, out, ErrorType::Abort, "the page is gone");
    return out;
  }
  const std::string origin = pit->second.origin;
  if (!isSecureContext(pit->second.url)) {
    resolveAll({request}, out, ErrorType::Type, "service workers need a secure context");
    return out;
  }
  if (scriptInput.size() > kMaxWorkerUrl || (scopeInput && scopeInput->size() > kMaxWorkerUrl)) {
    resolveAll({request}, out, ErrorType::Type, "the URL is too long");
    return out;
  }
  const auto pageUrl = parse(pit->second.url);
  const auto script = parse(scriptInput, &*pageUrl);
  // Malformed addresses are TypeErrors, whatever origin they name; only then is the origin looked at.
  if (!script || !script->isHttp() || hasEncodedSlash(script->path())) {
    resolveAll({request}, out, ErrorType::Type, "the script URL is not valid, or has %2f or %5c");
    return out;
  }
  if (script->origin() != origin) {
    resolveAll({request}, out, ErrorType::Security, "the script is not of this origin");
    return out;
  }
  std::string scope = directoryOf(*script);
  if (scopeInput) {
    const auto s = parse(*scopeInput, &*pageUrl);
    if (!s || !s->isHttp()) {
      resolveAll({request}, out, ErrorType::Type, "the scope URL is not valid");
      return out;
    }
    if (hasEncodedSlash(s->path())) {
      resolveAll({request}, out, ErrorType::Type, "the scope has %2f or %5c");
      return out;
    }
    if (s->origin() != origin) {
      resolveAll({request}, out, ErrorType::Security, "the scope is not of this origin");
      return out;
    }
    scope = withoutFragment(*s);
  }
  const std::string scriptUrl = withoutFragment(*script);

  // Whether the same script is already the newest version is checked when the job starts, not here: an
  // unregister() queued before this call must not leave it answered with a registration that goes.
  if (!registrationFor(scope) && countFor(origin) >= kMaxRegistrations) {
    resolveAll({request}, out, ErrorType::Quota, "too many registrations for this origin");
    return out;
  }
  if (!hasRoom(origin, scope)) {
    resolveAll({request}, out, ErrorType::Quota, "too many waiting registrations for this origin");
    return out;
  }
  Job job;
  job.kind = JobKind::Register;
  job.origin = origin;
  job.scope = scope;
  job.scriptUrl = scriptUrl;
  job.type = type;
  job.updateViaCache = updateViaCache;
  job.requests.push_back(request);
  enqueue(scope, std::move(job), now, out);
  return out;
}

Actions ServiceWorkerState::update(PageId page, RequestId request, RegistrationId id, Time now) {
  const auto pit = pages_.find(page);
  if (pit == pages_.end()) {
    Actions out;
    resolveAll({request}, out, ErrorType::Abort, "the page is gone");
    return out;
  }
  const Registration* r = registration(id);
  if (r && r->origin != pit->second.origin) return Actions{EndPage{page}};
  return updateFor(pit->second.origin, request, id, now);
}

Actions ServiceWorkerState::updateFor(const std::string& origin, RequestId request, RegistrationId id, Time now) {
  Actions out;
  const Registration* r = registration(id);
  if (!r || r->origin != origin) {
    resolveAll({request}, out, ErrorType::InvalidState, "the registration is gone");
    return out;
  }
  if (r->unregistered) {
    resolveAll({request}, out, ErrorType::Type, "the registration is being unregistered");
    return out;
  }
  if (!hasRoom(r->origin, r->scope)) {
    resolveAll({request}, out, ErrorType::Quota, "too many waiting registrations for this origin");
    return out;
  }
  // The script, its type and updateViaCache are read when the job starts: they are those of the newest version.
  Job job;
  job.kind = JobKind::Update;
  job.origin = r->origin;
  job.scope = r->scope;
  job.registration = id;
  job.requests.push_back(request);
  enqueue(r->scope, std::move(job), now, out);
  return out;
}

Actions ServiceWorkerState::unregister(PageId page, RequestId request, RegistrationId id, Time now) {
  const auto pit = pages_.find(page);
  if (pit == pages_.end()) {
    Actions out;
    resolveAll({request}, out, ErrorType::Abort, "the page is gone");
    return out;
  }
  const Registration* r = registration(id);
  if (r && r->origin != pit->second.origin) return Actions{EndPage{page}};
  return unregisterFor(pit->second.origin, request, id, now);
}

Actions ServiceWorkerState::unregisterFor(const std::string& origin, RequestId request, RegistrationId id, Time now) {
  Actions out;
  const Registration* r = registration(id);
  if (r && r->origin != origin) {
    resolveAll({request}, out, ErrorType::InvalidState, "the registration is gone");
    return out;
  }
  if (!r) {
    resolveAll({request}, out, ErrorType::None, "", 0, false);
    return out;
  }
  if (!hasRoom(r->origin, r->scope)) {
    resolveAll({request}, out, ErrorType::Quota, "too many waiting registrations for this origin");
    return out;
  }
  // The flag is set when the job runs, so that register() calls queued before keep their order.
  Job job;
  job.kind = JobKind::Unregister;
  job.origin = r->origin;
  job.scope = r->scope;
  job.registration = id;
  job.requests.push_back(request);
  enqueue(r->scope, std::move(job), now, out);
  return out;
}

Actions ServiceWorkerState::pageCreated(PageId page, const std::string& url, Time now) {
  Actions out;
  if (pages_.count(page)) out = pageGone(page, now);
  Page p;
  const auto u = parse(url);
  if (u && u->isHttp() && isSecureContext(url)) {
    p.origin = u->origin();
    p.url = withoutFragment(*u);
  }
  if (!p.origin.empty()) {
    if (const Registration* found = matching(p.origin, p.url)) {
      const RegistrationId rid = found->id;
      // A navigation lets the failing workers of this registration start again.
      for (auto& [id, v] : versions_) {
        if (v.registration == rid) v.failedStarts = 0;
      }
      // A waiting version whose pages are gone (after a restore, say) activates before this page is controlled.
      maybeActivate(rid, now, out);
      const std::optional<VersionId> active = registrations_.at(rid).active;
      if (active) {
        const WorkerState state = versions_.at(*active).state;
        if (state == WorkerState::Activated || state == WorkerState::Activating) p.controller = active;
      }
      // Checked at each navigation in scope, when the last check is over a minute old (or in the future). Skipped
      // when an update of this registration is queued already, or the origin has no room.
      const Registration& r = registrations_.at(rid);
      if (!r.unregistered && (now.wall - r.lastCheck > kNavigationCheck || r.lastCheck > now.wall) &&
          !updateQueued(rid, r.scope) && hasRoom(r.origin, r.scope)) {
        Job job;
        job.kind = JobKind::Update;
        job.origin = r.origin;
        job.scope = r.scope;
        job.registration = rid;
        enqueue(r.scope, std::move(job), now, out);
      }
    }
  }
  pages_[page] = p;
  return out;
}

Actions ServiceWorkerState::pageGone(PageId page, Time now) {
  Actions out;
  const auto it = pages_.find(page);
  if (it == pages_.end()) return out;
  const std::optional<VersionId> controlled = it->second.controller;
  pages_.erase(it);
  if (!controlled) return out;
  const auto v = versions_.find(*controlled);
  if (v == versions_.end()) return out;
  const RegistrationId rid = v->second.registration;
  maybeDrop(*controlled, out);
  maybeActivate(rid, now, out);
  settle(rid, out);
  return out;
}

Actions ServiceWorkerState::clear() { return clearMatching(nullptr); }

Actions ServiceWorkerState::clear(const std::string& origin) { return clearMatching(&origin); }

Actions ServiceWorkerState::clearMatching(const std::string* origin) {
  Actions out;
  const auto ofOrigin = [&](const std::string& o) { return !origin || o == *origin; };
  for (auto& [id, p] : pages_) {
    if (p.controller && ofOrigin(p.origin)) {
      p.controller.reset();
      out.push_back(ControllerChanged{id, std::nullopt});
    }
  }
  // The jobs that are dropped are answered, so that no page waits for them.
  for (auto q = queues_.begin(); q != queues_.end();) {
    if (origin && !q->first.starts_with(*origin + "/")) {
      ++q;
      continue;
    }
    for (const JobId id : q->second) {
      const auto job = jobs_.find(id);
      if (job == jobs_.end()) continue;
      resolveAll(job->second.requests, out, ErrorType::Abort, "the registrations were cleared");
      jobs_.erase(job);
    }
    q = queues_.erase(q);
  }
  std::vector<RegistrationId> gone;
  for (const auto& [id, r] : registrations_) {
    if (ofOrigin(r.origin)) gone.push_back(id);
  }
  for (const RegistrationId id : gone) drop(id, out);
  return out;
}

// ---- Jobs ----

// A job joins the last job of its scope's queue if that has not started and is the same thing; never an earlier one.
void ServiceWorkerState::enqueue(std::string scope, Job job, Time now, Actions& out) {
  std::deque<JobId>& queue = queues_[scope];
  if (!queue.empty()) {
    Job& last = jobs_.at(queue.back());
    if (!last.started && last.kind == job.kind && last.scriptUrl == job.scriptUrl && last.type == job.type &&
        last.updateViaCache == job.updateViaCache && last.registration == job.registration) {
      last.requests.insert(last.requests.end(), job.requests.begin(), job.requests.end());
      return;
    }
  }
  const JobId id = nextJob_++;
  jobs_[id] = std::move(job);
  queue.push_back(id);
  startNext(scope, now, out);
}

void ServiceWorkerState::startNext(const std::string& scope, Time now, Actions& out) {
  const auto q = queues_.find(scope);
  if (q == queues_.end()) return;
  if (q->second.empty()) {
    queues_.erase(q);
    return;
  }
  const JobId id = q->second.front();
  Job& job = jobs_.at(id);
  if (job.started) return;
  job.started = true;
  if (job.kind == JobKind::Unregister) {
    const auto it = registrations_.find(job.registration);
    const bool found = it != registrations_.end();
    if (found) {
      Registration& r = it->second;
      r.unregistered = true;
      if (!isUsed(r) && !r.installing) {
        drop(job.registration, out);
      } else {
        // The record goes now, so that a crash does not bring it back; the files go when no page uses them.
        out.push_back(Remove{r.origin, r.key, {}});
        settle(job.registration, out);
      }
    }
    resolveAll(job.requests, out, ErrorType::None, "", 0, found);
    completeJob(scope, now, out);
    return;
  }
  if (job.kind == JobKind::Register) {
    // The same script and type as the newest version: nothing to fetch.
    if (const auto existing = registrationFor(scope)) {
      const Registration& r = registrations_.at(*existing);
      const Version* newest = newestOf(r);
      if (newest && newest->script.url == job.scriptUrl && newest->script.type == job.type &&
          r.updateViaCache == job.updateViaCache) {
        resolveAll(job.requests, out, ErrorType::None, "", *existing, true);
        completeJob(scope, now, out);
        return;
      }
    }
  } else {
    // An update fetches the script of the newest version, as it is now.
    const Registration* r = registration(job.registration);
    const Version* newest = r && !r->unregistered ? newestOf(*r) : nullptr;
    if (!newest) {
      // A registration with a pending unregister() (the uninstalling flag) is a TypeError, as the spec's Update has it.
      if (r && r->unregistered) resolveAll(job.requests, out, ErrorType::Type, "the registration is being unregistered");
      else resolveAll(job.requests, out, ErrorType::InvalidState, "the registration is gone");
      completeJob(scope, now, out);
      return;
    }
    job.scriptUrl = newest->script.url;
    job.type = newest->script.type;
    job.updateViaCache = r->updateViaCache;
  }
  RegistrationId target = job.registration;
  bool bypass = job.updateViaCache != UpdateViaCache::All;
  bool stale = false;
  if (job.kind == JobKind::Register) target = registrationFor(scope).value_or(0);
  if (target) {
    if (const Registration* r = registration(target)) stale = isStale(*r, now);
  }
  bypass = bypass || stale;
  const bool bypassImports = job.updateViaCache == UpdateViaCache::None || stale;
  out.push_back(FetchScript{id, job.scriptUrl, job.type, target, bypass, bypassImports});
}

void ServiceWorkerState::completeJob(const std::string& scope, Time now, Actions& out) {
  const auto q = queues_.find(scope);
  if (q == queues_.end() || q->second.empty()) return;
  jobs_.erase(q->second.front());
  q->second.pop_front();
  startNext(scope, now, out);
}

Actions ServiceWorkerState::scriptFetched(JobId id, const ScriptResponse& response, Time now) {
  Actions out;
  const auto jit = jobs_.find(id);
  // An unknown job: the caller removes response.file itself, as the state has no origin for it.
  if (jit == jobs_.end() || !jit->second.started) return out;
  const Job job = jit->second;
  const std::string scope = job.scope;
  const auto fail = [&](ErrorType error, const std::string& message) {
    if (!response.file.empty()) out.push_back(RemoveFiles{job.origin, {response.file}});
    resolveAll(job.requests, out, error, message);
    completeJob(scope, now, out);
  };

  // Fetched, but not stored: the quota error, which is the one that a store that is full or not writable gives.
  if (response.storeFailed) {
    fail(ErrorType::Quota, "the script cannot be stored");
    return out;
  }
  // A redirected script is a SecurityError, a failed fetch a TypeError (the spec's Update step).
  if (response.redirected) {
    fail(ErrorType::Security, "the script redirects");
    return out;
  }
  if (!response.ok) {
    fail(ErrorType::Type, "the script cannot be fetched");
    return out;
  }
  if (!isJavaScript(response.mimeType)) {
    fail(ErrorType::Security, "the script is not JavaScript");
    return out;
  }
  if (response.bytes > kMaxScriptBytes) {
    fail(ErrorType::Type, "the script is too big");
    return out;
  }
  // Longer strings do not fit in a stored record, and would make the registration unreadable later.
  if (response.mimeType.size() > kMaxRecordString || response.csp.size() > kMaxRecordString ||
      response.referrerPolicy.size() > kMaxRecordString) {
    fail(ErrorType::Type, "a header of the script is too long");
    return out;
  }
  const auto script = parse(job.scriptUrl);
  std::string allowed = directoryOf(*script);
  if (response.serviceWorkerAllowed) {
    const auto header = parse(*response.serviceWorkerAllowed, &*script);
    if (!header || header->origin() != script->origin()) {
      fail(ErrorType::Security, "Service-Worker-Allowed is not valid");
      return out;
    }
    // A plain prefix of the scope.
    allowed = withoutFragment(*header);
  }
  if (!job.scope.starts_with(allowed)) {
    fail(ErrorType::Security, "the scope is outside of the script's directory");
    return out;
  }

  RegistrationId rid = 0;
  if (job.kind == JobKind::Update) {
    const Registration* given = registration(job.registration);
    if (!given || given->unregistered) {
      fail(ErrorType::Abort, "the registration is gone");
      return out;
    }
    rid = job.registration;
  } else {
    rid = registrationFor(scope).value_or(0);
  }

  // Unchanged: the newest version has the same script URL and type, and the bytes are the same.
  const Version* newest = rid ? newestOf(*registration(rid)) : nullptr;
  const bool unchanged = newest && response.sameAsNewest && newest->script.url == job.scriptUrl &&
                         newest->script.type == job.type;
  // A new version needs its body.
  if (!unchanged && response.file.empty()) {
    fail(ErrorType::Abort, "the script could not be stored");
    return out;
  }
  if (unchanged) {
    Registration& r = registrations_.at(rid);
    const bool settingChanged = r.updateViaCache != job.updateViaCache;
    r.updateViaCache = job.updateViaCache;
    r.lastCheck = now.wall;
    // lastCheck alone is written again only after kSaveAge, not at every check.
    if (settingChanged || now.wall - r.savedLastCheck > kSaveAge || r.savedLastCheck > now.wall) {
      saveRegistration(rid, out);
    }
    // The pages hold the registration as a live object: they must see the new updateViaCache before this answer.
    if (settingChanged) notify(r, out);
    if (!response.file.empty()) out.push_back(RemoveFiles{job.origin, {response.file}});
    resolveAll(job.requests, out, ErrorType::None, "", rid, true);
    completeJob(scope, now, out);
    return out;
  }

  if (!rid) {
    if (countFor(job.origin) >= kMaxRegistrations) {
      fail(ErrorType::Quota, "too many registrations for this origin");
      return out;
    }
    Registration created;
    created.id = nextRegistration_++;
    uint64_t& next = nextKey_[job.origin];
    if (next == 0) next = 1;
    created.key = next++;
    created.origin = job.origin;
    created.scope = scope;
    registrations_[created.id] = created;
    rid = created.id;
  }
  Registration& r = registrations_.at(rid);
  r.updateViaCache = job.updateViaCache;
  r.lastCheck = now.wall;

  Version v;
  v.id = nextVersion_++;
  v.registration = rid;
  v.state = WorkerState::Installing;
  v.script.url = job.scriptUrl;
  v.script.type = job.type;
  v.script.file = response.file;
  v.script.mimeType = response.mimeType;
  v.script.csp = response.csp;
  v.script.referrerPolicy = response.referrerPolicy;
  v.script.bytes = response.bytes;
  // Until its first run tells, a new version is not known to listen for fetch.
  v.script.hasFetch = false;
  versions_[v.id] = v;
  r.installing = v.id;
  // The register() promise resolves first; pages then see the installing version (updatefound).
  resolveAll(job.requests, out, ErrorType::None, "", rid, true);
  notify(r, out);
  queueEvent(v.id, Event{EventKind::Install, 0, false, 0}, now, out);
  return out;
}

bool ServiceWorkerState::setHasFetch(VersionId id, bool hasFetch) {
  const auto it = versions_.find(id);
  if (it == versions_.end() || it->second.state != WorkerState::Installing || it->second.hasFetchKnown) return false;
  it->second.script.hasFetch = hasFetch;
  it->second.hasFetchKnown = true;
  return true;
}

bool ServiceWorkerState::importScripts(VersionId id, const std::string& url, const std::string& file, uint64_t bytes) {
  const auto it = versions_.find(id);
  if (it == versions_.end() || it->second.state != WorkerState::Installing) return false;
  Script& script = it->second.script;
  for (const Import& i : script.imports) {
    if (i.url == url) return true;  // known; the caller keeps the file it has
  }
  if (script.imports.size() >= kMaxImports) return false;
  uint64_t total = script.bytes + bytes;
  for (const Import& i : script.imports) total += i.bytes;
  if (total > kMaxScriptBytes) return false;
  script.imports.push_back({url, file, bytes});
  return true;
}

// ---- Events and workers ----

void ServiceWorkerState::queueEvent(VersionId id, Event event, Time now, Actions& out) {
  const auto it = versions_.find(id);
  if (it == versions_.end()) {
    if (event.kind == EventKind::Other) out.push_back(EventFailed{id, event.id});
    return;
  }
  Version& v = it->second;
  if (event.kind == EventKind::Other && v.queued.size() >= kMaxWaitingEvents) {
    out.push_back(EventFailed{id, event.id});
    return;
  }
  v.queued.push_back(event);
  if (v.running) {
    deliver(id, now, out);
  } else if (v.failedStarts >= kMaxFailedStarts) {
    failAll(id, now, out);
  } else if (!v.startingAt) {
    v.startingAt = now.steady;
    out.push_back(StartWorker{id});
  }
}

// Sends every queued event that may go now. An event that may not go stays queued, and does not hold back the
// ones behind it: a lifecycle event must not wait for a message that waits for the activation.
void ServiceWorkerState::deliver(VersionId id, Time now, Actions& out) {
  const auto it = versions_.find(id);
  if (it == versions_.end() || !it->second.running) return;
  Version& v = it->second;
  for (auto q = v.queued.begin(); q != v.queued.end();) {
    if (!deliverable(v.state, *q)) {
      ++q;
      continue;
    }
    Event e = *q;
    q = v.queued.erase(q);
    e.sentAt = now.steady;
    v.inFlight.push_back(e);
    out.push_back(SendEvent{id, e.kind, e.id});
  }
}

// Answers every event of a version as failed. The lifecycle ones have their own outcome.
void ServiceWorkerState::failAll(VersionId id, Time now, Actions& out) {
  const auto it = versions_.find(id);
  if (it == versions_.end()) return;
  const RegistrationId rid = it->second.registration;
  std::vector<Event> events(it->second.queued.begin(), it->second.queued.end());
  events.insert(events.end(), it->second.inFlight.begin(), it->second.inFlight.end());
  it->second.queued.clear();
  it->second.inFlight.clear();
  bool install = false;
  bool activate = false;
  for (const Event& e : events) {
    if (e.kind == EventKind::Other) {
      out.push_back(EventFailed{id, e.id});
    } else if (e.kind == EventKind::Install) {
      install = true;
    } else {
      activate = true;
    }
  }
  if (install) installDone(id, false, now, out);
  if (activate) activateDone(id, now, out);
  maybeActivate(rid, now, out);  // the events of the old active version are gone now
}

Actions ServiceWorkerState::workerReady(VersionId id, Time now) {
  Actions out;
  const auto it = versions_.find(id);
  // A worker that was not started, or was given up already, is not ready.
  if (it == versions_.end() || !it->second.startingAt) return out;
  Version& v = it->second;
  v.running = true;
  v.startingAt.reset();
  v.failedStarts = 0;
  v.usedAt = now.steady;
  deliver(id, now, out);
  return out;
}

Actions ServiceWorkerState::workerFailedToStart(VersionId id, Time now) {
  Actions out;
  const auto it = versions_.find(id);
  if (it == versions_.end() || !it->second.startingAt) return out;
  it->second.running = false;
  it->second.startingAt.reset();
  ++it->second.failedStarts;
  failAll(id, now, out);
  afterEnd(id, now, out);
  return out;
}

Actions ServiceWorkerState::workerEnded(VersionId id, Time now) {
  Actions out;
  const auto it = versions_.find(id);
  if (it == versions_.end()) return out;
  it->second.running = false;
  it->second.startingAt.reset();
  failAll(id, now, out);
  afterEnd(id, now, out);
  return out;
}

Actions ServiceWorkerState::timePasses(Time now) {
  Actions out;
  std::vector<VersionId> timedOut;
  std::vector<VersionId> notStarted;
  std::vector<VersionId> idle;
  for (const auto& [id, v] : versions_) {
    if (v.running) {
      bool late = false;
      for (const Event& e : v.inFlight) late = late || now.steady - e.sentAt >= kEventLimit;
      if (late) {
        timedOut.push_back(id);
      } else if (v.inFlight.empty() && v.queued.empty() && now.steady - v.usedAt >= kIdleLimit) {
        idle.push_back(id);
      }
    } else if (v.startingAt && now.steady - *v.startingAt >= kStartLimit) {
      notStarted.push_back(id);
    }
  }
  for (const VersionId id : timedOut) {
    const auto it = versions_.find(id);
    if (it == versions_.end()) continue;
    it->second.running = false;
    it->second.startingAt.reset();
    out.push_back(EndWorker{id});
    failAll(id, now, out);
    afterEnd(id, now, out);
  }
  for (const VersionId id : notStarted) {
    const auto it = versions_.find(id);
    if (it == versions_.end() || it->second.running || !it->second.startingAt) continue;
    it->second.startingAt.reset();
    ++it->second.failedStarts;
    out.push_back(EndWorker{id});
    failAll(id, now, out);
    afterEnd(id, now, out);
  }
  for (const VersionId id : idle) {
    const auto it = versions_.find(id);
    if (it == versions_.end() || !it->second.running || !it->second.inFlight.empty() || !it->second.queued.empty()) continue;
    it->second.running = false;
    out.push_back(EndWorker{id});
    afterEnd(id, now, out);
  }
  return out;
}

std::optional<int64_t> ServiceWorkerState::nextTimer() const {
  std::optional<int64_t> next;
  const auto consider = [&](int64_t at) {
    if (!next || at < *next) next = at;
  };
  for (const auto& [id, v] : versions_) {
    if (v.startingAt) consider(*v.startingAt + kStartLimit);
    if (!v.running) continue;
    for (const Event& e : v.inFlight) consider(e.sentAt + kEventLimit);
    if (v.inFlight.empty() && v.queued.empty()) consider(v.usedAt + kIdleLimit);
  }
  return next;
}

Actions ServiceWorkerState::eventFinished(VersionId id, uint32_t eventId, Time now) {
  Actions out;
  const auto it = versions_.find(id);
  if (it == versions_.end()) return out;
  auto& flight = it->second.inFlight;
  const auto e = std::find_if(flight.begin(), flight.end(),
                              [&](const Event& x) { return x.kind == EventKind::Other && x.id == eventId; });
  if (e == flight.end()) return out;
  flight.erase(e);
  it->second.usedAt = now.steady;
  deliver(id, now, out);
  afterEnd(id, now, out);
  return out;
}

Actions ServiceWorkerState::post(VersionId id, uint32_t eventId, bool beforeActive, Time now) {
  Actions out;
  const auto it = versions_.find(id);
  if (it == versions_.end() || it->second.state == WorkerState::Redundant) {
    out.push_back(EventFailed{id, eventId});
    return out;
  }
  queueEvent(id, Event{EventKind::Other, eventId, beforeActive, 0}, now, out);
  return out;
}

// ---- Install, activate, claim, skipWaiting ----

Actions ServiceWorkerState::installFinished(VersionId id, bool ok, Time now) {
  Actions out;
  const auto it = versions_.find(id);
  if (it == versions_.end() || it->second.state != WorkerState::Installing) return out;
  auto& flight = it->second.inFlight;
  flight.erase(std::remove_if(flight.begin(), flight.end(), [](const Event& e) { return e.kind == EventKind::Install; }),
               flight.end());
  it->second.usedAt = now.steady;
  installDone(id, ok, now, out);
  return out;
}

void ServiceWorkerState::installDone(VersionId id, bool ok, Time now, Actions& out) {
  const auto vit = versions_.find(id);
  if (vit == versions_.end()) return;
  const RegistrationId rid = vit->second.registration;
  Registration& r = registrations_.at(rid);
  const std::string scope = r.scope;
  if (!ok) {
    r.installing.reset();
    const std::vector<std::string> files = filesOf(vit->second.script);
    const std::string origin = r.origin;
    dropVersion(id, out);
    out.push_back(RemoveFiles{origin, files});
    notify(r, out);
    settle(rid, out);
    completeJob(scope, now, out);
    return;
  }
  vit->second.state = WorkerState::Installed;
  r.installing.reset();
  const std::optional<VersionId> old = r.waiting;
  r.waiting = id;
  saveRegistration(rid, out);  // before anything is removed
  if (old) retire(*old, out);
  notify(r, out);
  maybeActivate(rid, now, out);
  settle(rid, out);
  completeJob(scope, now, out);
}

Actions ServiceWorkerState::activateFinished(VersionId id, Time now) {
  Actions out;
  const auto it = versions_.find(id);
  if (it == versions_.end() || it->second.state != WorkerState::Activating) return out;
  auto& flight = it->second.inFlight;
  flight.erase(std::remove_if(flight.begin(), flight.end(), [](const Event& e) { return e.kind == EventKind::Activate; }),
               flight.end());
  it->second.usedAt = now.steady;
  activateDone(id, now, out);
  return out;
}

// The version is Activated, however its activate event ended. Other events may go now.
void ServiceWorkerState::activateDone(VersionId id, Time now, Actions& out) {
  const auto it = versions_.find(id);
  if (it == versions_.end() || it->second.state != WorkerState::Activating) return;
  it->second.state = WorkerState::Activated;
  notify(registrations_.at(it->second.registration), out);
  deliver(id, now, out);
  maybeActivate(it->second.registration, now, out);
}

// A waiting version becomes active when the active one is not activating and no page uses it, or at skipWaiting.
bool ServiceWorkerState::mayActivate(const Registration& r) const {
  if (!r.waiting) return false;
  const Version& w = versions_.at(*r.waiting);
  if (w.state != WorkerState::Installed) return false;
  if (!r.active) return true;
  const Version& a = versions_.at(*r.active);
  if (a.state == WorkerState::Activating) return false;
  // "Service Worker Has No Pending Events": the active worker finishes its events first.
  if (hasPendingOther(a)) return false;
  return w.skipWaiting || users(*r.active) == 0;
}

// Makes the waiting version the active one at once: the pages of the registration move to it, the old one
// is redundant and ends, and the activate event goes to the new one.
void ServiceWorkerState::activate(RegistrationId id, Time now, Actions& out) {
  Registration& r = registrations_.at(id);
  const VersionId next = *r.waiting;
  const std::optional<VersionId> old = r.active;
  versions_.at(next).state = WorkerState::Activating;
  r.active = next;
  r.waiting.reset();
  saveRegistration(id, out);  // before the old version's files go
  // The registration comes first: a page that sees its controller change must find the new active version in it.
  notify(r, out);
  for (auto& [page, p] : pages_) {
    if (!p.controller || *p.controller == next) continue;
    const auto ctrl = versions_.find(*p.controller);
    if (ctrl == versions_.end() || ctrl->second.registration != id) continue;
    p.controller = next;
    out.push_back(ControllerChanged{page, next});
  }
  if (old && *old != next) retire(*old, out);
  queueEvent(next, Event{EventKind::Activate, 0, false, 0}, now, out);
}

void ServiceWorkerState::maybeActivate(RegistrationId id, Time now, Actions& out) {
  const auto it = registrations_.find(id);
  if (it == registrations_.end() || !mayActivate(it->second)) return;
  activate(id, now, out);
}

Actions ServiceWorkerState::skipWaiting(VersionId id, Time now) {
  Actions out;
  const auto it = versions_.find(id);
  if (it == versions_.end() || it->second.state == WorkerState::Redundant) return out;
  it->second.skipWaiting = true;
  if (it->second.state == WorkerState::Installed) maybeActivate(it->second.registration, now, out);
  return out;
}

Actions ServiceWorkerState::claim(VersionId id, RequestId request, Time now) {
  Actions out;
  const auto it = versions_.find(id);
  const bool active = it != versions_.end() &&
                      (it->second.state == WorkerState::Activated || it->second.state == WorkerState::Activating);
  if (!active || registrations_.at(it->second.registration).active != id) {
    resolveAll({request}, out, ErrorType::InvalidState, "the worker is not active");
    return out;
  }
  const RegistrationId rid = it->second.registration;
  const std::string origin = registrations_.at(rid).origin;
  // The registrations whose pages move away from one of their versions: they may activate now, or be settled.
  std::vector<RegistrationId> left;
  for (auto& [page, p] : pages_) {
    if (p.origin != origin) continue;
    const Registration* chosen = matching(p.origin, p.url);
    if (!chosen || chosen->id != rid || p.controller == id) continue;
    const std::optional<VersionId> old = p.controller;
    p.controller = id;
    if (old) {
      if (const auto ov = versions_.find(*old); ov != versions_.end()) left.push_back(ov->second.registration);
      maybeDrop(*old, out);
    }
    out.push_back(ControllerChanged{page, id});
  }
  for (const RegistrationId other : left) {
    maybeActivate(other, now, out);
    settle(other, out);
  }
  maybeActivate(rid, now, out);
  resolveAll({request}, out, ErrorType::None, "", rid, true);
  return out;
}

// ---- Dropping ----

void ServiceWorkerState::retire(VersionId id, Actions& out) {
  const auto it = versions_.find(id);
  if (it == versions_.end()) return;
  it->second.state = WorkerState::Redundant;
  maybeDrop(id, out);
}

// Ends a version: its worker stops, its events are answered as failed, and it is forgotten.
void ServiceWorkerState::dropVersion(VersionId id, Actions& out) {
  const auto it = versions_.find(id);
  if (it == versions_.end()) return;
  // A worker that is still starting runs for nothing once its version is gone: it is ended too.
  if (it->second.running || it->second.startingAt) out.push_back(EndWorker{id});
  for (const Event& e : it->second.queued) {
    if (e.kind == EventKind::Other) out.push_back(EventFailed{id, e.id});
  }
  for (const Event& e : it->second.inFlight) {
    if (e.kind == EventKind::Other) out.push_back(EventFailed{id, e.id});
  }
  versions_.erase(it);
}

void ServiceWorkerState::maybeDrop(VersionId id, Actions& out) {
  const auto it = versions_.find(id);
  if (it == versions_.end() || it->second.state != WorkerState::Redundant || users(id) > 0) return;
  const std::string origin = originOf(id);
  const std::vector<std::string> files = filesOf(it->second.script);
  dropVersion(id, out);
  out.push_back(RemoveFiles{origin, files});
}

// A version's worker ended, or its events finished or failed: a redundant version that no page uses goes, and
// the registration may activate its waiting version now that the events are gone.
void ServiceWorkerState::afterEnd(VersionId id, Time now, Actions& out) {
  const auto it = versions_.find(id);
  if (it == versions_.end()) return;
  const RegistrationId rid = it->second.registration;
  maybeDrop(id, out);
  maybeActivate(rid, now, out);
}

void ServiceWorkerState::settle(RegistrationId id, Actions& out) {
  const auto it = registrations_.find(id);
  if (it == registrations_.end() || it->second.installing) return;
  const Registration& r = it->second;
  if ((r.unregistered && !isUsed(r)) || (!r.waiting && !r.active)) drop(id, out);
}

void ServiceWorkerState::drop(RegistrationId id, Actions& out) {
  const auto it = registrations_.find(id);
  if (it == registrations_.end()) return;
  const Registration r = it->second;
  std::vector<std::string> files;
  std::vector<VersionId> owned;
  for (const auto& [vid, v] : versions_) {
    if (v.registration == id) owned.push_back(vid);
  }
  for (const VersionId vid : owned) {
    const auto v = versions_.find(vid);
    for (std::string& f : filesOf(v->second.script)) files.push_back(std::move(f));
    dropVersion(vid, out);
  }
  registrations_.erase(id);
  out.push_back(Remove{r.origin, r.key, std::move(files)});
  out.push_back(RegistrationChanged{r.id, r.origin, std::nullopt});  // gone: no view
}

}  // namespace twb::browser
