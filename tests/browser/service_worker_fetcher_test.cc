// The pure parts of the script fetch of the service workers: the request, the head of the response, the
// comparison with the newest version, the limits, and the URLs that may have workers. No processes.

#include <cstdint>
#include <map>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "base/event_loop.h"
#include "base/unique_fd.h"
#include "browser/service_worker_fetcher.h"
#include "browser/service_workers.h"
#include "ipc/network_messages.h"
#include "test.h"

using namespace twb;
using namespace twb::browser;

namespace {

// Records the bodies that are written, as the store of one origin does.
class FakeStore : public BodyStore {
 public:
  std::map<std::string, std::string> files;
  int writes = 0;
  bool refuses = false;
  std::optional<std::string> read(const std::string& file) override {
    const auto it = files.find(file);
    if (it == files.end()) return std::nullopt;
    return it->second;
  }
  std::string write(std::string_view body) override {
    if (refuses) return "";
    ++writes;
    const std::string name = "new" + std::to_string(writes);
    files[name] = std::string(body);
    return name;
  }
};

// The newest version of a registration: a script whose body is in `file`, with imports.
Script newestWith(const std::string& file, uint64_t bytes, std::vector<Import> imports = {}) {
  Script s;
  s.url = "https://a.test/sw.js";
  s.file = file;
  s.bytes = bytes;
  s.imports = std::move(imports);
  return s;
}

// A response head that is a 200 with a JavaScript type, and a body.
FetchedScript fetchedBody(const std::string& body) {
  FetchedScript f;
  f.head.ok = true;
  f.head.mimeType = "text/javascript";
  f.body = body;
  return f;
}

ipc::ResponseStart responseWith(int32_t status, bool isRedirected = false) {
  ipc::ResponseStart r;
  r.status = status;
  r.isRedirected = isRedirected;
  r.mimeType = "text/javascript";
  return r;
}

}  // namespace

// ---- The request ----

TEST(script_request_is_a_same_origin_fetch_that_refuses_redirects) {
  const ipc::StartFetch m = startFor(7, "https://a.test/sw.js", false, false);
  EXPECT_EQ(m.fetch, 7u);
  EXPECT(m.kind == ipc::FetchKind::Fetch);
  EXPECT_EQ(m.url, std::string("https://a.test/sw.js"));
  EXPECT_EQ(m.document, 0u);
  EXPECT(m.mode == ipc::RequestMode::SameOrigin);
  EXPECT(m.credentials == ipc::Credentials::SameOrigin);
  EXPECT(m.redirect == ipc::RedirectMode::Error);
  EXPECT_EQ(m.method, std::string("GET"));
  EXPECT_EQ(m.headers.size(), 1u);
  EXPECT_EQ(m.headers[0].name, std::string("Service-Worker"));
  EXPECT_EQ(m.headers[0].value, std::string("script"));
  EXPECT(m.cacheMode == ipc::CacheMode::Normal);
  EXPECT(m.body.empty());
  EXPECT(!m.isKeptAlive);
  EXPECT(!m.wantsProgress);
}

TEST(import_request_is_a_no_cors_script_without_the_header) {
  const ipc::StartFetch m = startFor(3, "https://a.test/lib.js", true, false);
  EXPECT_EQ(m.fetch, 3u);
  EXPECT(m.kind == ipc::FetchKind::Script);
  EXPECT_EQ(m.url, std::string("https://a.test/lib.js"));
  EXPECT_EQ(m.document, 0u);
  EXPECT(m.mode == ipc::RequestMode::NoCors);  // importScripts() of another origin works without CORS
  EXPECT(m.credentials == ipc::Credentials::SameOrigin);
  EXPECT(m.redirect == ipc::RedirectMode::Follow);
  EXPECT(m.headers.empty());
  EXPECT(m.cacheMode == ipc::CacheMode::Normal);
}

TEST(no_cache_validates_with_the_server_for_both_kinds) {
  EXPECT(startFor(1, "https://a.test/sw.js", false, true).cacheMode == ipc::CacheMode::Validate);
  EXPECT(startFor(2, "https://a.test/lib.js", true, true).cacheMode == ipc::CacheMode::Validate);
  EXPECT(startFor(1, "https://a.test/sw.js", false, false).cacheMode == ipc::CacheMode::Normal);
}

