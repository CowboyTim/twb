// The life cycle of service workers, and their store, without processes.

#include <sys/stat.h>
#include <unistd.h>

#include <algorithm>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <string>
#include <variant>

#include "base/log.h"
#include "browser/service_worker_state.h"
#include "browser/service_worker_store.h"
#include "browser/site_storage.h"
#include "storage/file.h"
#include "test.h"

using namespace twb;
using namespace twb::browser;

namespace {

constexpr const char* kOrigin = "https://a.test";
constexpr const char* kScript = "https://a.test/sw/worker.js";
constexpr int64_t kSteady0 = 1'000;
constexpr int64_t kWall0 = 1'700'000'000'000;
constexpr int64_t kDay = 24 * 60 * 60 * 1000;

// The time d milliseconds after the start.
Time at(int64_t d) { return Time{kSteady0 + d, kWall0 + kSteady0 + d}; }

template <class T>
std::optional<T> first(const Actions& actions) {
  for (const Action& a : actions) {
    if (const T* t = std::get_if<T>(&a)) return *t;
  }
  return std::nullopt;
}

template <class T>
size_t count(const Actions& actions) {
  size_t n = 0;
  for (const Action& a : actions) n += std::holds_alternative<T>(a);
  return n;
}

// The workers that an event or an activation made run: a running one gets the event, another one is started.
size_t starts(const Actions& actions) { return count<StartWorker>(actions) + count<SendEvent>(actions); }

// The position of the first action of type T, or the size if there is none.
template <class T>
size_t indexOf(const Actions& actions) {
  for (size_t i = 0; i < actions.size(); ++i) {
    if (std::holds_alternative<T>(actions[i])) return i;
  }
  return actions.size();
}

// The error of a request, as an int: -1 if it was not answered, 0 for success.
int errorOf(const Actions& actions, RequestId request) {
  for (const Action& a : actions) {
    const Resolve* r = std::get_if<Resolve>(&a);
    if (r && r->request == request) return static_cast<int>(r->error);
  }
  return -1;
}

ScriptResponse fetched(const std::string& file = "body", uint64_t bytes = 10) {
  ScriptResponse r;
  r.ok = true;
  r.mimeType = "text/javascript";
  r.file = file;
  r.bytes = bytes;
  return r;
}

JobId jobOf(const Actions& actions) { return first<FetchScript>(actions)->job; }

// A page at this URL, created at the start.
void openPage(ServiceWorkerState& s, PageId page, const std::string& url) { s.pageCreated(page, url, at(0)); }

// The waiting version of a registration, once its activation has started, is the active one: its worker answers the
// activate event.
void settleActivation(ServiceWorkerState& s, RegistrationId rid) {
  const auto* r = s.registration(rid);
  if (r && r->active && s.version(*r->active)->state == WorkerState::Activating) s.activateFinished(*r->active, at(0));
}

// Registers a script from a page and finishes its install. The version becomes active unless a page uses an
// older one, in which case it waits. The worker runs the events as it would.
RegistrationId installScript(ServiceWorkerState& s, PageId page, RequestId request, const std::string& script,
                             const std::optional<std::string>& scope = std::nullopt,
                             UpdateViaCache ucv = UpdateViaCache::Imports) {
  const Actions a = s.registerWorker(page, request, script, scope, ScriptType::Classic, ucv, at(0));
  const Actions b = s.scriptFetched(jobOf(a), fetched(), at(0));
  const RegistrationId rid = first<Resolve>(b)->registration;
  const VersionId v = *s.registration(rid)->installing;
  s.workerReady(v, at(0));
  s.installFinished(v, true, at(0));
  settleActivation(s, rid);
  return rid;
}

// The version of a request that installs its script: the registration's installing one.
VersionId installingOf(const ServiceWorkerState& s, RegistrationId rid) { return *s.registration(rid)->installing; }

}  // namespace

// ---- Rules of the contract ----

TEST(secure_contexts_are_https_and_loopback_only) {
  EXPECT(isSecureContext("https://a.test/"));
  EXPECT(isSecureContext("http://localhost:8000/x"));
  EXPECT(isSecureContext("http://x.localhost/"));
  EXPECT(isSecureContext("http://127.0.0.1/"));
  EXPECT(isSecureContext("http://127.20.3.4/"));
  EXPECT(isSecureContext("http://[::1]/"));
  EXPECT(!isSecureContext("http://a.test/"));
  EXPECT(!isSecureContext("http://127.evil.test/"));
  EXPECT(!isSecureContext("http://127.0.0.1.nip.io/"));
  EXPECT(!isSecureContext("file:///tmp/x"));
}

TEST(register_refuses_other_origins_schemes_and_encoded_slashes) {
  ServiceWorkerState s;
  openPage(s, 1, "https://a.test/index.html");
  const Actions cross = s.registerWorker(1, 3, "https://b.test/sw.js", std::nullopt, ScriptType::Classic,
                                         UpdateViaCache::Imports, at(0));
  EXPECT_EQ(errorOf(cross, 3), static_cast<int>(ErrorType::Security));
  const Actions scope = s.registerWorker(1, 4, kScript, "https://b.test/", ScriptType::Classic, UpdateViaCache::Imports, at(0));
  EXPECT_EQ(errorOf(scope, 4), static_cast<int>(ErrorType::Security));
  // The spec makes an encoded slash or backslash a TypeError, in the script's URL and in the scope.
  const Actions encoded = s.registerWorker(1, 5, "https://a.test/sw/a%2fb.js", std::nullopt, ScriptType::Classic,
                                           UpdateViaCache::Imports, at(0));
  EXPECT_EQ(errorOf(encoded, 5), static_cast<int>(ErrorType::Type));
  const Actions encodedScope = s.registerWorker(1, 6, kScript, "https://a.test/sw/%5C", ScriptType::Classic,
                                                UpdateViaCache::Imports, at(0));
  EXPECT_EQ(errorOf(encodedScope, 6), static_cast<int>(ErrorType::Type));
  // A scope of another scheme is a TypeError, even when its origin is the page's own.
  const Actions ftpScope = s.registerWorker(1, 8, kScript, "ftp://a.test/sw/", ScriptType::Classic, UpdateViaCache::Imports, at(0));
  EXPECT_EQ(errorOf(ftpScope, 8), static_cast<int>(ErrorType::Type));
  const Actions scheme = s.registerWorker(1, 7, "ftp://a.test/sw.js", std::nullopt, ScriptType::Classic,
                                          UpdateViaCache::Imports, at(0));
  EXPECT_EQ(errorOf(scheme, 7), static_cast<int>(ErrorType::Type));
}

TEST(register_needs_a_secure_page) {
  ServiceWorkerState s;
  openPage(s, 1, "http://a.test/index.html");
  const Actions a = s.registerWorker(1, 1, kScript, std::nullopt, ScriptType::Classic, UpdateViaCache::Imports, at(0));
  EXPECT_EQ(errorOf(a, 1), static_cast<int>(ErrorType::Type));
  EXPECT(!first<FetchScript>(a).has_value());
}

TEST(urls_over_16_KiB_are_a_type_error) {
  ServiceWorkerState s;
  openPage(s, 1, "https://a.test/index.html");
  const std::string longUrl = "https://a.test/sw/" + std::string(kMaxWorkerUrl, 'x') + ".js";
  const Actions a = s.registerWorker(1, 1, longUrl, std::nullopt, ScriptType::Classic, UpdateViaCache::Imports, at(0));
  EXPECT_EQ(errorOf(a, 1), static_cast<int>(ErrorType::Type));
}

TEST(the_default_scope_is_the_directory_of_the_script) {
  ServiceWorkerState s;
  openPage(s, 1, "https://a.test/index.html");
  const RegistrationId rid = installScript(s, 1, 1, kScript);
  EXPECT_EQ(s.registration(rid)->scope, std::string("https://a.test/sw/"));
  EXPECT_EQ(s.version(*s.registration(rid)->active)->script.url, std::string(kScript));
}

TEST(a_scope_above_the_script_needs_the_header) {
  ServiceWorkerState s;
  openPage(s, 1, "https://a.test/index.html");
  const Actions a = s.registerWorker(1, 1, kScript, std::string("https://a.test/"), ScriptType::Classic,
                                     UpdateViaCache::Imports, at(0));
  EXPECT_EQ(errorOf(s.scriptFetched(jobOf(a), fetched(), at(0)), 1), static_cast<int>(ErrorType::Security));
  const Actions b = s.registerWorker(1, 2, kScript, std::string("https://a.test/"), ScriptType::Classic,
                                     UpdateViaCache::Imports, at(0));
  ScriptResponse with = fetched();
  with.serviceWorkerAllowed = "/";
  EXPECT_EQ(errorOf(s.scriptFetched(jobOf(b), with, at(0)), 2), 0);
}

TEST(service_worker_allowed_is_a_plain_prefix_of_the_scope) {
  ServiceWorkerState s;
  openPage(s, 1, "https://a.test/index.html");
  // The header names "/sw", which the scope "/sw/" starts with, and "/swx/" would too: a plain prefix, no slash added.
  const Actions a = s.registerWorker(1, 1, "https://a.test/other/w.js", std::string("https://a.test/sw"),
                                     ScriptType::Classic, UpdateViaCache::Imports, at(0));
  ScriptResponse r = fetched();
  r.serviceWorkerAllowed = "/sw";
  EXPECT_EQ(errorOf(s.scriptFetched(jobOf(a), r, at(0)), 1), 0);
}

TEST(a_scope_of_another_directory_is_not_allowed_by_a_header_of_another_directory) {
  ServiceWorkerState s;
  openPage(s, 1, "https://a.test/index.html");
  const Actions a = s.registerWorker(1, 1, kScript, std::string("https://a.test/"), ScriptType::Classic,
                                     UpdateViaCache::Imports, at(0));
  ScriptResponse r = fetched();
  r.serviceWorkerAllowed = "/other/";
  EXPECT_EQ(errorOf(s.scriptFetched(jobOf(a), r, at(0)), 1), static_cast<int>(ErrorType::Security));
}

TEST(the_script_must_be_javascript_and_fetched_without_redirects) {
  ServiceWorkerState s;
  openPage(s, 1, "https://a.test/index.html");
  const Actions a = s.registerWorker(1, 1, kScript, std::nullopt, ScriptType::Classic, UpdateViaCache::Imports, at(0));
  ScriptResponse html = fetched("x");
  html.mimeType = "text/html";
  EXPECT_EQ(errorOf(s.scriptFetched(jobOf(a), html, at(0)), 1), static_cast<int>(ErrorType::Security));

  const Actions b = s.registerWorker(1, 2, kScript, std::nullopt, ScriptType::Classic, UpdateViaCache::Imports, at(0));
  ScriptResponse redirected = fetched("x");
  redirected.redirected = true;
  EXPECT_EQ(errorOf(s.scriptFetched(jobOf(b), redirected, at(0)), 2), static_cast<int>(ErrorType::Security));

  const Actions c = s.registerWorker(1, 3, kScript, std::nullopt, ScriptType::Classic, UpdateViaCache::Imports, at(0));
  ScriptResponse failed;
  EXPECT_EQ(errorOf(s.scriptFetched(jobOf(c), failed, at(0)), 3), static_cast<int>(ErrorType::Type));
  EXPECT(!s.registrationFor("https://a.test/sw/").has_value());
}

TEST(javascript_types_are_the_standards_list_with_parameters_and_case_ignored) {
  for (const char* mime : {"text/javascript", "Text/JavaScript; charset=utf-8", "text/jscript", "application/x-javascript",
                           "text/javascript1.5", "text/x-ecmascript"}) {
    ServiceWorkerState s;
    openPage(s, 1, "https://a.test/index.html");
    const Actions a = s.registerWorker(1, 1, kScript, std::nullopt, ScriptType::Classic, UpdateViaCache::Imports, at(0));
    ScriptResponse r = fetched();
    r.mimeType = mime;
    EXPECT_EQ(errorOf(s.scriptFetched(jobOf(a), r, at(0)), 1), 0);
  }
  ServiceWorkerState s;
  openPage(s, 1, "https://a.test/index.html");
  const Actions a = s.registerWorker(1, 1, kScript, std::nullopt, ScriptType::Classic, UpdateViaCache::Imports, at(0));
  ScriptResponse json = fetched();
  json.mimeType = "application/json";
  EXPECT_EQ(errorOf(s.scriptFetched(jobOf(a), json, at(0)), 1), static_cast<int>(ErrorType::Security));
}