// The fetcher asks for an import with the job's bypassCacheForImports; the request itself is startFor's.
TEST(the_import_requests_get_the_cache_mode_of_the_imports) {
  EXPECT(startFor(2, "https://a.test/lib.js", true, true).cacheMode == ipc::CacheMode::Validate);
  EXPECT(startFor(2, "https://a.test/lib.js", true, false).cacheMode == ipc::CacheMode::Normal);
  EXPECT(startFor(1, "https://a.test/sw.js", false, false).cacheMode == ipc::CacheMode::Normal);
}

// An import that is redirected is followed: its body is compared. Only a response that is not a 2xx fails.
TEST(a_redirected_import_is_not_a_failure) {
  EXPECT(!importFailed(responseWith(200, true)));
  EXPECT(!importFailed(responseWith(200)));
  EXPECT(importFailed(responseWith(404)));
  EXPECT(importFailed(responseWith(0)));
}

TEST(a_changed_import_behind_a_redirect_makes_the_script_changed) {
  FakeStore store;
  store.files["old.js"] = "A";
  store.files["imp"] = "X";
  const std::vector<Import> imports = {{"https://a.test/lib.js", "imp", 1}};
  const std::vector<FetchedImport> fetched = {{true, "Y"}};  // the body that came after the redirect
  const ScriptResponse response = decide(fetchedBody("A"), newestWith("old.js", 1, imports), fetched, store);
  EXPECT(response.ok);
  EXPECT(!response.sameAsNewest);
  EXPECT_EQ(response.file, std::string("new1"));
}

TEST(an_unchanged_import_behind_a_redirect_stays_unchanged) {
  FakeStore store;
  store.files["old.js"] = "A";
  store.files["imp"] = "X";
  const std::vector<Import> imports = {{"https://a.test/lib.js", "imp", 1}};
  const std::vector<FetchedImport> fetched = {{true, "X"}};
  const ScriptResponse response = decide(fetchedBody("A"), newestWith("old.js", 1, imports), fetched, store);
  EXPECT(response.sameAsNewest);
  EXPECT(response.file.empty());
  EXPECT_EQ(store.writes, 0);
}

// ---- The head of the response ----

TEST(a_2xx_head_is_ok_and_others_are_not) {
  EXPECT(headOf(responseWith(200)).ok);
  EXPECT(headOf(responseWith(204)).ok);
  EXPECT(headOf(responseWith(299)).ok);
  EXPECT(!headOf(responseWith(199)).ok);
  EXPECT(!headOf(responseWith(300)).ok);
  EXPECT(!headOf(responseWith(404)).ok);
  EXPECT(!headOf(responseWith(500)).ok);
}

TEST(a_redirect_fails_the_head_and_says_so) {
  const ScriptResponse head = headOf(responseWith(200, true));
  EXPECT(!head.ok);
  EXPECT(head.redirected);
  EXPECT(!headOf(responseWith(200)).redirected);
}

TEST(a_failed_fetch_writes_nothing) {
  FakeStore store;
  FetchedScript failed;  // no head: the fetch failed
  const ScriptResponse response = decide(failed, std::nullopt, {}, store);
  EXPECT(!response.ok);
  EXPECT_EQ(store.writes, 0);
  const ScriptResponse redirected = decide(FetchedScript{headOf(responseWith(200, true)), "x"}, std::nullopt, {}, store);
  EXPECT(!redirected.ok);
  EXPECT(redirected.redirected);
  EXPECT_EQ(store.writes, 0);
}

TEST(csp_headers_are_joined_with_newlines_and_report_only_is_left_out) {
  ipc::ResponseStart r = responseWith(200);
  r.headers = {{"Content-Security-Policy", "script-src 'self'"},
               {"Content-Security-Policy-Report-Only", "img-src 'none'"},
               {"content-security-policy", "img-src *"}};
  EXPECT_EQ(headOf(r).csp, std::string("script-src 'self'\nimg-src *"));
  EXPECT_EQ(joinPolicies({}), std::string());
  EXPECT_EQ(joinPolicies({"a"}), std::string("a"));
}