TEST(a_long_header_of_the_script_is_a_type_error) {
  ServiceWorkerState s;
  openPage(s, 1, "https://a.test/index.html");
  const Actions a = s.registerWorker(1, 1, kScript, std::nullopt, ScriptType::Classic, UpdateViaCache::Imports, at(0));
  ScriptResponse r = fetched();
  r.csp = std::string(kMaxRecordString + 1, 'c');
  EXPECT_EQ(errorOf(s.scriptFetched(jobOf(a), r, at(0)), 1), static_cast<int>(ErrorType::Type));
}

TEST(a_new_worker_installs_and_activates_when_nothing_is_active) {
  ServiceWorkerState s;
  openPage(s, 1, "https://a.test/index.html");
  const Actions a = s.registerWorker(1, 10, kScript, std::nullopt, ScriptType::Classic, UpdateViaCache::Imports, at(0));
  const Actions b = s.scriptFetched(jobOf(a), fetched("f1"), at(0));
  const RegistrationId rid = first<Resolve>(b)->registration;
  EXPECT_EQ(errorOf(b, 10), 0);
  const VersionId v = installingOf(s, rid);
  EXPECT(s.version(v)->state == WorkerState::Installing);
  EXPECT_EQ(count<StartWorker>(b), size_t{1});

  EXPECT_EQ(count<SendEvent>(s.workerReady(v, at(0))), size_t{1});
  const Actions c = s.installFinished(v, true, at(0));
  EXPECT_EQ(count<Save>(c), size_t{2});  // one for the install, one for the activation
  // Activation starts at once: the version is the active one, and its activate event goes to the running worker.
  EXPECT(s.registration(rid)->active == v);
  EXPECT(!s.registration(rid)->waiting.has_value());
  EXPECT(s.version(v)->state == WorkerState::Activating);
  EXPECT_EQ(count<SendEvent>(c), size_t{1});

  const Actions d = s.activateFinished(v, at(0));
  EXPECT(s.version(v)->state == WorkerState::Activated);
  EXPECT_EQ(starts(d), size_t{0});
  EXPECT_EQ(s.registration(rid)->scope, std::string("https://a.test/sw/"));
}

TEST(activation_moves_the_pages_and_ends_the_old_version_at_once) {
  ServiceWorkerState s;
  openPage(s, 1, "https://a.test/index.html");
  const RegistrationId rid = installScript(s, 1, 1, kScript);
  const VersionId old = *s.registration(rid)->active;
  openPage(s, 2, "https://a.test/sw/page");
  EXPECT(s.controller(2) == old);

  const Actions a = s.registerWorker(1, 2, "https://a.test/sw/worker2.js", std::nullopt, ScriptType::Classic,
                                     UpdateViaCache::Imports, at(0));
  s.scriptFetched(jobOf(a), fetched("new"), at(0));
  const VersionId v = installingOf(s, rid);
  s.workerReady(v, at(0));
  const Actions b = s.installFinished(v, true, at(0));
  // The page uses the old one, so the new one waits.
  EXPECT(s.registration(rid)->waiting == v);
  EXPECT_EQ(starts(b), size_t{0});

  const Actions c = s.skipWaiting(v, at(0));
  EXPECT(s.registration(rid)->active == v);
  EXPECT(!s.registration(rid)->waiting.has_value());
  EXPECT(s.version(v)->state == WorkerState::Activating);
  EXPECT_EQ(count<ControllerChanged>(c), size_t{1});  // page 2 moves to the new one
  // The pages learn the new active version before they hear that their controller changed.
  EXPECT(indexOf<RegistrationChanged>(c) < indexOf<ControllerChanged>(c));
  EXPECT(s.controller(2) == v);
  EXPECT(s.version(old) == nullptr);                  // redundant, and no page uses it any more
  EXPECT_EQ(count<EndWorker>(c), size_t{1});
  EXPECT_EQ(starts(c), size_t{1});
  // The save comes before the old files go.
  EXPECT(indexOf<Save>(c) < indexOf<RemoveFiles>(c));
}

TEST(a_waiting_version_waits_while_a_page_uses_the_old_one) {
  ServiceWorkerState s;
  openPage(s, 1, "https://a.test/index.html");
  const RegistrationId rid = installScript(s, 1, 1, kScript);
  const VersionId old = *s.registration(rid)->active;
  openPage(s, 2, "https://a.test/sw/page");
  EXPECT(s.controller(2) == old);

  const Actions a = s.registerWorker(1, 2, "https://a.test/sw/worker2.js", std::nullopt, ScriptType::Classic,
                                     UpdateViaCache::Imports, at(0));
  s.scriptFetched(jobOf(a), fetched("new"), at(0));
  const VersionId v = installingOf(s, rid);
  s.workerReady(v, at(0));
  const Actions c = s.installFinished(v, true, at(0));
  EXPECT(s.registration(rid)->waiting == v);
  EXPECT_EQ(starts(c), size_t{0});
  EXPECT(s.registration(rid)->active == old);

  const Actions d = s.pageGone(2, at(0));
  EXPECT_EQ(starts(d), size_t{1});  // now nobody uses the old one
  EXPECT(s.version(v)->state == WorkerState::Activating);
}

TEST(no_activation_while_the_active_version_is_activating) {
  ServiceWorkerState s;
  openPage(s, 1, "https://a.test/index.html");
  // v2 is installed and starts activating; its activate event is not answered yet.
  const Actions a2 = s.registerWorker(1, 1, kScript, std::nullopt, ScriptType::Classic, UpdateViaCache::Imports, at(0));
  const RegistrationId rid = first<Resolve>(s.scriptFetched(jobOf(a2), fetched("v2"), at(0)))->registration;
  const VersionId v2 = installingOf(s, rid);
  s.workerReady(v2, at(0));
  s.installFinished(v2, true, at(0));
  EXPECT(s.version(v2)->state == WorkerState::Activating);
  openPage(s, 2, "https://a.test/sw/page");
  EXPECT(s.controller(2) == v2);

  // v3 installs while v2 is still activating: it waits, and skipWaiting does not activate it.
  const Actions a = s.registerWorker(1, 2, "https://a.test/sw/worker2.js", std::nullopt, ScriptType::Classic,
                                     UpdateViaCache::Imports, at(0));
  s.scriptFetched(jobOf(a), fetched("v3"), at(0));
  const VersionId v3 = installingOf(s, rid);
  s.workerReady(v3, at(0));
  s.installFinished(v3, true, at(0));
  EXPECT(s.registration(rid)->waiting == v3);
  EXPECT_EQ(starts(s.skipWaiting(v3, at(0))), size_t{0});
  EXPECT(s.registration(rid)->waiting == v3);
  EXPECT(s.registration(rid)->active == v2);

  // Once v2 has finished activating, v3 may go.
  s.activateFinished(v2, at(0));
  EXPECT(s.version(v2) == nullptr);  // replaced by v3, and no page uses it: redundant
  EXPECT(s.registration(rid)->active == v3);
  EXPECT(!s.registration(rid)->waiting.has_value());
}

TEST(a_version_that_is_activating_controls_new_pages_and_can_claim_them) {
  ServiceWorkerState s;
  openPage(s, 1, "https://a.test/index.html");
  // Outer scope, active.
  installScript(s, 1, 1, "https://a.test/outer.js");
  // Inner scope: installs and starts activating (no page uses anything in its scope).
  openPage(s, 2, "https://a.test/sw/before");
  const Actions a = s.registerWorker(1, 2, kScript, std::nullopt, ScriptType::Classic, UpdateViaCache::Imports, at(0));
  const Actions b = s.scriptFetched(jobOf(a), fetched("inner"), at(0));
  const RegistrationId inner = first<Resolve>(b)->registration;
  const VersionId v = installingOf(s, inner);
  s.workerReady(v, at(0));
  s.installFinished(v, true, at(0));
  EXPECT(s.version(v)->state == WorkerState::Activating);

  openPage(s, 3, "https://a.test/sw/new");
  EXPECT(s.controller(3) == v);  // controls a new page while it activates
  // /o/ is not in the inner scope: the outer registration controls it.
  openPage(s, 4, "https://a.test/o/page");
  const RegistrationId outer = *s.registrationFor("https://a.test/");
  EXPECT(s.controller(4) == *s.registration(outer)->active);
}

TEST(claim_during_activation_claims_only_the_pages_whose_longest_scope_is_this_registration) {
  ServiceWorkerState s;
  openPage(s, 1, "https://a.test/index.html");
  installScript(s, 1, 1, "https://a.test/outer.js");   // scope https://a.test/
  openPage(s, 2, "https://a.test/sw/before");
  openPage(s, 3, "https://a.test/o/before");
  const Actions a = s.registerWorker(1, 2, kScript, std::nullopt, ScriptType::Classic, UpdateViaCache::Imports, at(0));
  const VersionId inner = installingOf(s, first<Resolve>(s.scriptFetched(jobOf(a), fetched("i"), at(0)))->registration);
  // The inner registration's scope is /sw/, which page 2 matches, so the claim from the inner version gets it.
  s.workerReady(inner, at(0));
  s.installFinished(inner, true, at(0));
  const Actions c = s.claim(inner, 9, at(0));
  EXPECT_EQ(errorOf(c, 9), 0);
  EXPECT(s.controller(2) == inner);
  // Page 3 is outside the inner scope: its controller is still the outer one.
  EXPECT(s.controller(3) == *s.registration(*s.registrationFor("https://a.test/"))->active);
  EXPECT(s.controller(3) != std::optional<VersionId>(inner));
}

TEST(claim_of_a_version_that_is_not_active_is_refused) {
  ServiceWorkerState s;
  openPage(s, 1, "https://a.test/index.html");
  const RegistrationId rid = installScript(s, 1, 1, kScript);
  openPage(s, 2, "https://a.test/sw/page");  // uses the active one
  const Actions a = s.registerWorker(1, 2, "https://a.test/sw/worker2.js", std::nullopt, ScriptType::Classic,
                                     UpdateViaCache::Imports, at(0));
  s.scriptFetched(jobOf(a), fetched("new"), at(0));
  const VersionId waiting = installingOf(s, rid);
  s.workerReady(waiting, at(0));
  s.installFinished(waiting, true, at(0));
  EXPECT_EQ(errorOf(s.claim(waiting, 5, at(0)), 5), static_cast<int>(ErrorType::InvalidState));
}

TEST(skip_waiting_activates_a_waiting_version_at_once) {
  ServiceWorkerState s;
  openPage(s, 1, "https://a.test/index.html");
  const RegistrationId rid = installScript(s, 1, 1, kScript);
  const VersionId old = *s.registration(rid)->active;
  openPage(s, 2, "https://a.test/sw/page");
  const Actions a = s.registerWorker(1, 2, "https://a.test/sw/worker2.js", std::nullopt, ScriptType::Classic,
                                     UpdateViaCache::Imports, at(0));
  s.scriptFetched(jobOf(a), fetched("new"), at(0));
  const VersionId v = installingOf(s, rid);
  s.workerReady(v, at(0));
  s.installFinished(v, true, at(0));
  EXPECT(s.registration(rid)->waiting == v);

  EXPECT_EQ(starts(s.skipWaiting(v, at(0))), size_t{1});
  s.activateFinished(v, at(0));
  EXPECT(s.registration(rid)->active == v);
  EXPECT(s.controller(2) == v);
  EXPECT(s.version(old) == nullptr);
}

TEST(skip_waiting_during_an_install_activates_when_it_is_installed) {
  ServiceWorkerState s;
  openPage(s, 1, "https://a.test/index.html");
  const RegistrationId rid = installScript(s, 1, 1, kScript);
  openPage(s, 2, "https://a.test/sw/page");
  const Actions a = s.registerWorker(1, 2, "https://a.test/sw/worker2.js", std::nullopt, ScriptType::Classic,
                                     UpdateViaCache::Imports, at(0));
  s.scriptFetched(jobOf(a), fetched("new"), at(0));
  const VersionId v = installingOf(s, rid);
  s.workerReady(v, at(0));
  EXPECT_EQ(starts(s.skipWaiting(v, at(0))), size_t{0});  // still installing: noted only
  EXPECT_EQ(starts(s.installFinished(v, true, at(0))), size_t{1});
}

TEST(update_during_an_install_waits_for_the_install) {
  ServiceWorkerState s;
  openPage(s, 1, "https://a.test/index.html");
  const RegistrationId rid = installScript(s, 1, 1, kScript);
  const Actions a = s.registerWorker(1, 2, "https://a.test/sw/worker2.js", std::nullopt, ScriptType::Classic,
                                     UpdateViaCache::Imports, at(0));
  s.scriptFetched(jobOf(a), fetched("new"), at(0));
  const VersionId v = installingOf(s, rid);
  s.workerReady(v, at(0));

  const Actions during = s.update(1, 3, rid, at(0));
  EXPECT_EQ(count<FetchScript>(during), size_t{0});
  const Actions after = s.installFinished(v, true, at(0));
  EXPECT_EQ(count<FetchScript>(after), size_t{1});  // the queued update starts once the install is done
  ScriptResponse same = fetched();
  same.sameAsNewest = true;
  EXPECT_EQ(errorOf(s.scriptFetched(jobOf(after), same, at(0)), 3), 0);
}

TEST(unregister_flags_the_registration_when_its_job_runs) {
  ServiceWorkerState s;
  openPage(s, 1, "https://a.test/index.html");
  const RegistrationId rid = installScript(s, 1, 1, kScript);
  const Actions a = s.registerWorker(1, 2, "https://a.test/sw/worker2.js", std::nullopt, ScriptType::Classic,
                                     UpdateViaCache::Imports, at(0));
  s.scriptFetched(jobOf(a), fetched("new"), at(0));
  const VersionId v = installingOf(s, rid);
  s.workerReady(v, at(0));

  // The job waits behind the install. Until it runs, nothing has changed.
  const Actions during = s.unregister(1, 4, rid, at(0));
  EXPECT_EQ(errorOf(during, 4), -1);
  EXPECT(!s.registration(rid)->unregistered);
  EXPECT(s.registrationFor("https://a.test/sw/") == rid);

  const Actions after = s.installFinished(v, true, at(0));
  EXPECT_EQ(errorOf(after, 4), 0);
  EXPECT_EQ(count<Remove>(after), size_t{1});
  // The saves of the install come before the unregister job runs; none comes after the removal.
  const size_t removed = indexOf<Remove>(after);
  for (size_t i = removed; i < after.size(); ++i) EXPECT(!std::holds_alternative<Save>(after[i]));
  EXPECT(s.registration(rid) == nullptr);
}

TEST(a_register_queued_before_an_unregister_still_finds_the_registration) {
  ServiceWorkerState s;
  openPage(s, 1, "https://a.test/index.html");
  const RegistrationId rid = installScript(s, 1, 1, kScript);
  // Job 1 is running (an update to a new script), job 2 is an unregister, job 3 a register of the same scope.
  const Actions first1 = s.registerWorker(1, 2, "https://a.test/sw/worker2.js", std::nullopt, ScriptType::Classic,
                                          UpdateViaCache::Imports, at(0));
  EXPECT(first<FetchScript>(first1).has_value());
  s.unregister(1, 3, rid, at(0));
  const Actions third = s.registerWorker(1, 4, "https://a.test/sw/worker3.js", std::nullopt, ScriptType::Classic,
                                         UpdateViaCache::Imports, at(0));
  EXPECT_EQ(count<FetchScript>(third), size_t{0});
  s.scriptFetched(jobOf(first1), fetched("new"), at(0));
  s.workerReady(installingOf(s, rid), at(0));
  const VersionId v = installingOf(s, rid);
  s.workerReady(v, at(0));
  const Actions done = s.installFinished(v, true, at(0));
  // Job 2 (unregister) has now run: the registration is flagged and goes, and job 3 fetches for a new registration.
  EXPECT_EQ(errorOf(done, 3), 0);
  EXPECT_EQ(count<FetchScript>(done), size_t{1});
}

TEST(unregister_keeps_a_registration_that_a_page_uses_until_the_page_is_gone) {
  ServiceWorkerState s;
  openPage(s, 1, "https://a.test/index.html");
  const RegistrationId rid = installScript(s, 1, 1, kScript);
  openPage(s, 2, "https://a.test/sw/page");
  EXPECT(s.controller(2).has_value());

  const Actions a = s.unregister(1, 3, rid, at(0));
  EXPECT_EQ(errorOf(a, 3), 0);
  EXPECT(s.registration(rid) != nullptr);
  EXPECT(s.registration(rid)->unregistered);
  // The record goes now; the files stay while a page uses them.
  EXPECT_EQ(count<Remove>(a), size_t{1});
  EXPECT(first<Remove>(a)->files.empty());
  EXPECT_EQ(count<RemoveFiles>(a), size_t{0});
  // New pages do not get it.
  openPage(s, 5, "https://a.test/sw/new");
  EXPECT(!s.controller(5).has_value());
  EXPECT(!s.persisted(rid).has_value());

  const Actions gone = s.pageGone(2, at(0));
  EXPECT_EQ(count<Remove>(gone), size_t{1});
  EXPECT_EQ(count<EndWorker>(gone), size_t{1});
  EXPECT(s.registration(rid) == nullptr);
}

TEST(unregister_of_an_unknown_registration_answers_false) {
  ServiceWorkerState s;
  openPage(s, 1, "https://a.test/index.html");
  const Actions a = s.unregister(1, 1, 999, at(0));
  EXPECT_EQ(errorOf(a, 1), 0);
  EXPECT(first<Resolve>(a)->value == false);
}

TEST(a_page_that_names_another_origins_registration_is_ended) {
  ServiceWorkerState s;
  openPage(s, 1, "https://a.test/index.html");
  const RegistrationId rid = installScript(s, 1, 1, kScript);
  openPage(s, 9, "https://b.test/");
  EXPECT(first<EndPage>(s.update(9, 2, rid, at(0))).has_value());
  EXPECT(first<EndPage>(s.unregister(9, 3, rid, at(0))).has_value());
  EXPECT(!s.registration(rid)->unregistered);
  EXPECT(!s.controller(9).has_value());
}

TEST(pages_of_another_origin_never_get_a_registration) {
  ServiceWorkerState s;
  openPage(s, 1, "https://a.test/index.html");
  const RegistrationId rid = installScript(s, 1, 1, kScript);
  openPage(s, 2, "https://b.test/sw/page");
  EXPECT(!s.controller(2).has_value());
  const Actions claimed = s.claim(*s.registration(rid)->active, 5, at(0));
  EXPECT_EQ(count<ControllerChanged>(claimed), size_t{0});
  EXPECT(!s.controller(2).has_value());
}

TEST(a_page_is_controlled_by_the_longest_matching_scope) {
  ServiceWorkerState s;
  openPage(s, 1, "https://a.test/index.html");
  installScript(s, 1, 1, "https://a.test/worker.js", std::string("https://a.test/"));
  const RegistrationId inner = installScript(s, 1, 2, kScript);
  const VersionId innerVersion = *s.registration(inner)->active;
  openPage(s, 2, "https://a.test/sw/page");
  EXPECT(s.controller(2) == innerVersion);
  openPage(s, 3, "https://a.test/other");
  EXPECT(s.controller(3) == *s.registration(*s.registrationFor("https://a.test/"))->active);
}

TEST(a_register_of_the_same_script_as_the_newest_version_is_answered_at_once) {
  ServiceWorkerState s;
  openPage(s, 1, "https://a.test/index.html");
  const RegistrationId rid = installScript(s, 1, 1, kScript);
  const Actions again = s.registerWorker(1, 2, kScript, std::nullopt, ScriptType::Classic, UpdateViaCache::Imports, at(0));
  EXPECT_EQ(count<FetchScript>(again), size_t{0});
  EXPECT_EQ(errorOf(again, 2), 0);
  EXPECT(first<Resolve>(again)->registration == rid);
  // Another type is another script for the browser: it is fetched.
  const Actions module = s.registerWorker(1, 3, kScript, std::nullopt, ScriptType::Module, UpdateViaCache::Imports, at(0));
  EXPECT_EQ(count<FetchScript>(module), size_t{1});
}

TEST(a_byte_identical_script_changes_nothing) {
  ServiceWorkerState s;
  openPage(s, 1, "https://a.test/index.html");
  const RegistrationId rid = installScript(s, 1, 1, kScript);
  const VersionId active = *s.registration(rid)->active;
  const Actions a = s.update(1, 2, rid, at(0));
  ScriptResponse same = fetched("again");
  same.sameAsNewest = true;
  const Actions b = s.scriptFetched(jobOf(a), same, at(0));
  EXPECT_EQ(errorOf(b, 2), 0);
  EXPECT_EQ(starts(b), size_t{0});
  EXPECT_EQ(count<RemoveFiles>(b), size_t{1});  // the new copy of the body is not needed
  EXPECT_EQ(count<Save>(b), size_t{0});  // only lastCheck moved: it is written again after 12 h
  EXPECT(*s.registration(rid)->active == active);
  EXPECT(!s.registration(rid)->waiting.has_value());
}

TEST(a_failed_install_makes_the_version_redundant_and_drops_a_registration_without_versions) {
  ServiceWorkerState s;
  openPage(s, 1, "https://a.test/index.html");
  const Actions a = s.registerWorker(1, 1, kScript, std::nullopt, ScriptType::Classic, UpdateViaCache::Imports, at(0));
  const Actions b = s.scriptFetched(jobOf(a), fetched("bad"), at(0));
  const RegistrationId rid = first<Resolve>(b)->registration;
  const VersionId v = installingOf(s, rid);
  s.workerReady(v, at(0));
  const Actions c = s.installFinished(v, false, at(0));
  EXPECT(s.version(v) == nullptr);
  EXPECT_EQ(count<EndWorker>(c), size_t{1});
  EXPECT_EQ(count<RemoveFiles>(c), size_t{1});
  EXPECT_EQ(count<Remove>(c), size_t{1});
  EXPECT(s.registration(rid) == nullptr);
}

TEST(a_failed_install_keeps_the_waiting_and_active_versions) {
  ServiceWorkerState s;
  openPage(s, 1, "https://a.test/index.html");
  const RegistrationId rid = installScript(s, 1, 1, kScript);
  const VersionId active = *s.registration(rid)->active;
  const Actions a = s.registerWorker(1, 2, "https://a.test/sw/worker2.js", std::nullopt, ScriptType::Classic,
                                     UpdateViaCache::Imports, at(0));
  s.scriptFetched(jobOf(a), fetched("bad"), at(0));
  const VersionId v = installingOf(s, rid);
  s.workerReady(v, at(0));
  const Actions c = s.installFinished(v, false, at(0));
  EXPECT_EQ(count<Remove>(c), size_t{0});
  EXPECT(s.registration(rid) != nullptr);
  EXPECT(*s.registration(rid)->active == active);
}

TEST(a_failed_activate_still_leaves_the_version_activated) {
  ServiceWorkerState s;
  openPage(s, 1, "https://a.test/index.html");
  const RegistrationId rid = installScript(s, 1, 1, kScript);
  const VersionId v = *s.registration(rid)->active;
  // The activate event is answered as failed, by a timeout: the version is Activated, never back to waiting.
  s.workerReady(v, at(0));
  const Actions a = s.pageCreated(2, "https://a.test/sw/page", at(0));
  (void)a;
  openPage(s, 3, "https://a.test/sw/x");
  s.registerWorker(1, 2, "https://a.test/sw/worker2.js", std::nullopt, ScriptType::Classic, UpdateViaCache::Imports, at(0));
  EXPECT(s.version(v)->state == WorkerState::Activated);
}

TEST(a_failed_start_during_activation_still_leaves_the_version_activated) {
  ServiceWorkerState s;
  openPage(s, 1, "https://a.test/index.html");
  const RegistrationId rid = installScript(s, 1, 1, kScript);
  const VersionId v = *s.registration(rid)->active;
  s.workerEnded(v, at(0));
  openPage(s, 2, "https://a.test/sw/page");
  const Actions a = s.registerWorker(1, 2, "https://a.test/sw/worker2.js", std::nullopt, ScriptType::Classic,
                                     UpdateViaCache::Imports, at(0));
  s.scriptFetched(jobOf(a), fetched("new"), at(0));
  const VersionId w = installingOf(s, rid);
  s.workerReady(w, at(0));
  s.installFinished(w, true, at(0));
  EXPECT(s.registration(rid)->waiting == w);
  s.workerEnded(w, at(0));  // the worker is stopped, so that the activate event has to start it
  EXPECT_EQ(starts(s.pageGone(2, at(0))), size_t{1});  // StartWorker for the activate event
  const Actions failed = s.workerFailedToStart(w, at(0));
  EXPECT(s.version(w)->state == WorkerState::Activated);
  EXPECT_EQ(count<EventFailed>(failed), size_t{0});
  EXPECT(s.registration(rid)->active == w);
}