TEST(service_worker_allowed_is_kept_raw_and_referrer_policy_too) {
  ipc::ResponseStart r = responseWith(200);
  r.headers = {{"service-worker-allowed", "/Sw/./x/"}, {"Referrer-Policy", "no-referrer"}};
  const ScriptResponse head = headOf(r);
  EXPECT(head.serviceWorkerAllowed.has_value());
  EXPECT_EQ(*head.serviceWorkerAllowed, std::string("/Sw/./x/"));
  EXPECT_EQ(head.referrerPolicy, std::string("no-referrer"));
  const ScriptResponse none = headOf(responseWith(200));
  EXPECT(!none.serviceWorkerAllowed.has_value());
  EXPECT_EQ(none.referrerPolicy, std::string());
}

TEST(a_policy_header_longer_than_the_limit_fails_the_head) {
  ipc::ResponseStart r = responseWith(200);
  r.headers = {{"Content-Security-Policy", std::string(kMaxPolicyBytes + 1, 'a')}};
  EXPECT(!headOf(r).ok);
  r.headers = {{"Content-Security-Policy", std::string(kMaxPolicyBytes, 'a')}};
  EXPECT(headOf(r).ok);
}

// ---- The size and the time ----

TEST(the_limit_is_16_mib_for_the_script_and_its_imports) {
  EXPECT_EQ(kMaxScriptBytes, size_t{16} << 20);
  EXPECT(!exceedsLimit(0));
  EXPECT(!exceedsLimit(kMaxScriptBytes));      // exactly 16 MiB is fine
  EXPECT(exceedsLimit(kMaxScriptBytes + 1));   // one byte over is not
}