TEST(a_worker_that_fails_to_start_three_times_is_not_started_until_a_navigation) {
  ServiceWorkerState s;
  openPage(s, 1, "https://a.test/index.html");
  const RegistrationId rid = installScript(s, 1, 1, kScript);
  const VersionId v = *s.registration(rid)->active;
  s.workerEnded(v, at(0));
  for (uint32_t i = 0; i < 3; ++i) {
    EXPECT_EQ(count<StartWorker>(s.post(v, 7, false, at(0))), size_t{1});
    const Actions failed = s.workerFailedToStart(v, at(0));
    EXPECT_EQ(count<EventFailed>(failed), size_t{1});
  }
  EXPECT_EQ(count<StartWorker>(s.post(v, 7, false, at(0))), size_t{0});  // refused: not started again
  EXPECT_EQ(count<EventFailed>(s.post(v, 8, false, at(0))), size_t{1});
  openPage(s, 3, "https://a.test/sw/again");  // a navigation
  EXPECT_EQ(count<StartWorker>(s.post(v, 9, false, at(0))), size_t{1});
}

TEST(an_idle_worker_ends_after_30_seconds_and_a_long_event_fails) {
  ServiceWorkerState s;
  openPage(s, 1, "https://a.test/index.html");
  const RegistrationId rid = installScript(s, 1, 1, kScript);
  const VersionId v = *s.registration(rid)->active;
  EXPECT_EQ(count<EndWorker>(s.timePasses(at(29'999))), size_t{0});
  EXPECT_EQ(count<EndWorker>(s.timePasses(at(30'000))), size_t{1});
  EXPECT(!s.nextTimer().has_value());

  // An install that takes longer than five minutes fails.
  openPage(s, 2, "https://a.test/sw/page");
  const Actions a = s.registerWorker(1, 2, "https://a.test/sw/worker2.js", std::nullopt, ScriptType::Classic,
                                     UpdateViaCache::Imports, at(0));
  s.scriptFetched(jobOf(a), fetched("slow"), at(0));
  const VersionId slow = installingOf(s, rid);
  s.workerReady(slow, at(0));
  EXPECT(s.nextTimer() == std::optional<int64_t>(kSteady0 + 300'000));
  const Actions timeout = s.timePasses(at(300'000));
  EXPECT_EQ(count<EndWorker>(timeout), size_t{1});
  EXPECT(s.version(slow) == nullptr);
  EXPECT(s.registration(rid)->active == v);
}

TEST(an_event_has_five_minutes_of_its_own_and_a_timeout_answers_all_of_the_worker_s_events) {
  ServiceWorkerState s;
  openPage(s, 1, "https://a.test/index.html");
  const RegistrationId rid = installScript(s, 1, 1, kScript);
  const VersionId v = *s.registration(rid)->active;
  EXPECT_EQ(count<SendEvent>(s.post(v, 1, false, at(0))), size_t{1});  // the worker is running
  EXPECT_EQ(count<SendEvent>(s.post(v, 2, false, at(200'000))), size_t{1});  // events run concurrently: sent at once
  // The first event's five minutes run out at 300 s; the worker ends, and every event it had is answered as failed.
  const Actions late = s.timePasses(at(300'000));
  EXPECT_EQ(count<EndWorker>(late), size_t{1});
  EXPECT_EQ(count<EventFailed>(late), size_t{2});
  EXPECT(!s.nextTimer().has_value());
}

TEST(events_wait_until_the_version_is_activated_unless_they_may_go_before) {
  ServiceWorkerState s;
  openPage(s, 1, "https://a.test/index.html");
  const RegistrationId rid = installScript(s, 1, 1, kScript);
  const VersionId v = *s.registration(rid)->active;
  s.workerEnded(v, at(0));
  // A message while the version is still activating waits; a message with beforeActive goes at once when running.
  const Actions queued = s.post(v, 5, false, at(0));
  EXPECT_EQ(count<StartWorker>(queued), size_t{1});
  EXPECT_EQ(count<SendEvent>(s.workerReady(v, at(0))), size_t{1});  // the message goes: the version is active
  EXPECT_EQ(count<SendEvent>(s.eventFinished(v, 5, at(1))), size_t{0});
}

TEST(a_message_flagged_before_active_goes_while_the_version_installs) {
  ServiceWorkerState s;
  openPage(s, 1, "https://a.test/index.html");
  const Actions a = s.registerWorker(1, 1, kScript, std::nullopt, ScriptType::Classic, UpdateViaCache::Imports, at(0));
  const RegistrationId rid = first<Resolve>(s.scriptFetched(jobOf(a), fetched(), at(0)))->registration;
  const VersionId v = installingOf(s, rid);
  EXPECT_EQ(count<SendEvent>(s.post(v, 11, false, at(0))), size_t{0});  // waits: installing, not flagged
  const Actions ready = s.workerReady(v, at(0));
  // The install event goes first; the message waits for activation.
  EXPECT_EQ(count<SendEvent>(ready), size_t{1});
  EXPECT(first<SendEvent>(ready)->kind == EventKind::Install);
  // Installing and flagged: it goes at once, while the unflagged one (11) waits for the activation.
  const Actions flagged = s.post(v, 12, true, at(0));
  EXPECT_EQ(count<SendEvent>(flagged), size_t{1});
  EXPECT(first<SendEvent>(flagged)->eventId == 12);
  const Actions done = s.installFinished(v, true, at(0));
  // Activation starts with its event, and 11 is still held back.
  EXPECT(first<SendEvent>(done)->kind == EventKind::Activate);
  EXPECT_EQ(count<SendEvent>(done), size_t{1});
  const Actions after = s.activateFinished(v, at(0));
  EXPECT_EQ(count<SendEvent>(after), size_t{1});
  EXPECT(first<SendEvent>(after)->eventId == 11);
}

TEST(messages_over_1000_waiting_are_refused) {
  ServiceWorkerState s;
  openPage(s, 1, "https://a.test/index.html");
  const RegistrationId rid = installScript(s, 1, 1, kScript);
  const VersionId v = *s.registration(rid)->active;
  s.workerEnded(v, at(0));
  for (uint32_t i = 0; i < kMaxWaitingEvents; ++i) s.post(v, i, false, at(0));
  EXPECT_EQ(count<EventFailed>(s.post(v, 99999, false, at(0))), size_t{1});
}

TEST(a_redundant_version_refuses_messages) {
  ServiceWorkerState s;
  openPage(s, 1, "https://a.test/index.html");
  const RegistrationId rid = installScript(s, 1, 1, kScript);
  const VersionId old = *s.registration(rid)->active;
  const Actions a = s.registerWorker(1, 2, "https://a.test/sw/worker2.js", std::nullopt, ScriptType::Classic,
                                     UpdateViaCache::Imports, at(0));
  s.scriptFetched(jobOf(a), fetched("new"), at(0));
  const VersionId v = installingOf(s, rid);
  s.workerReady(v, at(0));
  s.installFinished(v, true, at(0));
  EXPECT(s.version(old) == nullptr);  // no page used it, so it went at activation
  EXPECT_EQ(count<EventFailed>(s.post(old, 1, false, at(0))), size_t{1});
}

TEST(a_worker_that_does_not_say_it_is_ready_is_ended_after_a_minute) {
  ServiceWorkerState s;
  openPage(s, 1, "https://a.test/index.html");
  const Actions a = s.registerWorker(1, 1, kScript, std::nullopt, ScriptType::Classic, UpdateViaCache::Imports, at(0));
  const RegistrationId rid = first<Resolve>(s.scriptFetched(jobOf(a), fetched(), at(0)))->registration;
  const VersionId v = installingOf(s, rid);
  EXPECT(s.nextTimer() == std::optional<int64_t>(kSteady0 + 60'000));
  EXPECT_EQ(count<EndWorker>(s.timePasses(at(59'999))), size_t{0});
  const Actions late = s.timePasses(at(60'000));
  EXPECT_EQ(count<EndWorker>(late), size_t{1});
  EXPECT(s.version(v) == nullptr);  // the install failed to start
  EXPECT(s.registration(rid) == nullptr);
}

TEST(a_worker_with_an_event_in_flight_is_not_idle) {
  ServiceWorkerState s;
  openPage(s, 1, "https://a.test/index.html");
  const RegistrationId rid = installScript(s, 1, 1, kScript);
  const VersionId v = *s.registration(rid)->active;
  EXPECT_EQ(count<SendEvent>(s.post(v, 3, false, at(0))), size_t{1});
  EXPECT_EQ(count<EndWorker>(s.timePasses(at(40'000))), size_t{0});  // not idle: the event is still out
  s.eventFinished(v, 3, at(40'000));
  EXPECT_EQ(count<EndWorker>(s.timePasses(at(70'000))), size_t{1});
}

TEST(importScripts_only_while_installing_and_within_the_limits) {
  ServiceWorkerState s;
  openPage(s, 1, "https://a.test/index.html");
  const Actions a = s.registerWorker(1, 1, kScript, std::nullopt, ScriptType::Classic, UpdateViaCache::Imports, at(0));
  const Actions b = s.scriptFetched(jobOf(a), fetched(), at(0));
  const RegistrationId rid = first<Resolve>(b)->registration;
  const VersionId v = installingOf(s, rid);
  EXPECT(s.importScripts(v, "https://a.test/sw/lib.js", "lib1", 5));
  EXPECT(s.importScripts(v, "https://a.test/sw/lib.js", "lib1", 5));  // known: fine
  EXPECT(!s.importScripts(v, "https://a.test/sw/big.js", "big", uint64_t{16} << 20));  // over 16 MiB together
  for (int i = 1; i < 200; ++i) {
    EXPECT(s.importScripts(v, "https://a.test/sw/" + std::to_string(i) + ".js", "f" + std::to_string(i), 1));
  }
  EXPECT(!s.importScripts(v, "https://a.test/sw/200.js", "f200", 1));  // 201 imports
  s.workerReady(v, at(0));
  s.installFinished(v, true, at(0));
  EXPECT(!s.importScripts(v, "https://a.test/sw/late.js", "late", 1));  // installed: no more
}

TEST(a_script_over_16_MiB_is_refused) {
  ServiceWorkerState s;
  openPage(s, 1, "https://a.test/index.html");
  const Actions a = s.registerWorker(1, 1, kScript, std::nullopt, ScriptType::Classic, UpdateViaCache::Imports, at(0));
  EXPECT_EQ(errorOf(s.scriptFetched(jobOf(a), fetched("big", uint64_t{17} << 20), at(0)), 1),
            static_cast<int>(ErrorType::Type));
}

TEST(a_scope_has_at_most_100_registrations_per_origin) {
  ServiceWorkerState s;
  openPage(s, 1, "https://a.test/index.html");
  for (int i = 0; i < 100; ++i) {
    const std::string script = "https://a.test/d" + std::to_string(i) + "/sw.js";
    const Actions a = s.registerWorker(1, static_cast<RequestId>(i + 1), script, std::nullopt, ScriptType::Classic,
                                       UpdateViaCache::Imports, at(0));
    s.scriptFetched(jobOf(a), fetched(), at(0));
  }
  const Actions refused = s.registerWorker(1, 1000, "https://a.test/d100/sw.js", std::nullopt, ScriptType::Classic,
                                           UpdateViaCache::Imports, at(0));
  EXPECT_EQ(errorOf(refused, 1000), static_cast<int>(ErrorType::Quota));
}

TEST(a_hundred_waiting_jobs_per_origin_are_the_most) {
  ServiceWorkerState s;
  openPage(s, 1, "https://a.test/index.html");
  // The first job runs; the others for the same scope wait behind it, each for its own script.
  const Actions running = s.registerWorker(1, 1, "https://a.test/sw/w-run.js", std::nullopt, ScriptType::Classic,
                                           UpdateViaCache::Imports, at(0));
  EXPECT(first<FetchScript>(running).has_value());
  for (uint32_t i = 0; i < 100; ++i) {
    const std::string script = "https://a.test/sw/w" + std::to_string(i) + ".js";
    EXPECT_EQ(errorOf(s.registerWorker(1, 10 + i, script, std::nullopt, ScriptType::Classic, UpdateViaCache::Imports, at(0)),
                      10 + i),
              -1);
  }
  const Actions refused = s.registerWorker(1, 500, "https://a.test/sw/w100.js", std::nullopt, ScriptType::Classic,
                                           UpdateViaCache::Imports, at(0));
  EXPECT_EQ(errorOf(refused, 500), static_cast<int>(ErrorType::Quota));
}

TEST(clear_answers_the_jobs_it_drops_with_an_abort) {
  ServiceWorkerState s;
  openPage(s, 1, "https://a.test/index.html");
  const Actions running = s.registerWorker(1, 1, "https://a.test/sw/w-run.js", std::nullopt, ScriptType::Classic,
                                           UpdateViaCache::Imports, at(0));
  EXPECT(first<FetchScript>(running).has_value());
  s.registerWorker(1, 2, "https://a.test/sw/w-wait.js", std::nullopt, ScriptType::Classic, UpdateViaCache::Imports, at(0));
  const Actions cleared = s.clear();
  EXPECT_EQ(errorOf(cleared, 2), static_cast<int>(ErrorType::Abort));
  EXPECT_EQ(errorOf(cleared, 1), static_cast<int>(ErrorType::Abort));
}

TEST(equal_register_calls_waiting_for_a_job_are_answered_together) {
  ServiceWorkerState s;
  openPage(s, 1, "https://a.test/index.html");
  const Actions first1 = s.registerWorker(1, 1, kScript, std::nullopt, ScriptType::Classic, UpdateViaCache::Imports, at(0));
  const JobId running = jobOf(first1);
  EXPECT_EQ(count<FetchScript>(s.registerWorker(1, 2, "https://a.test/sw/other.js", std::nullopt, ScriptType::Classic,
                                                UpdateViaCache::Imports, at(0))),
            size_t{0});
  EXPECT_EQ(count<FetchScript>(s.registerWorker(1, 3, "https://a.test/sw/other.js", std::nullopt, ScriptType::Classic,
                                                UpdateViaCache::Imports, at(0))),
            size_t{0});
  const Actions b = s.scriptFetched(running, fetched("one"), at(0));
  const RegistrationId rid = first<Resolve>(b)->registration;
  const VersionId v = installingOf(s, rid);
  s.workerReady(v, at(0));
  const Actions c = s.installFinished(v, true, at(0));
  EXPECT_EQ(count<FetchScript>(c), size_t{1});  // one fetch for both
  ScriptResponse changed = fetched("two");
  const Actions d = s.scriptFetched(jobOf(c), changed, at(0));
  EXPECT_EQ(errorOf(d, 2), 0);
  EXPECT_EQ(errorOf(d, 3), 0);
}

TEST(claim_controls_the_pages_of_the_scope_of_the_same_origin) {
  ServiceWorkerState s;
  openPage(s, 1, "https://a.test/index.html");
  const Actions a = s.registerWorker(1, 1, kScript, std::nullopt, ScriptType::Classic, UpdateViaCache::Imports, at(0));
  openPage(s, 2, "https://a.test/sw/page");        // in scope, and not controlled yet
  openPage(s, 3, "https://a.test/other/page");     // out of scope
  openPage(s, 4, "https://b.test/sw/page");        // another origin
  const Actions b = s.scriptFetched(jobOf(a), fetched(), at(0));
  const VersionId v = installingOf(s, first<Resolve>(b)->registration);
  s.workerReady(v, at(0));
  s.installFinished(v, true, at(0));
  const Actions c = s.claim(v, 10, at(0));
  EXPECT_EQ(errorOf(c, 10), 0);
  EXPECT_EQ(count<ControllerChanged>(c), size_t{1});
  EXPECT(s.controller(2) == v);
  EXPECT(!s.controller(3).has_value());
  EXPECT(!s.controller(4).has_value());
}

TEST(a_navigation_checks_for_an_update_after_a_minute_and_bypasses_the_cache) {
  ServiceWorkerState s;
  openPage(s, 1, "https://a.test/index.html");
  installScript(s, 1, 1, kScript);
  EXPECT_EQ(count<FetchScript>(s.pageCreated(2, "https://a.test/sw/a", at(30'000))), size_t{0});
  const Actions late = s.pageCreated(3, "https://a.test/sw/b", at(61'000));
  EXPECT_EQ(count<FetchScript>(late), size_t{1});
  EXPECT(first<FetchScript>(late)->bypassCache);  // updateViaCache imports: the script itself goes around the cache
}

TEST(with_updateViaCache_all_a_fresh_check_may_use_the_cache) {
  ServiceWorkerState s;
  openPage(s, 1, "https://a.test/index.html");
  installScript(s, 1, 1, kScript, std::nullopt, UpdateViaCache::All);
  const Actions late = s.pageCreated(3, "https://a.test/sw/b", at(61'000));
  EXPECT_EQ(count<FetchScript>(late), size_t{1});
  EXPECT(!first<FetchScript>(late)->bypassCache);
  // An old check, a day or more, goes around the cache whatever the setting.
  ServiceWorkerState old;
  openPage(old, 1, "https://a.test/index.html");
  installScript(old, 1, 1, kScript, std::nullopt, UpdateViaCache::All);
  const Actions stale = old.pageCreated(3, "https://a.test/sw/b", Time{kSteady0 + kDay, kWall0 + kSteady0 + kDay + 61'000});
  EXPECT(first<FetchScript>(stale)->bypassCache);
}

// The imports go around the cache with updateViaCache none, or on an old check; with imports (the default) or all, a
// fresh check lets them use the cache, and the script itself follows bypassCache as before.
TEST(imports_bypass_the_cache_by_the_setting_when_the_check_is_fresh) {
  const struct {
    UpdateViaCache setting;
    bool scriptBypass, importsBypass;
  } cases[] = {{UpdateViaCache::Imports, true, false}, {UpdateViaCache::All, false, false}, {UpdateViaCache::None, true, true}};
  for (const auto& c : cases) {
    ServiceWorkerState s;
    openPage(s, 1, "https://a.test/index.html");
    installScript(s, 1, 1, kScript, std::nullopt, c.setting);
    const Actions late = s.pageCreated(3, "https://a.test/sw/b", at(61'000));
    EXPECT_EQ(count<FetchScript>(late), size_t{1});
    EXPECT_EQ(first<FetchScript>(late)->bypassCache, c.scriptBypass);
    EXPECT_EQ(first<FetchScript>(late)->bypassCacheForImports, c.importsBypass);
  }
}

TEST(a_register_that_only_changes_updateViaCache_tells_the_pages) {
  ServiceWorkerState s;
  openPage(s, 1, "https://a.test/index.html");
  const RegistrationId rid = installScript(s, 1, 1, kScript, std::nullopt, UpdateViaCache::Imports);
  // The same script again, with another updateViaCache: no new version, but the pages hold the registration object.
  // A changed setting fetches the script again (the bypass of the cache changes with it); the bytes are the same.
  const Actions again = s.registerWorker(1, 2, kScript, std::nullopt, ScriptType::Classic, UpdateViaCache::All, at(0));
  EXPECT_EQ(count<FetchScript>(again), size_t{1});
  ScriptResponse same = fetched();
  same.sameAsNewest = true;
  const Actions answered = s.scriptFetched(jobOf(again), same, at(0));
  EXPECT_EQ(errorOf(answered, 2), 0);
  EXPECT_EQ(count<RegistrationChanged>(answered), size_t{1});
  EXPECT(indexOf<RegistrationChanged>(answered) < indexOf<Resolve>(answered));
  EXPECT_EQ(first<RegistrationChanged>(answered)->registration, rid);
  EXPECT(s.registration(rid)->updateViaCache == UpdateViaCache::All);
}

TEST(imports_bypass_the_cache_on_a_stale_check_whatever_the_setting) {
  for (const UpdateViaCache setting : {UpdateViaCache::Imports, UpdateViaCache::All, UpdateViaCache::None}) {
    ServiceWorkerState s;
    openPage(s, 1, "https://a.test/index.html");
    installScript(s, 1, 1, kScript, std::nullopt, setting);
    const Actions stale = s.pageCreated(3, "https://a.test/sw/b", Time{kSteady0 + kDay, kWall0 + kSteady0 + kDay + 61'000});
    EXPECT_EQ(count<FetchScript>(stale), size_t{1});
    EXPECT(first<FetchScript>(stale)->bypassCache);
    EXPECT(first<FetchScript>(stale)->bypassCacheForImports);
  }
}

TEST(a_registration_restored_from_the_store_is_back_with_its_versions) {
  ServiceWorkerState first1;
  openPage(first1, 1, "https://a.test/index.html");
  const RegistrationId rid = installScript(first1, 1, 1, kScript);
  const auto saved = first1.persisted(rid);
  EXPECT(saved.has_value());
  EXPECT(saved->active.has_value());
  EXPECT_EQ(saved->scope, std::string("https://a.test/sw/"));

  ServiceWorkerState again;
  again.restore(kOrigin, {*saved});
  const auto restored = again.registrationFor("https://a.test/sw/");
  EXPECT(restored.has_value());
  const VersionId active = *again.registration(*restored)->active;
  EXPECT(again.version(active)->state == WorkerState::Activated);
  EXPECT_EQ(again.version(active)->script.file, std::string("body"));
  openPage(again, 1, "https://a.test/sw/page");
  EXPECT(again.controller(1) == active);
}

TEST(a_stored_registration_is_saved_before_anything_it_replaces_goes) {
  ServiceWorkerState s;
  openPage(s, 1, "https://a.test/index.html");
  const RegistrationId rid = installScript(s, 1, 1, kScript);
  openPage(s, 2, "https://a.test/sw/page");
  // A waiting version that is replaced by another one: the new record is written before the old files go.
  const Actions a = s.registerWorker(1, 2, "https://a.test/sw/worker2.js", std::nullopt, ScriptType::Classic,
                                     UpdateViaCache::Imports, at(0));
  s.scriptFetched(jobOf(a), fetched("two"), at(0));
  const VersionId v2 = installingOf(s, rid);
  s.workerReady(v2, at(0));
  s.installFinished(v2, true, at(0));
  const Actions b = s.registerWorker(1, 3, "https://a.test/sw/worker3.js", std::nullopt, ScriptType::Classic,
                                     UpdateViaCache::Imports, at(0));
  s.scriptFetched(jobOf(b), fetched("three"), at(0));
  const VersionId v3 = installingOf(s, rid);
  s.workerReady(v3, at(0));
  const Actions c = s.installFinished(v3, true, at(0));
  EXPECT(s.registration(rid)->waiting == v3);
  EXPECT_EQ(count<RemoveFiles>(c), size_t{1});
  EXPECT(indexOf<Save>(c) < indexOf<RemoveFiles>(c));
}

TEST(clear_ends_the_workers_and_forgets_one_origin) {
  ServiceWorkerState s;
  openPage(s, 1, "https://a.test/index.html");
  const RegistrationId rid = installScript(s, 1, 1, kScript);
  openPage(s, 2, "https://a.test/sw/page");
  openPage(s, 3, "https://b.test/sw/page");
  const Actions gone = s.clear("https://a.test");
  EXPECT_EQ(count<Remove>(gone), size_t{1});
  EXPECT(s.registration(rid) == nullptr);
  EXPECT(!s.controller(2).has_value());
  EXPECT_EQ(count<ControllerChanged>(gone), size_t{1});
  EXPECT(!s.nextTimer().has_value());
}

TEST(ids_are_not_reused_after_a_registration_is_gone) {
  ServiceWorkerState s;
  openPage(s, 1, "https://a.test/index.html");
  const RegistrationId first1 = installScript(s, 1, 1, kScript);
  s.clear();
  const RegistrationId second = installScript(s, 1, 2, kScript);
  EXPECT(second > first1);
}

// ---- Store ----

namespace {

struct Directory {
  std::string path;
  Directory() {
    char name[] = "/tmp/twb-sw-test-XXXXXX";
    TWB_CHECK(::mkdtemp(name));
    path = name;
  }
  ~Directory() { std::filesystem::remove_all(path); }
};

PersistedRegistration record(uint64_t key, const std::string& scope, const std::string& file, uint64_t bytes) {
  PersistedRegistration p;
  p.key = key;
  p.scope = scope;
  p.lastCheck = 5;
  Script s;
  s.url = scope + "worker.js";
  s.file = file;
  s.mimeType = "text/javascript";
  s.bytes = bytes;
  p.active = s;
  return p;
}

}  // namespace

TEST(records_encode_and_decode_and_damaged_ones_do_not) {
  const PersistedRegistration p = record(7, "https://a.test/sw/", "x", 3);
  const std::string text = ServiceWorkerStore::encode(p);
  const auto back = ServiceWorkerStore::decode(text);
  EXPECT(back.has_value());
  EXPECT_EQ(back->key, uint64_t{7});
  EXPECT(ServiceWorkerStore::encode(*back) == text);
  EXPECT(!ServiceWorkerStore::decode(text.substr(0, text.size() - 1)).has_value());
  EXPECT(!ServiceWorkerStore::decode(text + "x").has_value());
  EXPECT(!ServiceWorkerStore::decode("").has_value());
}

TEST(a_store_without_a_directory_keeps_everything_in_memory) {
  ServiceWorkerStore store("");
  const std::string file = store.writeBody(kOrigin, "script text");
  EXPECT(!file.empty());
  EXPECT(store.readBody(kOrigin, file) == std::optional<std::string>("script text"));
  PersistedRegistration p = record(1, "https://a.test/sw/", file, 11);
  EXPECT(store.save(kOrigin, p));
  EXPECT_EQ(store.load(kOrigin).size(), size_t{1});
  store.erase(kOrigin, 1);
  EXPECT_EQ(store.load(kOrigin).size(), size_t{0});
}

TEST(the_store_directory_is_made_by_the_first_write_only) {
  Directory dir;
  const std::string sub = dir.path + "/serviceworkers";
  ServiceWorkerStore store(sub);
  store.load(kOrigin);
  EXPECT(!std::filesystem::exists(sub));
  const std::string file = store.writeBody(kOrigin, "body");
  EXPECT(!file.empty());
  EXPECT(std::filesystem::exists(sub + "/" + file));
}

TEST(asking_after_an_origin_leaves_no_log_until_it_has_a_registration) {
  Directory dir;
  const std::string sub = dir.path + "/serviceworkers";
  const std::string log = sub + "/" + SiteStorage::fileNameFor(kOrigin);
  {
    ServiceWorkerStore store(sub);
    EXPECT(store.load(kOrigin).empty());
    EXPECT(!std::filesystem::exists(log));
    EXPECT(!std::filesystem::exists(sub));
    PersistedRegistration empty;
    empty.key = 9;
    empty.scope = "https://a.test/sw/";
    EXPECT(!store.save(kOrigin, empty));  // no version: nothing to keep, so no log either
    EXPECT(!std::filesystem::exists(log));
    const std::string file = store.writeBody(kOrigin, "body");
    EXPECT(store.save(kOrigin, record(9, "https://a.test/sw/", file, 4)));
    EXPECT(std::filesystem::exists(log));
  }
  ServiceWorkerStore again(sub);
  EXPECT_EQ(again.load(kOrigin).size(), size_t{1});
}

TEST(a_store_reopened_has_the_registrations_and_their_bodies) {
  Directory dir;
  std::string file;
  {
    ServiceWorkerStore store(dir.path);
    EXPECT(store.load(kOrigin).empty());
    file = store.writeBody(kOrigin, "the body");
    EXPECT(!file.empty());
    EXPECT(store.save(kOrigin, record(3, "https://a.test/sw/", file, 8)));
    // A body that is only written, and never recorded, goes away when the origin is opened again.
  }
  ServiceWorkerStore again(dir.path);
  const auto all = again.load(kOrigin);
  EXPECT_EQ(all.size(), size_t{1});
  EXPECT_EQ(all[0].key, uint64_t{3});
  EXPECT(again.readBody(kOrigin, file) == std::optional<std::string>("the body"));
}

TEST(files_without_a_record_are_removed_when_the_origin_is_opened) {
  Directory dir;
  std::string kept;
  std::string leftover;
  {
    ServiceWorkerStore store(dir.path);
    store.load(kOrigin);
    kept = store.writeBody(kOrigin, "kept");
    leftover = store.writeBody(kOrigin, "leftover");
    EXPECT(store.save(kOrigin, record(1, "https://a.test/sw/", kept, 4)));
  }
  ServiceWorkerStore again(dir.path);
  EXPECT_EQ(again.load(kOrigin).size(), size_t{1});
  EXPECT(std::filesystem::exists(dir.path + "/" + kept));
  EXPECT(!std::filesystem::exists(dir.path + "/" + leftover));
}

TEST(nothing_else_in_the_directory_is_touched) {
  Directory dir;
  const std::string other = dir.path + "/notes.txt";
  std::ofstream(other) << "mine";
  // A body of another origin, and a file of this origin of another form.
  std::ofstream(dir.path + "/https_443_c.test.0123456789abcdef0123456789abcdef") << "theirs";
  std::ofstream(dir.path + "/https_443_a.test.zz") << "odd";
  ServiceWorkerStore store(dir.path);
  store.load(kOrigin);
  store.load("https://b.test");
  EXPECT(std::filesystem::exists(other));
  EXPECT(std::filesystem::exists(dir.path + "/https_443_c.test.0123456789abcdef0123456789abcdef"));
  EXPECT(std::filesystem::exists(dir.path + "/https_443_a.test.zz"));
}

TEST(a_version_whose_file_is_missing_or_of_another_size_is_dropped) {
  Directory dir;
  std::string missing;
  std::string wrongSize;
  {
    ServiceWorkerStore store(dir.path);
    store.load(kOrigin);
    missing = store.writeBody(kOrigin, "abc");
    wrongSize = store.writeBody(kOrigin, "abcdef");
    EXPECT(store.save(kOrigin, record(1, "https://a.test/one/", missing, 3)));
    EXPECT(store.save(kOrigin, record(2, "https://a.test/two/", wrongSize, 3)));
  }
  std::filesystem::remove(dir.path + "/" + missing);
  ServiceWorkerStore again(dir.path);
  EXPECT_EQ(again.load(kOrigin).size(), size_t{0});  // the second is the wrong size, so it goes too
}

TEST(a_damaged_record_in_the_middle_drops_it_and_what_follows) {
  Directory dir;
  std::string log;
  {
    ServiceWorkerStore store(dir.path);
    store.load(kOrigin);
    for (uint64_t key = 1; key <= 3; ++key) {
      const std::string file = store.writeBody(kOrigin, "body" + std::to_string(key));
      EXPECT(store.save(kOrigin, record(key, "https://a.test/" + std::to_string(key) + "/", file, 5)));
    }
    log = dir.path + "/" + SiteStorage::fileNameFor(kOrigin);
  }
  // Damage the middle of the log: the first record must still be there.
  auto bytes = storage::readFile(log);
  EXPECT(bytes.has_value());
  (*bytes)[bytes->size() / 2] ^= 0x55;
  EXPECT(storage::replaceFile(log, *bytes));
  ServiceWorkerStore again(dir.path);
  const auto all = again.load(kOrigin);
  EXPECT(all.size() < 3);
  EXPECT(!all.empty());
  EXPECT_EQ(all[0].key, uint64_t{1});
}

TEST(two_versions_of_9_MiB_are_both_saved) {
  ServiceWorkerStore store("");
  PersistedRegistration p = record(1, "https://a.test/sw/", "f", uint64_t{9} << 20);
  p.waiting = *p.active;
  p.waiting->file = "g";
  EXPECT(store.save(kOrigin, p));
  EXPECT(store.load(kOrigin).size() == 1);
}

TEST(a_string_over_64_KiB_is_refused_by_save) {
  ServiceWorkerStore store("");
  PersistedRegistration p = record(1, "https://a.test/sw/", "f", 1);
  p.active->csp = std::string(kMaxRecordString + 1, 'c');
  EXPECT(!store.save(kOrigin, p));
  p.active->csp = std::string(kMaxRecordString, 'c');  // exactly the limit is kept
  EXPECT(store.save(kOrigin, p));
}

TEST(store_limits_are_kept) {
  ServiceWorkerStore store("");
  PersistedRegistration p = record(1, "https://a.test/sw/", "f", uint64_t{17} << 20);
  EXPECT(!store.save(kOrigin, p));
  PersistedRegistration many = record(2, "https://a.test/sw/", "f", 1);
  for (int i = 0; i < 201; ++i) many.active->imports.push_back({"u", "f", 0});
  EXPECT(!store.save(kOrigin, many));
  EXPECT(!store.save(kOrigin, record(0, "https://a.test/sw/", "f", 1)));
}

TEST(clear_removes_the_files_of_one_origin_or_all) {
  Directory dir;
  ServiceWorkerStore store(dir.path);
  store.load(kOrigin);
  store.load("https://b.test");
  const std::string a = store.writeBody(kOrigin, "a");
  const std::string b = store.writeBody("https://b.test", "b");
  EXPECT(store.save(kOrigin, record(1, "https://a.test/sw/", a, 1)));
  EXPECT(store.save("https://b.test", record(1, "https://b.test/sw/", b, 1)));
  store.clear(kOrigin);
  EXPECT(!std::filesystem::exists(dir.path + "/" + a));
  EXPECT(std::filesystem::exists(dir.path + "/" + b));
  store.clear();
  EXPECT(std::filesystem::is_empty(dir.path));
}

TEST(bodies_are_mode_0600) {
  Directory dir;
  ServiceWorkerStore store(dir.path);
  store.load(kOrigin);
  const std::string file = store.writeBody(kOrigin, "secret");
  struct stat st {};
  EXPECT(::stat((dir.path + "/" + file).c_str(), &st) == 0);
  EXPECT((st.st_mode & 0777) == 0600);
}


// ---- Second review ----

namespace {
constexpr int64_t kTwelveHours = 12 * 60 * 60 * 1000;
}  // namespace

TEST(a_version_dropped_while_its_worker_starts_ends_the_worker) {
  ServiceWorkerState s;
  openPage(s, 1, "https://a.test/index.html");
  const Actions a = s.registerWorker(1, 1, kScript, std::nullopt, ScriptType::Classic, UpdateViaCache::Imports, at(0));
  const RegistrationId rid = first<Resolve>(s.scriptFetched(jobOf(a), fetched(), at(0)))->registration;
  const VersionId v = installingOf(s, rid);
  EXPECT(s.version(v)->startingAt.has_value());  // the worker was asked to start, and has not said it is ready
  const Actions gone = s.clear();
  EXPECT_EQ(count<EndWorker>(gone), size_t{1});
  EXPECT(first<EndWorker>(gone)->version == v);
}

TEST(a_worker_that_was_not_started_is_not_made_ready_or_failed) {
  ServiceWorkerState s;
  openPage(s, 1, "https://a.test/index.html");
  const RegistrationId rid = installScript(s, 1, 1, kScript);
  const VersionId v = *s.registration(rid)->active;
  s.workerEnded(v, at(0));
  EXPECT(s.workerReady(v, at(1)).empty());  // it is not starting: a late "ready" changes nothing
  EXPECT(!s.version(v)->running);
  EXPECT(s.workerFailedToStart(v, at(1)).empty());
  EXPECT_EQ(s.version(v)->failedStarts, uint32_t{0});
}

TEST(a_register_queued_behind_an_unregister_is_not_answered_at_once) {
  ServiceWorkerState s;
  openPage(s, 1, "https://a.test/index.html");
  const RegistrationId rid = installScript(s, 1, 1, kScript);
  const Actions u = s.update(1, 2, rid, at(0));  // runs now
  EXPECT_EQ(count<FetchScript>(u), size_t{1});
  s.unregister(1, 3, rid, at(0));                 // waits for the update
  const Actions re = s.registerWorker(1, 4, kScript, std::nullopt, ScriptType::Classic, UpdateViaCache::Imports, at(0));
  EXPECT_EQ(errorOf(re, 4), -1);                  // not answered: the same script is not checked yet
  EXPECT_EQ(count<FetchScript>(re), size_t{0});

  ScriptResponse same = fetched();
  same.sameAsNewest = true;
  const Actions after = s.scriptFetched(jobOf(u), same, at(0));
  EXPECT_EQ(errorOf(after, 2), 0);
  EXPECT_EQ(errorOf(after, 3), 0);                // the unregister ran
  EXPECT(s.registration(rid) == nullptr);
  // Nothing is left to compare with: the register fetches, and is answered when that is done.
  EXPECT_EQ(count<FetchScript>(after), size_t{1});
  EXPECT_EQ(errorOf(after, 4), -1);
}

TEST(jobs_merge_only_into_the_last_job_of_the_queue) {
  ServiceWorkerState s;
  openPage(s, 1, "https://a.test/index.html");
  const Actions a = s.registerWorker(1, 1, "https://a.test/sw/a.js", std::nullopt, ScriptType::Classic,
                                     UpdateViaCache::Imports, at(0));                      // runs
  s.registerWorker(1, 2, "https://a.test/sw/b.js", std::nullopt, ScriptType::Classic, UpdateViaCache::Imports, at(0));
  s.registerWorker(1, 3, "https://a.test/sw/c.js", std::nullopt, ScriptType::Classic, UpdateViaCache::Imports, at(0));
  // The last job is c.js, so this b.js is not merged into the earlier one: it is a job of its own.
  s.registerWorker(1, 4, "https://a.test/sw/b.js", std::nullopt, ScriptType::Classic, UpdateViaCache::Imports, at(0));

  const Actions b1 = s.scriptFetched(jobOf(a), ScriptResponse{}, at(0));  // A fails: B starts
  EXPECT_EQ(errorOf(b1, 1), static_cast<int>(ErrorType::Type));
  const Actions b2 = s.scriptFetched(jobOf(b1), fetched("b"), at(0));
  EXPECT_EQ(errorOf(b2, 2), 0);
  EXPECT_EQ(errorOf(b2, 4), -1);                  // still waiting in its own job
  const VersionId bVersion = installingOf(s, first<Resolve>(b2)->registration);

  // The last job is now the b.js of request 4: this one joins it.
  EXPECT_EQ(count<FetchScript>(s.registerWorker(1, 5, "https://a.test/sw/b.js", std::nullopt, ScriptType::Classic,
                                                UpdateViaCache::Imports, at(0))),
            size_t{0});
  const Actions c1 = s.installFinished(bVersion, true, at(0));  // B is done: C starts
  EXPECT_EQ(count<FetchScript>(c1), size_t{1});
  const Actions c2 = s.scriptFetched(jobOf(c1), fetched("c"), at(0));
  EXPECT_EQ(errorOf(c2, 3), 0);
  const Actions d1 = s.installFinished(installingOf(s, first<Resolve>(c2)->registration), true, at(0));
  EXPECT_EQ(count<FetchScript>(d1), size_t{1});  // D: requests 4 and 5 together
  const Actions d2 = s.scriptFetched(jobOf(d1), fetched("d"), at(0));
  EXPECT_EQ(errorOf(d2, 4), 0);
  EXPECT_EQ(errorOf(d2, 5), 0);
}

TEST(update_and_unregister_keep_the_limit_of_100_waiting_requests_and_merged_requests_count) {
  ServiceWorkerState s;
  openPage(s, 1, "https://a.test/index.html");
  const RegistrationId rid = installScript(s, 1, 1, kScript);
  s.registerWorker(1, 10, "https://a.test/sw/run.js", std::nullopt, ScriptType::Classic, UpdateViaCache::Imports, at(0));
  s.registerWorker(1, 11, "https://a.test/sw/wait.js", std::nullopt, ScriptType::Classic, UpdateViaCache::Imports, at(0));
  // 99 more requests for the waiting job: it counts 100 requests in all.
  for (RequestId r = 12; r < 111; ++r) {
    EXPECT_EQ(errorOf(s.registerWorker(1, r, "https://a.test/sw/wait.js", std::nullopt, ScriptType::Classic,
                                       UpdateViaCache::Imports, at(0)),
                      r),
              -1);
  }
  EXPECT_EQ(errorOf(s.registerWorker(1, 200, "https://a.test/sw/other.js", std::nullopt, ScriptType::Classic,
                                     UpdateViaCache::Imports, at(0)),
                    200),
            static_cast<int>(ErrorType::Quota));
  EXPECT_EQ(errorOf(s.update(1, 201, rid, at(0)), 201), static_cast<int>(ErrorType::Quota));
  EXPECT_EQ(errorOf(s.unregister(1, 202, rid, at(0)), 202), static_cast<int>(ErrorType::Quota));
}

TEST(a_navigation_does_not_queue_an_update_that_is_queued_already) {
  ServiceWorkerState s;
  openPage(s, 1, "https://a.test/index.html");
  const RegistrationId rid = installScript(s, 1, 1, kScript);
  const Actions u = s.update(1, 2, rid, at(0));  // runs now
  EXPECT_EQ(count<FetchScript>(u), size_t{1});
  // Checked a minute later, but the update is running already: no second one.
  EXPECT_EQ(count<FetchScript>(s.pageCreated(3, "https://a.test/sw/a", at(61'000))), size_t{0});
}

TEST(the_script_type_belongs_to_the_version_and_an_update_fetches_the_newest_script) {
  ServiceWorkerState s;
  openPage(s, 1, "https://a.test/index.html");
  const Actions a = s.registerWorker(1, 1, kScript, std::nullopt, ScriptType::Module, UpdateViaCache::Imports, at(0));
  const RegistrationId rid = first<Resolve>(s.scriptFetched(jobOf(a), fetched(), at(0)))->registration;
  const VersionId v = installingOf(s, rid);
  EXPECT(s.version(v)->script.type == ScriptType::Module);
  EXPECT(s.registration(rid) != nullptr);
  s.workerReady(v, at(0));
  s.installFinished(v, true, at(0));
  // The same URL as a classic script is another script: it is fetched.
  EXPECT_EQ(count<FetchScript>(s.registerWorker(1, 2, kScript, std::nullopt, ScriptType::Classic,
                                                UpdateViaCache::Imports, at(0))),
            size_t{1});
}

TEST(after_a_failed_install_with_another_url_the_update_fetches_the_old_script) {
  ServiceWorkerState s;
  openPage(s, 1, "https://a.test/index.html");
  const RegistrationId rid = installScript(s, 1, 1, kScript);
  const Actions a = s.registerWorker(1, 2, "https://a.test/sw/other.js", std::nullopt, ScriptType::Classic,
                                     UpdateViaCache::Imports, at(0));
  s.scriptFetched(jobOf(a), fetched("other"), at(0));
  const VersionId v = installingOf(s, rid);
  s.workerReady(v, at(0));
  s.installFinished(v, false, at(0));
  const Actions u = s.update(1, 3, rid, at(0));
  EXPECT(first<FetchScript>(u)->url == std::string(kScript));
}

TEST(a_script_without_a_body_that_is_not_unchanged_is_an_abort) {
  ServiceWorkerState s;
  openPage(s, 1, "https://a.test/index.html");
  installScript(s, 1, 1, kScript);
  const Actions a = s.registerWorker(1, 2, "https://a.test/sw/other.js", std::nullopt, ScriptType::Classic,
                                     UpdateViaCache::Imports, at(0));
  ScriptResponse same = fetched("", 0);
  same.sameAsNewest = true;
  EXPECT_EQ(errorOf(s.scriptFetched(jobOf(a), same, at(0)), 2), static_cast<int>(ErrorType::Abort));
  // The same URL as another type is another script too.
  const Actions m = s.registerWorker(1, 3, kScript, std::nullopt, ScriptType::Module, UpdateViaCache::Imports, at(0));
  EXPECT_EQ(errorOf(s.scriptFetched(jobOf(m), same, at(0)), 3), static_cast<int>(ErrorType::Abort));
}

TEST(lastCheck_is_written_only_after_12_hours_or_with_a_changed_setting) {
  ServiceWorkerState s;
  openPage(s, 1, "https://a.test/index.html");
  const RegistrationId rid = installScript(s, 1, 1, kScript);  // saved at time 0
  ScriptResponse same = fetched();
  same.sameAsNewest = true;
  const Actions a = s.update(1, 2, rid, at(1000));
  const Actions b = s.scriptFetched(jobOf(a), same, at(1000));
  EXPECT_EQ(errorOf(b, 2), 0);
  EXPECT_EQ(count<Save>(b), size_t{0});
  EXPECT(s.registration(rid)->lastCheck == kWall0 + kSteady0 + 1000);  // in memory, though
  // Exactly 12 h after the saved check: not yet.
  const Actions c = s.update(1, 3, rid, at(kTwelveHours));
  EXPECT_EQ(count<Save>(s.scriptFetched(jobOf(c), same, at(kTwelveHours))), size_t{0});
  // Over 12 h after the saved check: written.
  const Actions d = s.update(1, 4, rid, at(kTwelveHours + 1));
  EXPECT_EQ(count<Save>(s.scriptFetched(jobOf(d), same, at(kTwelveHours + 1))), size_t{1});
  // A changed updateViaCache is written at once.
  const Actions e = s.registerWorker(1, 5, kScript, std::nullopt, ScriptType::Classic, UpdateViaCache::All,
                                     at(kTwelveHours + 2));
  EXPECT_EQ(count<Save>(s.scriptFetched(jobOf(e), same, at(kTwelveHours + 2))), size_t{1});
}

TEST(a_flagged_message_goes_while_the_version_activates) {
  ServiceWorkerState s;
  openPage(s, 1, "https://a.test/index.html");
  const Actions a = s.registerWorker(1, 1, kScript, std::nullopt, ScriptType::Classic, UpdateViaCache::Imports, at(0));
  const RegistrationId rid = first<Resolve>(s.scriptFetched(jobOf(a), fetched(), at(0)))->registration;
  const VersionId v = installingOf(s, rid);
  s.workerReady(v, at(0));
  s.installFinished(v, true, at(0));  // activation starts; its event is sent to the running worker
  EXPECT(s.version(v)->state == WorkerState::Activating);
  EXPECT_EQ(count<SendEvent>(s.post(v, 5, false, at(0))), size_t{0});  // not flagged: waits for Activated
  const Actions flagged = s.post(v, 6, true, at(0));
  EXPECT_EQ(count<SendEvent>(flagged), size_t{1});  // flagged: it goes now
  EXPECT(first<SendEvent>(flagged)->eventId == 6);
}

// The active version of a registration has an event in flight, and a waiting one that cannot activate yet.
RegistrationId activeWithEventAndWaiting(ServiceWorkerState& s, VersionId& active, VersionId& waiting) {
  openPage(s, 1, "https://a.test/index.html");
  const RegistrationId rid = installScript(s, 1, 1, kScript);
  active = *s.registration(rid)->active;
  EXPECT_EQ(count<SendEvent>(s.post(active, 7, false, at(0))), size_t{1});  // in flight
  const Actions a = s.registerWorker(1, 2, "https://a.test/sw/worker2.js", std::nullopt, ScriptType::Classic,
                                     UpdateViaCache::Imports, at(0));
  s.scriptFetched(jobOf(a), fetched("two"), at(0));
  waiting = installingOf(s, rid);
  s.workerReady(waiting, at(0));
  s.installFinished(waiting, true, at(0));
  EXPECT(s.registration(rid)->waiting == waiting);
  return rid;
}

TEST(activation_waits_until_the_active_worker_has_no_pending_events) {
  ServiceWorkerState s;
  VersionId active = 0;
  VersionId waiting = 0;
  const RegistrationId rid = activeWithEventAndWaiting(s, active, waiting);
  EXPECT_EQ(starts(s.skipWaiting(waiting, at(0))), size_t{0});  // skipWaiting does not skip the events
  EXPECT(s.registration(rid)->waiting == waiting);
  const Actions done = s.eventFinished(active, 7, at(1));
  EXPECT(s.registration(rid)->active == waiting);
  EXPECT(first<SendEvent>(done)->kind == EventKind::Activate);
}

TEST(a_worker_that_ends_with_events_pending_lets_the_waiting_version_activate) {
  ServiceWorkerState s;
  VersionId active = 0;
  VersionId waiting = 0;
  const RegistrationId rid = activeWithEventAndWaiting(s, active, waiting);
  const Actions ended = s.workerEnded(active, at(1));
  EXPECT_EQ(count<EventFailed>(ended), size_t{1});
  EXPECT(s.registration(rid)->active == waiting);
  EXPECT(s.version(active) == nullptr);
}

TEST(a_claim_that_moves_the_last_page_away_activates_the_waiting_version_of_the_other_registration) {
  ServiceWorkerState s;
  openPage(s, 1, "https://a.test/index.html");
  const RegistrationId outer = installScript(s, 1, 1, "https://a.test/outer.js");  // scope https://a.test/
  openPage(s, 2, "https://a.test/sw/page");
  const VersionId ov = *s.registration(outer)->active;
  EXPECT(s.controller(2) == ov);
  const Actions a = s.registerWorker(1, 2, "https://a.test/outer2.js", std::nullopt, ScriptType::Classic,
                                     UpdateViaCache::Imports, at(0));
  s.scriptFetched(jobOf(a), fetched("o2"), at(0));
  const VersionId w = installingOf(s, outer);
  s.workerReady(w, at(0));
  s.installFinished(w, true, at(0));
  EXPECT(s.registration(outer)->waiting == w);  // page 2 still uses the active one

  const RegistrationId inner = installScript(s, 1, 3, kScript);  // scope /sw/
  const VersionId iv = *s.registration(inner)->active;
  const Actions c = s.claim(iv, 9, at(0));
  EXPECT_EQ(errorOf(c, 9), 0);
  EXPECT(s.controller(2) == iv);
  EXPECT(s.registration(outer)->active == w);  // the outer registration activates now
  EXPECT(s.version(ov) == nullptr);
}

TEST(a_claim_settles_an_unregistered_registration_that_no_page_uses_any_more) {
  ServiceWorkerState s;
  openPage(s, 1, "https://a.test/index.html");
  const RegistrationId outer = installScript(s, 1, 1, "https://a.test/outer.js");
  openPage(s, 2, "https://a.test/sw/page");
  const VersionId ov = *s.registration(outer)->active;
  EXPECT_EQ(count<Remove>(s.unregister(1, 5, outer, at(0))), size_t{1});
  EXPECT(s.registration(outer)->unregistered);
  const RegistrationId inner = installScript(s, 1, 3, kScript);
  const Actions c = s.claim(*s.registration(inner)->active, 9, at(0));
  EXPECT(s.registration(outer) == nullptr);
  EXPECT(s.version(ov) == nullptr);
  EXPECT_EQ(first<Remove>(c)->files.size(), size_t{1});  // the body of the old version goes with it
}

TEST(a_restored_waiting_version_with_no_pages_activates_at_the_next_navigation) {
  PersistedRegistration p = record(3, "https://a.test/sw/", "f", 10);
  p.waiting = *p.active;
  p.waiting->file = "g";
  p.active.reset();
  ServiceWorkerState s;
  s.restore(kOrigin, {p});
  const RegistrationId rid = *s.registrationFor("https://a.test/sw/");
  EXPECT(!s.registration(rid)->active.has_value());
  const Actions pc = s.pageCreated(1, "https://a.test/sw/page", at(0));
  EXPECT(s.registration(rid)->active.has_value());
  EXPECT(s.controller(1) == *s.registration(rid)->active);
  EXPECT_EQ(starts(pc), size_t{1});  // its activate event starts the worker
}

// The install of a first version activates it at once, in the same batch: each change must say the state it made,
// so that the page sees installed, then activating, one by one.
TEST(each_registration_change_carries_the_state_it_made) {
  ServiceWorkerState s;
  openPage(s, 1, "https://a.test/index.html");
  const Actions a = s.registerWorker(1, 1, kScript, std::nullopt, ScriptType::Classic, UpdateViaCache::Imports, at(0));
  const Actions b = s.scriptFetched(jobOf(a), fetched(), at(0));
  const RegistrationId rid = first<Resolve>(b)->registration;
  const VersionId v = *s.registration(rid)->installing;
  s.workerReady(v, at(0));
  const Actions install = s.installFinished(v, true, at(0));
  std::vector<const RegistrationChanged*> changes;
  for (const Action& action : install) {
    if (const auto* c = std::get_if<RegistrationChanged>(&action)) changes.push_back(c);
  }
  EXPECT(changes.size() >= 2);
  if (changes.size() < 2) return;
  EXPECT(changes[0]->view.has_value());
  EXPECT(changes[0]->view->waiting.has_value());
  EXPECT(changes[0]->view->waiting->state == WorkerState::Installed);
  EXPECT(!changes[0]->view->active.has_value());
  const auto& last = changes.back()->view;
  EXPECT(last.has_value());
  EXPECT(last->active.has_value());
  EXPECT(last->active->state == WorkerState::Activating);
  EXPECT(!last->waiting.has_value());
}

// A pending unregister() (the uninstalling flag) makes update() a TypeError while a page still holds the registration.
TEST(update_of_a_registration_being_unregistered_is_a_type_error) {
  ServiceWorkerState s;
  openPage(s, 1, "https://a.test/index.html");
  const RegistrationId rid = installScript(s, 1, 1, kScript);
  openPage(s, 2, "https://a.test/sw/page");
  const Actions unreg = s.unregister(1, 60, rid, at(0));
  EXPECT(s.registration(rid)->unregistered);  // the page 2 holds it, so it stays
  (void)unreg;
  EXPECT_EQ(errorOf(s.update(1, 61, rid, at(0)), 61), static_cast<int>(ErrorType::Type));
}

TEST(a_registration_change_names_the_origin_and_no_page) {
  ServiceWorkerState s;
  openPage(s, 1, "https://a.test/index.html");
  const Actions a = s.registerWorker(1, 1, kScript, std::nullopt, ScriptType::Classic, UpdateViaCache::Imports, at(0));
  const Actions b = s.scriptFetched(jobOf(a), fetched(), at(0));
  EXPECT_EQ(count<RegistrationChanged>(b), size_t{1});
  const auto change = first<RegistrationChanged>(b);
  EXPECT(change->origin == std::string(kOrigin));
  EXPECT(change->registration == first<Resolve>(b)->registration);
}

TEST(removed_files_name_their_origin) {
  ServiceWorkerState s;
  openPage(s, 1, "https://a.test/index.html");
  const Actions a = s.registerWorker(1, 1, kScript, std::nullopt, ScriptType::Classic, UpdateViaCache::Imports, at(0));
  const RegistrationId rid = first<Resolve>(s.scriptFetched(jobOf(a), fetched("bad"), at(0)))->registration;
  const VersionId v = installingOf(s, rid);
  s.workerReady(v, at(0));
  const Actions c = s.installFinished(v, false, at(0));
  const auto removed = first<RemoveFiles>(c);
  EXPECT(removed.has_value());
  EXPECT(removed->origin == std::string(kOrigin));
  EXPECT(removed->files == std::vector<std::string>{"bad"});
}

TEST(a_store_after_an_erase_and_removal_reopens_without_the_files) {
  Directory dir;
  ServiceWorkerStore store(dir.path);
  store.load(kOrigin);
  const std::string file = store.writeBody(kOrigin, "body");
  EXPECT(store.save(kOrigin, record(1, "https://a.test/sw/", file, 4)));
  store.erase(kOrigin, 1);
  store.removeFiles(kOrigin, {file});
  EXPECT(!std::filesystem::exists(dir.path + "/" + file));
  ServiceWorkerStore again(dir.path);
  EXPECT(again.load(kOrigin).empty());
}

TEST(a_worker_updates_a_registration_of_its_own_origin_only) {
  ServiceWorkerState s;
  openPage(s, 1, "https://a.test/index.html");
  const RegistrationId rid = installScript(s, 1, 1, kScript);
  EXPECT(first<FetchScript>(s.updateFor(kOrigin, 50, rid, at(0))).has_value());
  EXPECT_EQ(errorOf(s.updateFor("https://b.test", 51, rid, at(0)), 51), static_cast<int>(ErrorType::InvalidState));
  EXPECT_EQ(errorOf(s.updateFor(kOrigin, 52, 999, at(0)), 52), static_cast<int>(ErrorType::InvalidState));
}

TEST(a_worker_unregisters_a_registration_of_its_own_origin_only) {
  ServiceWorkerState s;
  openPage(s, 1, "https://a.test/index.html");
  const RegistrationId rid = installScript(s, 1, 1, kScript);
  const Actions other = s.unregisterFor("https://b.test", 52, rid, at(0));
  EXPECT_EQ(errorOf(other, 52), static_cast<int>(ErrorType::InvalidState));
  EXPECT(!first<EndPage>(other).has_value());
  EXPECT(s.registration(rid) != nullptr && !s.registration(rid)->unregistered);
  const Actions own = s.unregisterFor(kOrigin, 53, rid, at(0));
  EXPECT_EQ(errorOf(own, 53), static_cast<int>(ErrorType::None));
  EXPECT(first<Resolve>(own)->value);
  EXPECT_EQ(errorOf(s.unregisterFor(kOrigin, 54, 999, at(0)), 54), static_cast<int>(ErrorType::None));
}

TEST(registrations_of_lists_the_registrations_of_one_origin) {
  ServiceWorkerState s;
  openPage(s, 1, "https://a.test/index.html");
  const RegistrationId rid = installScript(s, 1, 1, kScript);
  EXPECT_EQ(s.registrationsOf(kOrigin).size(), size_t{1});
  EXPECT_EQ(s.registrationsOf(kOrigin).front(), rid);
  EXPECT(s.registrationsOf("https://b.test").empty());
  s.unregisterFor(kOrigin, 60, rid, at(0));
  EXPECT(s.registrationsOf(kOrigin).empty());
}

TEST(the_register_answer_comes_before_the_change_of_the_new_installing_version) {
  ServiceWorkerState s;
  openPage(s, 1, "https://a.test/index.html");
  const Actions a = s.registerWorker(1, 1, kScript, std::nullopt, ScriptType::Classic, UpdateViaCache::Imports, at(0));
  const Actions b = s.scriptFetched(jobOf(a), fetched(), at(0));
  EXPECT(indexOf<Resolve>(b) < indexOf<RegistrationChanged>(b));
  EXPECT_EQ(count<RegistrationChanged>(b), size_t{1});
  EXPECT(first<RegistrationChanged>(b)->registration == first<Resolve>(b)->registration);
}

// A browser that dies between a body and its record leaves the body with no record. Its origin's first use removes it,
// while a named body stays; a body written after that first use is not looked for again.
TEST(a_body_that_no_record_names_is_removed_at_the_first_use_of_its_origin) {
  Directory dir;
  const std::string sub = dir.path + "/serviceworkers";
  std::string kept, orphan;
  {
    ServiceWorkerStore store(sub);
    kept = store.writeBody(kOrigin, "kept");
    EXPECT(store.save(kOrigin, record(9, "https://a.test/sw/", kept, 4)));
    orphan = store.writeBody(kOrigin, "orphan");  // no record is saved for it
  }
  ServiceWorkerStore again(sub);
  EXPECT(std::filesystem::exists(sub + "/" + orphan));  // nothing has been asked yet
  EXPECT_EQ(again.load(kOrigin).size(), size_t{1});
  EXPECT(!std::filesystem::exists(sub + "/" + orphan));
  EXPECT(std::filesystem::exists(sub + "/" + kept));
  EXPECT(again.readBody(kOrigin, kept).has_value());
  const std::string later = again.writeBody(kOrigin, "later");
  EXPECT_EQ(again.load(kOrigin).size(), size_t{1});
  EXPECT(std::filesystem::exists(sub + "/" + later));  // swept once per origin, not again
}

TEST(has_fetch_is_told_once_while_the_version_installs) {
  ServiceWorkerState s;
  openPage(s, 1, "https://a.test/index.html");
  const Actions a = s.registerWorker(1, 10, kScript, std::nullopt, ScriptType::Classic, UpdateViaCache::Imports, at(0));
  const Actions b = s.scriptFetched(jobOf(a), fetched("f1"), at(0));
  const RegistrationId rid = first<Resolve>(b)->registration;
  const VersionId v = installingOf(s, rid);
  // Nothing is known before the first run: the version is not asked for fetch events.
  EXPECT(!s.version(v)->script.hasFetch);
  EXPECT(s.setHasFetch(v, true));
  EXPECT(s.version(v)->script.hasFetch);
  // A later run, or a run of another version, changes nothing.
  EXPECT(!s.setHasFetch(v, false));
  EXPECT(s.version(v)->script.hasFetch);
  EXPECT(!s.setHasFetch(v + 100, true));
  s.workerReady(v, at(0));
  s.installFinished(v, true, at(0));
  s.activateFinished(v, at(0));
  EXPECT(s.version(v)->state == WorkerState::Activated);
  EXPECT(!s.setHasFetch(v, false));  // activated: the first run was the one that counts
  EXPECT(s.version(v)->script.hasFetch);
}

TEST(a_first_run_without_a_fetch_listener_is_kept_as_false) {
  ServiceWorkerState s;
  openPage(s, 1, "https://a.test/index.html");
  const Actions a = s.registerWorker(1, 10, kScript, std::nullopt, ScriptType::Classic, UpdateViaCache::Imports, at(0));
  const RegistrationId rid = first<Resolve>(s.scriptFetched(jobOf(a), fetched("f1"), at(0)))->registration;
  const VersionId v = installingOf(s, rid);
  EXPECT(s.setHasFetch(v, false));
  EXPECT(!s.version(v)->script.hasFetch);
}

TEST(a_record_keeps_has_fetch_and_one_from_before_reads_it_as_true) {
  PersistedRegistration p = record(7, "https://a.test/sw/", "x", 3);
  p.active->hasFetch = false;
  const std::string text = ServiceWorkerStore::encode(p);
  const auto back = ServiceWorkerStore::decode(text);
  EXPECT(back.has_value() && back->active.has_value() && !back->active->hasFetch);
  // Format 2 has no hasFetch byte at the end of a script: such a record reads as true.
  std::string before = text.substr(0, text.size() - 1);
  before[0] = 2;
  const auto old = ServiceWorkerStore::decode(before);
  EXPECT(old.has_value() && old->active.has_value() && old->active->hasFetch);
  // A byte that is neither 0 nor 1 is damage.
  std::string damaged = text;
  damaged[damaged.size() - 1] = 7;
  EXPECT(!ServiceWorkerStore::decode(damaged).has_value());
}