TEST(a_job_fails_at_60_seconds_and_not_before) {
  EXPECT_EQ(kFetchTimeoutMs, int64_t{60'000});
  EXPECT(!timedOut(1'000, 1'000));
  EXPECT(!timedOut(1'000, 1'000 + 59'000));  // 59 s: still running
  EXPECT(!timedOut(1'000, 1'000 + 59'999));
  EXPECT(timedOut(1'000, 1'000 + 60'000));   // 60 s: failed
  EXPECT(timedOut(1'000, 1'000 + 90'000));
}

// ---- The decision ----

TEST(same_body_without_imports_is_not_written) {
  FakeStore store;
  store.files["old.js"] = "A";
  const ScriptResponse response = decide(fetchedBody("A"), newestWith("old.js", 1), {}, store);
  EXPECT(response.ok);
  EXPECT(response.sameAsNewest);
  EXPECT(response.file.empty());
  EXPECT_EQ(response.bytes, uint64_t{0});
  EXPECT_EQ(store.writes, 0);
}

TEST(a_new_body_is_written_and_its_file_and_size_are_set) {
  FakeStore store;
  store.files["old.js"] = "A";
  const ScriptResponse response = decide(fetchedBody("BB"), newestWith("old.js", 1), {}, store);
  EXPECT(response.ok);
  EXPECT(!response.sameAsNewest);
  EXPECT_EQ(response.file, std::string("new1"));
  EXPECT_EQ(response.bytes, uint64_t{2});
  EXPECT_EQ(store.writes, 1);
  EXPECT_EQ(store.files["new1"], std::string("BB"));
}

TEST(same_body_with_an_import_that_differs_is_changed) {
  FakeStore store;
  store.files["old.js"] = "A";
  store.files["imp"] = "X";
  const std::vector<Import> imports = {{"https://a.test/lib.js", "imp", 1}};
  const std::vector<FetchedImport> fetched = {{true, "Y"}};
  const ScriptResponse response = decide(fetchedBody("A"), newestWith("old.js", 1, imports), fetched, store);
  EXPECT(response.ok);
  EXPECT(!response.sameAsNewest);
  EXPECT_EQ(response.file, std::string("new1"));
  EXPECT_EQ(response.bytes, uint64_t{1});
  EXPECT_EQ(store.writes, 1);
}

TEST(same_body_with_the_same_imports_is_unchanged) {
  FakeStore store;
  store.files["old.js"] = "A";
  store.files["imp"] = "X";
  const std::vector<Import> imports = {{"https://a.test/lib.js", "imp", 1}};
  const std::vector<FetchedImport> fetched = {{true, "X"}};
  const ScriptResponse response = decide(fetchedBody("A"), newestWith("old.js", 1, imports), fetched, store);
  EXPECT(response.sameAsNewest);
  EXPECT(response.file.empty());
  EXPECT_EQ(store.writes, 0);
}

TEST(an_import_that_fails_counts_as_unchanged) {
  FakeStore store;
  store.files["old.js"] = "A";
  store.files["imp"] = "X";
  const std::vector<Import> imports = {{"https://a.test/lib.js", "imp", 1}};
  const std::vector<FetchedImport> fetched = {{false, ""}};
  const ScriptResponse response = decide(fetchedBody("A"), newestWith("old.js", 1, imports), fetched, store);
  EXPECT(response.ok);
  EXPECT(response.sameAsNewest);
  EXPECT(response.file.empty());
  EXPECT_EQ(store.writes, 0);
}

TEST(an_import_that_cannot_be_read_back_makes_the_script_changed) {
  FakeStore store;
  store.files["old.js"] = "A";  // "imp" is not there
  const std::vector<Import> imports = {{"https://a.test/lib.js", "imp", 1}};
  const std::vector<FetchedImport> fetched = {{true, "X"}};
  const ScriptResponse response = decide(fetchedBody("A"), newestWith("old.js", 1, imports), fetched, store);
  EXPECT(!response.sameAsNewest);
  EXPECT_EQ(store.writes, 1);
}

TEST(without_a_newest_version_the_body_is_always_written) {
  FakeStore store;
  const ScriptResponse response = decide(fetchedBody("A"), std::nullopt, {}, store);
  EXPECT(response.ok);
  EXPECT(!response.sameAsNewest);
  EXPECT_EQ(response.file, std::string("new1"));
  EXPECT_EQ(store.writes, 1);
}

TEST(a_body_that_cannot_be_written_is_a_store_failure_not_a_failed_fetch) {
  FakeStore store;
  store.refuses = true;
  const ScriptResponse response = decide(fetchedBody("A"), std::nullopt, {}, store);
  // The script was fetched fine; only the store refused it, so the state reports a quota error instead.
  EXPECT(response.ok);
  EXPECT(response.storeFailed);
  EXPECT(response.file.empty());
}

TEST(the_head_is_passed_on_with_the_decision) {
  FakeStore store;
  FetchedScript fetched = fetchedBody("A");
  fetched.head.csp = "img-src *";
  fetched.head.referrerPolicy = "origin";
  const ScriptResponse response = decide(fetched, std::nullopt, {}, store);
  EXPECT_EQ(response.mimeType, std::string("text/javascript"));
  EXPECT_EQ(response.csp, std::string("img-src *"));
  EXPECT_EQ(response.referrerPolicy, std::string("origin"));
}

// ---- The comparison alone ----

TEST(sameAsNewest_needs_a_newest_version_and_an_ok_head) {
  FakeStore store;
  store.files["old.js"] = "A";
  EXPECT(sameAsNewest(fetchedBody("A"), newestWith("old.js", 1), store));
  EXPECT(!sameAsNewest(fetchedBody("A"), std::nullopt, store));
  EXPECT(!sameAsNewest(fetchedBody("B"), newestWith("old.js", 1), store));
  EXPECT(!sameAsNewest(FetchedScript{}, newestWith("old.js", 1), store));
  EXPECT(!sameAsNewest(fetchedBody("A"), newestWith("gone.js", 1), store));
}

// ---- Which URLs may have workers ----

TEST(a_secure_page_on_its_own_site_may_have_workers) {
  EXPECT(serviceWorkersAllowed("https://a.test/sw.js", "https://a.test/"));
  EXPECT(serviceWorkersAllowed("https://a.test/", "https://a.test/index.html"));
  EXPECT(serviceWorkersAllowed("http://localhost:8080/", "http://localhost:8080/index.html"));
}

TEST(plain_http_is_refused_unless_it_is_localhost) {
  EXPECT(!serviceWorkersAllowed("http://example.test/", "http://example.test/"));
  EXPECT(!serviceWorkersAllowed("https://a.test/", "http://a.test/"));
}

TEST(a_secure_url_under_an_insecure_top_page_is_refused) {
  EXPECT(!serviceWorkersAllowed("https://a.test/", "http://localhost/"));
  EXPECT(!serviceWorkersAllowed("https://a.test/", "http://a.test/"));
}

TEST(another_site_is_refused) {
  EXPECT(!serviceWorkersAllowed("https://b.test/", "https://a.test/"));
  EXPECT(!serviceWorkersAllowed("https://a.test/", "https://b.test/"));
}

TEST(a_port_does_not_make_another_site) {
  // A site is a scheme and a registrable domain: the port is not part of it.
  EXPECT(serviceWorkersAllowed("https://a.test:8443/", "https://a.test/"));
}

TEST(a_document_that_is_not_a_url_may_not_have_workers) {
  EXPECT(!serviceWorkersAllowed("", "https://a.test/"));
  EXPECT(!serviceWorkersAllowed("https://a.test/", ""));
  EXPECT(!serviceWorkersAllowed("data:text/plain,x", "https://a.test/"));
}

// ---- The slots: at most six script jobs run at once, the others wait in order ----

namespace {

constexpr int64_t kSteady0 = 1'000;
constexpr int64_t kWall0 = 1'700'000'000'000;

// The time d milliseconds after the start.
Time at(int64_t d) { return Time{kSteady0 + d, kWall0 + kSteady0 + d}; }

// A Host that is never asked for anything: the jobs of these tests do not reach the state's scripts.
class NoHost : public ServiceWorkers::Host {
 public:
  void fetchScript(JobId, const std::string&, const std::string&, ScriptType, RegistrationId, bool, bool) override {}
  void startWorker(VersionId, ipc::StartServiceWorker, std::vector<ipc::StoredImport>) override {}
  void endWorker(VersionId) override {}
  void toDocument(uint32_t, uint32_t, ipc::BrowserToRenderer) override {}
  void toProcess(uint32_t, ipc::BrowserToRenderer) override {}
  void toWorker(VersionId, ipc::BrowserToRenderer) override {}
  uint32_t processOf(VersionId) override { return 0; }
  bool mayHaveWorkers(uint32_t, uint32_t, const std::string&) override { return true; }
  void clientState(uint32_t, uint32_t, bool& isVisible, bool& isFocused) override { isVisible = isFocused = false; }
  bool holdPorts(uint32_t, const std::vector<uint32_t>&) override { return true; }
  std::vector<ipc::PortId> passPorts(uint32_t, const std::vector<uint32_t>& ports, uint32_t) override { return ports; }
  void dropPorts(uint32_t, const std::vector<uint32_t>&) override {}
};

// A fetcher with its loop, its browser and its workers. The origin of each job that starts is recorded, in the
// order the jobs started: each job is given its own origin, so the order is visible.
struct FetcherRig {
  EventLoop loop;
  NoHost host;
  ServiceWorkers workers{host, ""};
  std::vector<std::string> started;
  ipc::ClientId lastClient = 0;
  ServiceWorkerFetcher fetcher{loop,
                               [this]() { return ++lastClient; },
                               [this](ipc::ClientId, UniqueFd, const std::string& origin) { started.push_back(origin); },
                               workers};
  // Each job's origin is distinct, and it is the job's number in the order it was given.
  static std::string originOf(JobId job) { return "https://w" + std::to_string(job) + ".test"; }
  void give(JobId job, int64_t at_) {
    fetcher.start(job, originOf(job), originOf(job) + "/sw.js", ScriptType::Classic, 0, false, false, at(at_));
  }
  ~FetcherRig() { loop.runPending(); }  // the jobs that were answered from the loop go before the loop does
};

}  // namespace

TEST(seven_jobs_run_six_and_the_seventh_waits) {
  FetcherRig r;
  for (JobId job = 1; job <= 7; ++job) r.give(job, 0);
  EXPECT_EQ(r.fetcher.running(), size_t{6});
  EXPECT_EQ(r.fetcher.waiting(), size_t{1});
  EXPECT_EQ(r.started.size(), size_t{6});
}

TEST(a_waiting_job_starts_when_one_ends_and_its_60_seconds_count_from_then) {
  FetcherRig r;
  for (JobId job = 1; job <= 6; ++job) r.give(job, 0);
  r.give(7, 30'000);  // given at 30 s, but it starts when a slot is free
  EXPECT_EQ(r.fetcher.waiting(), size_t{1});
  r.fetcher.timePasses(at(59'999));  // nothing has run 60 s yet
  EXPECT_EQ(r.fetcher.running(), size_t{6});
  EXPECT_EQ(r.fetcher.waiting(), size_t{1});
  r.fetcher.timePasses(at(60'000));  // the six that started at 0 fail; the seventh starts at 60 s
  EXPECT_EQ(r.fetcher.waiting(), size_t{0});
  EXPECT_EQ(r.fetcher.running(), size_t{1});
  EXPECT_EQ(r.started.back(), FetcherRig::originOf(7));
  r.fetcher.timePasses(at(90'000));  // 30 s after it was given, but only 30 s after it started: still open
  EXPECT_EQ(r.fetcher.running(), size_t{1});
  r.fetcher.timePasses(at(119'000));  // 59 s after it started: still open
  EXPECT_EQ(r.fetcher.running(), size_t{1});
  r.fetcher.timePasses(at(120'000));  // 60 s after it started: it fails
  EXPECT_EQ(r.fetcher.running(), size_t{0});
  EXPECT(!r.fetcher.nextTimer().has_value());
}

TEST(waiting_jobs_start_in_the_order_they_were_given) {
  FetcherRig r;
  for (JobId job = 1; job <= 6; ++job) r.give(job, int64_t(job - 1));  // 1 at 0 ms, 2 at 1 ms, ...
  r.give(7, 10);
  r.give(8, 10);
  EXPECT_EQ(r.fetcher.waiting(), size_t{2});
  r.fetcher.timePasses(at(60'000));  // only job 1 has run 60 s: job 7 takes its slot
  EXPECT_EQ(r.started.size(), size_t{7});
  EXPECT_EQ(r.started.back(), FetcherRig::originOf(7));
  EXPECT_EQ(r.fetcher.waiting(), size_t{1});
  r.fetcher.timePasses(at(60'001));  // job 2 ends: job 8 takes it
  EXPECT_EQ(r.started.size(), size_t{8});
  EXPECT_EQ(r.started.back(), FetcherRig::originOf(8));
  EXPECT_EQ(r.fetcher.waiting(), size_t{0});
  EXPECT_EQ(r.fetcher.running(), size_t{6});
}

TEST(a_job_that_cannot_be_asked_fails_from_the_loop_and_frees_its_slot) {
  FetcherRig r;
  r.fetcher.start(1, "https://a.test", "not a url", ScriptType::Classic, 0, false, false, at(0));
  EXPECT_EQ(r.fetcher.running(), size_t{1});  // answered from the loop, not in the call
  EXPECT_EQ(r.started.size(), size_t{0});
  r.loop.runPending();
  EXPECT_EQ(r.fetcher.running(), size_t{0});
}

// A job that cannot be asked fails from the loop. If the fetcher is gone before the loop runs that failure, the loop
// must not call into it: the posted callback holds only a weak token of the fetcher, as Page::poster does.
TEST(a_failure_posted_by_a_fetcher_that_is_gone_does_nothing) {
  EventLoop loop;
  NoHost host;
  ServiceWorkers workers{host, ""};
  auto fetcher = std::make_unique<ServiceWorkerFetcher>(
      loop, []() { return ipc::ClientId{1}; }, [](ipc::ClientId, UniqueFd, const std::string&) {}, workers);
  fetcher->start(1, "https://a.test", "not a url", ScriptType::Classic, 0, false, false, at(0));
  EXPECT_EQ(fetcher->running(), size_t{1});
  fetcher.reset();
  loop.runPending();  // the posted failure runs now, after the fetcher is gone: no crash, no use of it
}

// A script that is stored under another URL or type is not the newest version, though its bytes are the same: its
// body must be written, or the state would have no body for the new version.
TEST(a_script_is_reusable_only_with_the_url_and_type_of_the_newest_version) {
  Script newest;
  newest.url = "https://a.test/sw.js";
  newest.type = ScriptType::Classic;
  newest.file = "old";
  EXPECT(reusable(newest, newest.url, ScriptType::Classic).has_value());
  EXPECT(!reusable(newest, "https://a.test/sw.js?new", ScriptType::Classic).has_value());
  EXPECT(!reusable(newest, newest.url, ScriptType::Module).has_value());
  EXPECT(!reusable(std::nullopt, newest.url, ScriptType::Classic).has_value());
}

TEST(a_same_body_under_another_url_is_written_again) {
  FakeStore store;
  store.files["old"] = "A";
  Script newest;
  newest.url = "https://a.test/sw.js";
  newest.file = "old";
  // The reuse for a new URL is none, so the body is written, not taken as the same as the newest version.
  const ScriptResponse response =
      decide(fetchedBody("A"), reusable(newest, "https://a.test/sw.js?new", ScriptType::Classic), {}, store);
  EXPECT(response.ok);
  EXPECT(!response.sameAsNewest);
  EXPECT(!response.file.empty());
  EXPECT_EQ(store.writes, 1);
}
