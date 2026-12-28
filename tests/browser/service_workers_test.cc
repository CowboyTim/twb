// The service workers of a session, with a host that records what it is asked to do. No processes.

#include <algorithm>
#include <cstdint>
#include <map>
#include <optional>
#include <string>
#include <utility>
#include <variant>
#include <vector>

#include "browser/service_workers.h"
#include "ipc/serialize.h"
#include "test.h"

using namespace twb;
using namespace twb::browser;

namespace {

constexpr int64_t kSteady0 = 1'000;
constexpr int64_t kWall0 = 1'700'000'000'000;
constexpr const char* kScript = "https://a.test/sw/worker.js";
constexpr const char* kRootScript = "https://a.test/worker.js";
constexpr const char* kPage = "https://a.test/index.html";
constexpr const char* kOrigin = "https://a.test";

// The time d milliseconds after the start.
Time at(int64_t d) { return Time{kSteady0 + d, kWall0 + kSteady0 + d}; }

struct DocMessage {
  uint32_t process = 0;
  uint32_t document = 0;
  ipc::BrowserToRenderer message;
};

class FakeHost : public ServiceWorkers::Host {
 public:
  struct Fetch {
    JobId job = 0;
    std::string origin, url;
    ScriptType type = ScriptType::Classic;
    RegistrationId registration = 0;
    bool bypassCache = false;
    bool bypassCacheForImports = false;
  };
  struct Start {
    VersionId version = 0;
    std::string url, mimeType;
    std::vector<std::string> imports;
  };
  std::vector<Fetch> fetches;
  std::vector<Start> started;
  std::vector<VersionId> ended;
  std::vector<DocMessage> toDocs;
  std::vector<DocMessage> toProcs;  // the document is not used
  std::vector<std::pair<VersionId, ipc::BrowserToRenderer>> toWorkers;
  std::vector<std::pair<uint32_t, std::vector<uint32_t>>> held, dropped;
  std::map<std::pair<uint32_t, uint32_t>, std::pair<bool, bool>> visibility;  // visible, focused
  bool mayHave = true;
  bool holdOk = true;
  // For a test where the host calls back while it starts a worker.
  ServiceWorkers* calls = nullptr;
  Time now{};
  bool callBackInStart = false;
  bool inStart = false;
  bool installWhileStarting = false;

  void fetchScript(JobId job, const std::string& origin, const std::string& url, ScriptType type, RegistrationId registration,
                   bool bypassCache, bool bypassCacheForImports) override {
    fetches.push_back({job, origin, url, type, registration, bypassCache, bypassCacheForImports});
  }
  void startWorker(VersionId version, ipc::StartServiceWorker m, std::vector<ipc::StoredImport> imports) override {
    Start s;
    s.version = version;
    s.url = m.url;
    s.mimeType = m.mimeType;
    for (const ipc::StoredImport& i : imports) s.imports.push_back(i.url);
    started.push_back(std::move(s));
    if (callBackInStart && calls) {
      inStart = true;
      calls->serviceWorkerReady(version, now);
      inStart = false;
    }
  }
  void endWorker(VersionId version) override { ended.push_back(version); }
  void toDocument(uint32_t process, uint32_t document, ipc::BrowserToRenderer message) override {
    toDocs.push_back({process, document, std::move(message)});
  }
  void toProcess(uint32_t process, ipc::BrowserToRenderer message) override {
    toProcs.push_back({process, 0, std::move(message)});
  }
  void toWorker(VersionId version, ipc::BrowserToRenderer message) override {
    if (inStart && std::holds_alternative<ipc::ServiceWorkerEvent>(message)) installWhileStarting = true;
    toWorkers.emplace_back(version, std::move(message));
  }
  uint32_t processOf(VersionId version) override { return 500 + version; }
  bool mayHaveWorkers(uint32_t, uint32_t, const std::string&) override { return mayHave; }
  void clientState(uint32_t process, uint32_t document, bool& isVisible, bool& isFocused) override {
    const auto it = visibility.find({process, document});
    isVisible = it != visibility.end() && it->second.first;
    isFocused = it != visibility.end() && it->second.second;
  }
  bool holdPorts(uint32_t process, const std::vector<uint32_t>& ports) override {
    held.emplace_back(process, ports);
    return holdOk;
  }
  std::vector<ipc::PortId> passPorts(uint32_t, const std::vector<uint32_t>& ports, uint32_t) override { return ports; }
  void dropPorts(uint32_t process, const std::vector<uint32_t>& ports) override { dropped.emplace_back(process, ports); }
};

// Whether a string is an RFC 4122 version 4 UUID in lower case.
bool isUuid(const std::string& s) {
  if (s.size() != 36) return false;
  for (size_t i = 0; i < s.size(); ++i) {
    if (i == 8 || i == 13 || i == 18 || i == 23) {
      if (s[i] != '-') return false;
    } else if (!((s[i] >= '0' && s[i] <= '9') || (s[i] >= 'a' && s[i] <= 'f'))) {
      return false;
    }
  }
  return s[14] == '4' && (s[19] == '8' || s[19] == '9' || s[19] == 'a' || s[19] == 'b');
}

std::vector<uint8_t> rawOf(const ipc::Bytes& bytes) {
  const auto raw = bytes.take(ipc::kMaxServiceWorkerList);
  return raw ? std::vector<uint8_t>(raw->begin(), raw->end()) : std::vector<uint8_t>{};
}

std::vector<ipc::RegistrationInfo> decodeList(const ipc::Bytes& bytes) {
  return ipc::decode<std::vector<ipc::RegistrationInfo>>(rawOf(bytes)).value_or(std::vector<ipc::RegistrationInfo>{});
}

std::vector<ipc::ClientInfo> decodeClients(const ipc::Bytes& bytes) {
  return ipc::decode<std::vector<ipc::ClientInfo>>(rawOf(bytes)).value_or(std::vector<ipc::ClientInfo>{});
}

// The answer to a request of a document, or of a worker, if it came.
const ipc::ServiceWorkerAnswer* answerIn(const std::vector<DocMessage>& msgs, uint32_t process, uint32_t document,
                                         uint32_t request) {
  for (const DocMessage& d : msgs) {
    const auto* a = std::get_if<ipc::ServiceWorkerAnswer>(&d.message);
    if (d.process == process && d.document == document && a && a->request == request) return a;
  }
  return nullptr;
}

const ipc::ServiceWorkerAnswer* answerToWorker(const FakeHost& h, VersionId version, uint32_t request) {
  for (const auto& [v, m] : h.toWorkers) {
    const auto* a = std::get_if<ipc::ServiceWorkerAnswer>(&m);
    if (v == version && a && a->request == request) return a;
  }
  return nullptr;
}

const ipc::ClientsFound* clientsFoundTo(const FakeHost& h, VersionId version, uint32_t request) {
  for (const auto& [v, m] : h.toWorkers) {
    const auto* f = std::get_if<ipc::ClientsFound>(&m);
    if (v == version && f && f->request == request) return f;
  }
  return nullptr;
}

// The ClientAdded of a document, if it came.
std::optional<ipc::ClientAdded> addedTo(const FakeHost& h, uint32_t process, uint32_t document) {
  for (const DocMessage& d : h.toDocs) {
    const auto* a = std::get_if<ipc::ClientAdded>(&d.message);
    if (d.process == process && d.document == document && a) return *a;
  }
  return std::nullopt;
}

// The id of the event of a kind that a worker was sent, if one was.
std::optional<uint32_t> eventOf(const FakeHost& h, VersionId version, ipc::ServiceWorkerEventKind kind) {
  std::optional<uint32_t> id;
  for (const auto& [v, m] : h.toWorkers) {
    const auto* e = std::get_if<ipc::ServiceWorkerEvent>(&m);
    if (v == version && e && e->kind == kind) id = e->event;
  }
  return id;
}

size_t countWorkerEvents(const FakeHost& h, VersionId version) {
  size_t n = 0;
  for (const auto& [v, m] : h.toWorkers) n += v == version && std::holds_alternative<ipc::ServiceWorkerEvent>(m);
  return n;
}

size_t countRegistrationChanged(const std::vector<DocMessage>& msgs, uint32_t process) {
  size_t n = 0;
  for (const DocMessage& d : msgs) n += d.process == process && std::holds_alternative<ipc::RegistrationChanged>(d.message);
  return n;
}

// A script body kept by the store, as the Host would answer a fetch with.
ScriptResponse fetchedBody(ServiceWorkers& sw, const std::string& body, const std::string& mime = "text/javascript") {
  ScriptResponse r;
  r.ok = true;
  r.mimeType = mime;
  r.file = sw.storeBody(kOrigin, body);
  r.bytes = body.size();
  return r;
}

// Registers `script` from a document, and runs its fetch, install and activation. The registration comes from the
// answer to `request`.
struct Installed {
  RegistrationId registration = 0;
  VersionId version = 0;
};
Installed installWorker(ServiceWorkers& sw, FakeHost& h, uint32_t process, uint32_t document, uint32_t request, Time now,
                        const char* script = kScript) {
  ipc::RegisterServiceWorker m;
  m.document = document;
  m.request = request;
  m.url = script;
  sw.registerWorker(process, document, m, now);
  sw.fetched(h.fetches.back().job, fetchedBody(sw, "body" + std::to_string(request)), now);
  const VersionId version = h.started.back().version;
  sw.serviceWorkerReady(version, now);
  sw.serviceWorkerEventDone(version, ipc::ServiceWorkerEventDone{*eventOf(h, version, ipc::ServiceWorkerEventKind::Install), true}, now);
  sw.serviceWorkerEventDone(version, ipc::ServiceWorkerEventDone{*eventOf(h, version, ipc::ServiceWorkerEventKind::Activate), true}, now);
  Installed out;
  out.version = version;
  if (const auto* a = answerIn(h.toDocs, process, document, request); a && !decodeList(a->registrations).empty()) {
    out.registration = decodeList(a->registrations).front().id;
  }
  return out;
}

}  // namespace

TEST(add_client_answers_with_a_uuid_and_no_controller) {
  FakeHost h;
  ServiceWorkers sw(h, "");
  EXPECT(sw.addClient(1, 1, ipc::AddServiceClient{1, kPage, false}, at(0)));
  const auto added = addedTo(h, 1, 1);
  EXPECT(added.has_value());
  EXPECT(isUuid(added->id));
  EXPECT(added->controller.empty());
}

TEST(a_second_client_gets_another_uuid) {
  FakeHost h;
  ServiceWorkers sw(h, "");
  EXPECT(sw.addClient(1, 1, ipc::AddServiceClient{1, kPage, false}, at(0)));
  EXPECT(sw.addClient(1, 2, ipc::AddServiceClient{2, kPage, true}, at(0)));
  const auto first = addedTo(h, 1, 1);
  const auto second = addedTo(h, 1, 2);
  EXPECT(first.has_value() && second.has_value());
  EXPECT(isUuid(second->id));
  EXPECT(first->id != second->id);
}

// Document numbers are unique only inside a process: the same number in two processes is two clients.
TEST(the_same_document_number_in_two_processes_is_two_clients) {
  FakeHost h;
  ServiceWorkers sw(h, "");
  EXPECT(sw.addClient(1, 1, ipc::AddServiceClient{1, kPage, false}, at(0)));
  const Installed in = installWorker(sw, h, 1, 1, 5, at(0), kRootScript);
  EXPECT(in.version != 0);
  EXPECT(sw.addClient(2, 1, ipc::AddServiceClient{1, kPage, false}, at(0)));
  const auto first = addedTo(h, 1, 1);
  const auto second = addedTo(h, 2, 1);
  EXPECT(first.has_value() && second.has_value());
  EXPECT(first->id != second->id);
  EXPECT(first->controller.empty());        // made before the registration was active
  EXPECT_EQ(second->controller.size(), size_t{1});  // made after it: controlled
  EXPECT(sw.removeClient(1, 1, at(0)));
  EXPECT(!sw.removeClient(1, 1, at(0)));    // gone once
  EXPECT(sw.removeClient(2, 1, at(0)));     // the other process's document is still there
}

// RegistrationChanged goes once to each process with a document of the origin, not once per document.
TEST(a_registration_change_is_sent_once_per_process) {
  FakeHost h;
  ServiceWorkers sw(h, "");
  EXPECT(sw.addClient(1, 1, ipc::AddServiceClient{1, kPage, false}, at(0)));
  EXPECT(sw.addClient(1, 2, ipc::AddServiceClient{2, "https://a.test/other.html", false}, at(0)));
  EXPECT(sw.addClient(2, 1, ipc::AddServiceClient{1, kPage, false}, at(0)));
  EXPECT(sw.addClient(3, 1, ipc::AddServiceClient{1, "https://b.test/", false}, at(0)));
  const Installed in = installWorker(sw, h, 1, 1, 5, at(0));
  EXPECT(in.version != 0);
  EXPECT(countRegistrationChanged(h.toProcs, 1) > 0);
  EXPECT_EQ(countRegistrationChanged(h.toProcs, 1), countRegistrationChanged(h.toProcs, 2));
  EXPECT_EQ(countRegistrationChanged(h.toProcs, 3), size_t{0});
  EXPECT_EQ(countRegistrationChanged(h.toProcs, 1) + countRegistrationChanged(h.toProcs, 2), h.toProcs.size());
  size_t perDocument = 0;
  for (const DocMessage& d : h.toDocs) perDocument += std::holds_alternative<ipc::RegistrationChanged>(d.message);
  EXPECT_EQ(perDocument, size_t{0});
  size_t toWorker = 0;
  for (const auto& [v, m] : h.toWorkers) toWorker += v == in.version && std::holds_alternative<ipc::RegistrationChanged>(m);
  EXPECT(toWorker > 0);
}

// An unregistered registration that a page still uses is not announced as gone at once: the unregister job sends nothing.
TEST(unregister_sends_no_change_while_a_page_still_uses_it) {
  FakeHost h;
  ServiceWorkers sw(h, "");
  EXPECT(sw.addClient(1, 1, ipc::AddServiceClient{1, kRootScript, false}, at(0)));
  const Installed in = installWorker(sw, h, 1, 1, 5, at(0), kRootScript);
  EXPECT(sw.addClient(1, 2, ipc::AddServiceClient{2, kPage, false}, at(0)));  // controlled
  const size_t before = h.toProcs.size();
  EXPECT(sw.unregister(1, 2, ipc::Unregister{2, 10, in.registration}, at(0)));
  EXPECT(answerIn(h.toDocs, 1, 2, 10) != nullptr);
  EXPECT_EQ(h.toProcs.size(), before);
  // A new call does not list it: unregistered registrations are not returned, only kept by the pages that hold them.
  ipc::GetRegistrations get;
  get.request = 11;
  EXPECT(sw.getRegistrations(1, 2, get, at(0)));
  const auto* all = answerIn(h.toDocs, 1, 2, 11);
  EXPECT(all != nullptr && decodeList(all->registrations).empty());
}

TEST(a_call_from_a_document_without_a_client_is_refused) {
  FakeHost h;
  ServiceWorkers sw(h, "");
  ipc::RegisterServiceWorker m;
  m.document = 7;
  m.request = 1;
  m.url = kScript;
  EXPECT(!sw.registerWorker(1, 7, m, at(0)));
  EXPECT(!sw.removeClient(1, 7, at(0)));
  EXPECT(!sw.waitForReady(1, 7, ipc::WaitForReady{7, 2}, at(0)));
  EXPECT(h.fetches.empty());
}

// Number 0 is the top page of a renderer process: a document like any other, keyed by its process.
TEST(a_top_page_with_number_zero_adds_registers_and_removes_a_client) {
  FakeHost h;
  ServiceWorkers sw(h, "");
  EXPECT(sw.addClient(1, 0, ipc::AddServiceClient{0, kPage, false}, at(0)));
  EXPECT(!sw.addClient(1, 0, ipc::AddServiceClient{0, kPage, false}, at(0)));  // already a client
  const Installed in = installWorker(sw, h, 1, 0, 5, at(0));
  EXPECT(in.registration != 0);
  EXPECT(answerIn(h.toDocs, 1, 0, 5) != nullptr);
  EXPECT(answerIn(h.toDocs, 1, 0, 5)->error == ipc::ServiceWorkerError::None);
  EXPECT(sw.removeClient(1, 0, at(0)));
  EXPECT(!sw.removeClient(1, 0, at(0)));
}

// The same number in two processes is two documents, and a number 0 one is not the other process's.
TEST(number_zero_in_two_processes_is_two_documents) {
  FakeHost h;
  ServiceWorkers sw(h, "");
  EXPECT(sw.addClient(1, 0, ipc::AddServiceClient{0, kPage, false}, at(0)));
  EXPECT(sw.addClient(2, 0, ipc::AddServiceClient{0, kPage, false}, at(0)));
  EXPECT(sw.removeClient(2, 0, at(0)));
  EXPECT(sw.removeClient(1, 0, at(0)));
}

// A page with number 0 receives what its worker posts to its client, and its own posts reach the worker.
TEST(number_zero_gets_and_sends_messages_both_ways) {
  FakeHost h;
  ServiceWorkers sw(h, "");
  sw.addClient(1, 0, ipc::AddServiceClient{0, kPage, false}, at(0));
  const Installed in = installWorker(sw, h, 1, 0, 5, at(0));
  std::string client;
  for (const DocMessage& d : h.toDocs) {
    if (const auto* added = std::get_if<ipc::ClientAdded>(&d.message); added && d.process == 1 && d.document == 0) {
      client = added->id;
    }
  }
  EXPECT(!client.empty());

  ipc::PostToServiceWorker post;
  post.document = 0;
  post.worker = in.version;
  post.message = ipc::Bytes::of("to the worker");
  EXPECT(sw.postToServiceWorker(1, 0, std::move(post), at(0)));
  const auto* event = std::get_if<ipc::ServiceWorkerEvent>(&h.toWorkers.back().second);
  EXPECT(event != nullptr);
  EXPECT_EQ(event->client.size(), size_t{1});

  ipc::PostToClient reply;
  reply.client = client;
  reply.message = ipc::Bytes::of("to the page");
  EXPECT(sw.postToClient(in.version, std::move(reply), at(0)));
  bool arrived = false;
  for (const DocMessage& d : h.toDocs) {
    const auto* from = std::get_if<ipc::MessageFromServiceWorker>(&d.message);
    arrived = arrived || (from && d.process == 1 && d.document == 0);
  }
  EXPECT(arrived);
}

// When a process ends, its number 0 page goes with it, and the number is free for a new page.
TEST(number_zero_is_removed_when_its_process_is_gone) {
  FakeHost h;
  ServiceWorkers sw(h, "");
  sw.addClient(1, 0, ipc::AddServiceClient{0, kPage, false}, at(0));
  sw.processGone(1, at(0));
  EXPECT(!sw.removeClient(1, 0, at(0)));
  EXPECT(sw.addClient(1, 0, ipc::AddServiceClient{0, kPage, false}, at(0)));
  EXPECT(sw.removeClient(1, 0, at(0)));
}

// A worker is not a document: its calls come by version. With the page of number 0 gone, its calls still answer the
// worker, and the page's own calls are refused.
TEST(a_worker_is_not_the_page_with_number_zero) {
  FakeHost h;
  ServiceWorkers sw(h, "");
  sw.addClient(1, 0, ipc::AddServiceClient{0, kPage, false}, at(0));
  const Installed in = installWorker(sw, h, 1, 0, 5, at(0));
  EXPECT(sw.removeClient(1, 0, at(0)));
  EXPECT(sw.updateRegistration(in.version, ipc::UpdateRegistration{0, 9, in.registration}, at(0)));
  ScriptResponse same = fetchedBody(sw, "body5");
  same.sameAsNewest = true;
  sw.fetched(h.fetches.back().job, same, at(0));
  EXPECT(answerToWorker(h, in.version, 9) != nullptr);
  EXPECT(!sw.updateRegistration(1, 0, ipc::UpdateRegistration{0, 10, in.registration}, at(0)));
}

TEST(a_registration_is_fetched_started_and_activated) {
  FakeHost h;
  ServiceWorkers sw(h, "");
  sw.addClient(1, 1, ipc::AddServiceClient{1, kPage, false}, at(0));
  const Installed in = installWorker(sw, h, 1, 1, 5, at(0));
  EXPECT(in.registration != 0);
  EXPECT_EQ(h.fetches.size(), size_t{1});
  EXPECT_EQ(h.fetches.front().origin, std::string(kOrigin));
  EXPECT_EQ(h.started.size(), size_t{1});
  EXPECT(answerIn(h.toDocs, 1, 1, 5)->error == ipc::ServiceWorkerError::None);
  ipc::GetRegistrations get;
  get.request = 6;
  sw.getRegistrations(1, 1, get, at(0));
  const auto* all = answerIn(h.toDocs, 1, 1, 6);
  const auto list = decodeList(all->registrations);
  EXPECT_EQ(list.size(), size_t{1});
  EXPECT_EQ(list.front().active.size(), size_t{1});
  EXPECT(list.front().active.front().stage == ipc::ServiceWorkerStage::Activated);
}

TEST(update_and_unregister_are_answered_to_the_document) {
  FakeHost h;
  ServiceWorkers sw(h, "");
  sw.addClient(1, 1, ipc::AddServiceClient{1, kPage, false}, at(0));
  const Installed in = installWorker(sw, h, 1, 1, 5, at(0));
  EXPECT(sw.updateRegistration(1, 1, ipc::UpdateRegistration{1, 9, in.registration}, at(0)));
  EXPECT_EQ(h.fetches.size(), size_t{2});
  ScriptResponse same = fetchedBody(sw, "body5");
  same.sameAsNewest = true;
  sw.fetched(h.fetches.back().job, same, at(0));
  const auto* updated = answerIn(h.toDocs, 1, 1, 9);
  EXPECT(updated != nullptr);
  EXPECT(updated->error == ipc::ServiceWorkerError::None);
  EXPECT_EQ(decodeList(updated->registrations).size(), size_t{1});
  EXPECT(sw.unregister(1, 1, ipc::Unregister{1, 10, in.registration}, at(0)));
  const auto* gone = answerIn(h.toDocs, 1, 1, 10);
  EXPECT(gone != nullptr);
  EXPECT(gone->value);
}

TEST(clear_of_an_origin_ends_its_workers_and_forgets_them) {
  FakeHost h;
  ServiceWorkers sw(h, "");
  sw.addClient(1, 1, ipc::AddServiceClient{1, kPage, false}, at(0));
  const Installed in = installWorker(sw, h, 1, 1, 5, at(0));
  sw.clear(kOrigin, at(10));
  EXPECT(std::find(h.ended.begin(), h.ended.end(), in.version) != h.ended.end());
  ipc::GetRegistrations get;
  get.request = 6;
  sw.getRegistrations(1, 1, get, at(10));
  EXPECT(decodeList(answerIn(h.toDocs, 1, 1, 6)->registrations).empty());
}

TEST(clear_all_ends_every_worker_and_forgets_them) {
  FakeHost h;
  ServiceWorkers sw(h, "");
  sw.addClient(1, 1, ipc::AddServiceClient{1, kPage, false}, at(0));
  const Installed in = installWorker(sw, h, 1, 1, 5, at(0));
  sw.clearAll(at(10));
  EXPECT(std::find(h.ended.begin(), h.ended.end(), in.version) != h.ended.end());
  ipc::GetRegistrations get;
  get.request = 6;
  sw.getRegistrations(1, 1, get, at(10));
  EXPECT(decodeList(answerIn(h.toDocs, 1, 1, 6)->registrations).empty());
}

// Two documents of one process, each with request 5: each answer is its document's, and goes to that document only.
TEST(answers_name_the_document_that_asked_even_with_the_same_request_in_one_process) {
  FakeHost h;
  ServiceWorkers sw(h, "");
  sw.addClient(1, 1, ipc::AddServiceClient{1, kPage, false}, at(0));
  sw.addClient(1, 2, ipc::AddServiceClient{2, kPage, false}, at(0));
  ipc::GetRegistrations get;
  get.request = 5;
  EXPECT(sw.getRegistrations(1, 1, get, at(0)));
  EXPECT(sw.getRegistrations(1, 2, get, at(0)));
  size_t answers = 0;
  for (const DocMessage& d : h.toDocs) {
    const auto* a = std::get_if<ipc::ServiceWorkerAnswer>(&d.message);
    if (!a || a->request != 5) continue;
    ++answers;
    EXPECT_EQ(a->document, d.document);
  }
  EXPECT_EQ(answers, size_t{2});
  const auto* first = answerIn(h.toDocs, 1, 1, 5);
  const auto* second = answerIn(h.toDocs, 1, 2, 5);
  EXPECT(first != nullptr);
  EXPECT(second != nullptr);
  if (first) EXPECT_EQ(first->document, 1u);
  if (second) EXPECT_EQ(second->document, 2u);
}

// A refused document (no origin) gets its answer with its own number too.
TEST(a_refused_answer_names_its_document) {
  FakeHost h;
  h.mayHave = false;
  ServiceWorkers sw(h, "");
  sw.addClient(1, 3, ipc::AddServiceClient{3, kPage, false}, at(0));
  ipc::GetRegistrations get;
  get.request = 7;
  EXPECT(sw.getRegistrations(1, 3, get, at(0)));
  const auto* a = answerIn(h.toDocs, 1, 3, 7);
  EXPECT(a != nullptr);
  if (a) EXPECT_EQ(a->document, 3u);
}

TEST(the_timer_after_a_start_is_the_one_of_the_start_limit) {
  FakeHost h;
  ServiceWorkers sw(h, "");
  sw.addClient(1, 1, ipc::AddServiceClient{1, kPage, false}, at(100));
  ipc::RegisterServiceWorker m;
  m.document = 1;
  m.request = 5;
  m.url = kScript;
  sw.registerWorker(1, 1, m, at(100));
  sw.fetched(h.fetches.back().job, fetchedBody(sw, "body"), at(100));
  EXPECT_EQ(h.started.size(), size_t{1});
  EXPECT(sw.nextTimer().has_value());
  EXPECT_EQ(*sw.nextTimer(), at(100).steady + 60'000);
}

// The 200th message waits; the 201st is refused, and its ports are closed. Not an error for the page.
TEST(the_201st_message_waiting_for_a_version_is_refused_with_its_ports) {
  FakeHost h;
  ServiceWorkers sw(h, "");
  sw.addClient(1, 1, ipc::AddServiceClient{1, kPage, false}, at(0));
  ipc::RegisterServiceWorker m;
  m.document = 1;
  m.request = 5;
  m.url = kScript;
  sw.registerWorker(1, 1, m, at(0));
  sw.fetched(h.fetches.back().job, fetchedBody(sw, "body"), at(0));
  const VersionId version = h.started.back().version;  // not ready: the messages wait
  for (int i = 0; i < 200; ++i) {
    ipc::PostToServiceWorker post;
    post.worker = version;
    post.message = ipc::Bytes::of("x");
    EXPECT(sw.postToServiceWorker(1, 1, std::move(post), at(0)));
  }
  EXPECT(h.dropped.empty());
  ipc::PostToServiceWorker extra;
  extra.worker = version;
  extra.message = ipc::Bytes::of("x");
  extra.ports = {77};
  EXPECT(sw.postToServiceWorker(1, 1, std::move(extra), at(0)));
  EXPECT_EQ(h.dropped.size(), size_t{1});
  EXPECT(h.dropped.front().first == 1 && h.dropped.front().second == std::vector<uint32_t>{77});
}

TEST(an_oversize_message_to_a_waiting_version_is_refused) {
  FakeHost h;
  ServiceWorkers sw(h, "");
  sw.addClient(1, 1, ipc::AddServiceClient{1, kPage, false}, at(0));
  ipc::RegisterServiceWorker m;
  m.document = 1;
  m.request = 5;
  m.url = kScript;
  sw.registerWorker(1, 1, m, at(0));
  sw.fetched(h.fetches.back().job, fetchedBody(sw, "body"), at(0));
  const VersionId version = h.started.back().version;  // not ready: the messages wait
  const std::string big(size_t{40} << 20, 'x');
  ipc::PostToServiceWorker post;
  post.worker = version;
  post.message = ipc::Bytes::of(big);
  EXPECT(sw.postToServiceWorker(1, 1, std::move(post), at(0)));
  EXPECT(h.dropped.empty());
  ipc::PostToServiceWorker second;
  second.worker = version;
  second.message = ipc::Bytes::of(big);
  second.ports = {77};
  EXPECT(sw.postToServiceWorker(1, 1, std::move(second), at(0)));  // dropped, and not an error for the page
  EXPECT_EQ(h.dropped.size(), size_t{1});
  EXPECT(h.dropped.front().second == std::vector<uint32_t>{77});
  EXPECT_EQ(countWorkerEvents(h, version), size_t{0});
  ipc::PostToServiceWorker many;
  many.worker = version;
  many.message = ipc::Bytes::of("x");
  many.ports.assign(ipc::kMaxPortsInMessage + 1, 1);
  EXPECT(!sw.postToServiceWorker(1, 1, std::move(many), at(0)));
}

// A message to a version that is gone is dropped, with its ports: that is not an error.
TEST(a_message_to_a_gone_version_drops_its_ports) {
  FakeHost h;
  ServiceWorkers sw(h, "");
  sw.addClient(1, 1, ipc::AddServiceClient{1, kPage, false}, at(0));
  ipc::PostToServiceWorker post;
  post.worker = 4242;
  post.message = ipc::Bytes::of("x");
  post.ports = {5};
  EXPECT(sw.postToServiceWorker(1, 1, std::move(post), at(0)));
  EXPECT_EQ(h.dropped.size(), size_t{1});
  EXPECT(h.dropped.front().second == std::vector<uint32_t>{5});
}

TEST(a_message_to_a_version_of_another_origin_is_refused) {
  FakeHost h;
  ServiceWorkers sw(h, "");
  sw.addClient(1, 1, ipc::AddServiceClient{1, kPage, false}, at(0));
  sw.addClient(1, 3, ipc::AddServiceClient{3, "https://b.test/", false}, at(0));
  const Installed in = installWorker(sw, h, 1, 1, 5, at(0));
  ipc::PostToServiceWorker other;
  other.worker = in.version;
  other.message = ipc::Bytes::of("hello");
  EXPECT(!sw.postToServiceWorker(1, 3, std::move(other), at(0)));
  EXPECT(!eventOf(h, in.version, ipc::ServiceWorkerEventKind::Message).has_value());
  ipc::PostToServiceWorker own;
  own.worker = in.version;
  own.message = ipc::Bytes::of("hello");
  EXPECT(sw.postToServiceWorker(1, 1, std::move(own), at(0)));
  EXPECT(eventOf(h, in.version, ipc::ServiceWorkerEventKind::Message).has_value());
}

// A process whose ports are refused by the Host has broken the contract: the call ends.
TEST(holdPorts_false_ends_the_call) {
  FakeHost h;
  ServiceWorkers sw(h, "");
  sw.addClient(1, 1, ipc::AddServiceClient{1, kPage, false}, at(0));
  const Installed in = installWorker(sw, h, 1, 1, 5, at(0));
  h.holdOk = false;
  ipc::PostToServiceWorker post;
  post.worker = in.version;
  post.message = ipc::Bytes::of("hello");
  post.ports = {9};
  EXPECT(!sw.postToServiceWorker(1, 1, std::move(post), at(0)));
  EXPECT(!eventOf(h, in.version, ipc::ServiceWorkerEventKind::Message).has_value());
}

// The worker's own calls answer the worker; a worker's update comes back to its version's process.
TEST(a_workers_update_answers_its_own_process) {
  FakeHost h;
  ServiceWorkers sw(h, "");
  sw.addClient(1, 1, ipc::AddServiceClient{1, kPage, false}, at(0));
  const Installed in = installWorker(sw, h, 1, 1, 5, at(0));
  EXPECT(sw.updateRegistration(in.version, ipc::UpdateRegistration{0, 9, in.registration}, at(0)));
  EXPECT_EQ(h.fetches.size(), size_t{2});
  ScriptResponse same = fetchedBody(sw, "body5");
  same.sameAsNewest = true;
  sw.fetched(h.fetches.back().job, same, at(0));
  const auto* a = answerToWorker(h, in.version, 9);
  EXPECT(a != nullptr);
  EXPECT(a->error == ipc::ServiceWorkerError::None);
  EXPECT_EQ(decodeList(a->registrations).size(), size_t{1});
  EXPECT(answerIn(h.toDocs, 1, 1, 9) == nullptr);
}

// A worker's message to a worker names the sender as a worker, not a client.
TEST(a_message_from_a_worker_names_the_worker_as_its_source) {
  FakeHost h;
  ServiceWorkers sw(h, "");
  sw.addClient(1, 1, ipc::AddServiceClient{1, kPage, false}, at(0));
  const Installed in = installWorker(sw, h, 1, 1, 5, at(0));
  ipc::PostToServiceWorker post;
  post.worker = in.version;
  post.message = ipc::Bytes::of("from a worker");
  EXPECT(sw.postToServiceWorker(in.version, std::move(post), at(0)));
  const auto* event = std::get_if<ipc::ServiceWorkerEvent>(&h.toWorkers.back().second);
  EXPECT(event != nullptr);
  EXPECT(event->kind == ipc::ServiceWorkerEventKind::Message);
  EXPECT_EQ(event->worker.size(), size_t{1});
  EXPECT(event->client.empty());
}

// findClients: the id finds any client of the origin; without it, the controlled ones, or all with withUncontrolled.
// The focused come first, then the visible, then the rest by age.
TEST(find_clients_filters_and_orders_by_focus_visibility_and_age) {
  FakeHost h;
  ServiceWorkers sw(h, "");
  sw.addClient(1, 1, ipc::AddServiceClient{1, "https://a.test/free.html", false}, at(0));  // uncontrolled, the oldest
  const Installed in = installWorker(sw, h, 1, 1, 5, at(0));
  sw.addClient(1, 2, ipc::AddServiceClient{2, "https://a.test/sw/a.html", false}, at(0));
  sw.addClient(1, 3, ipc::AddServiceClient{3, "https://a.test/sw/b.html", false}, at(0));
  sw.addClient(2, 4, ipc::AddServiceClient{4, "https://a.test/sw/c.html", false}, at(0));
  sw.addClient(3, 5, ipc::AddServiceClient{5, "https://b.test/sw/x.html", false}, at(0));
  h.visibility[{1, 2}] = {true, false};
  h.visibility[{1, 3}] = {true, true};
  const std::string free = addedTo(h, 1, 1)->id;
  const std::string a = addedTo(h, 1, 2)->id;
  const std::string b = addedTo(h, 1, 3)->id;
  const std::string c = addedTo(h, 2, 4)->id;

  ipc::FindClients controlled;
  controlled.request = 7;
  EXPECT(sw.findClients(in.version, controlled, at(0)));
  const auto* found = clientsFoundTo(h, in.version, 7);
  EXPECT(found != nullptr);
  std::vector<std::string> ids;
  for (const ipc::ClientInfo& c1 : decodeClients(found->clients)) ids.push_back(c1.id);
  EXPECT(ids == (std::vector<std::string>{b, a, c}));

  ipc::FindClients all;
  all.request = 8;
  all.withUncontrolled = true;
  EXPECT(sw.findClients(in.version, all, at(0)));
  ids.clear();
  for (const ipc::ClientInfo& c1 : decodeClients(clientsFoundTo(h, in.version, 8)->clients)) ids.push_back(c1.id);
  EXPECT(ids == (std::vector<std::string>{b, a, free, c}));

  ipc::FindClients byId;
  byId.request = 9;
  byId.id = {free};
  EXPECT(sw.findClients(in.version, byId, at(0)));
  ids.clear();
  for (const ipc::ClientInfo& c1 : decodeClients(clientsFoundTo(h, in.version, 9)->clients)) ids.push_back(c1.id);
  EXPECT(ids == std::vector<std::string>{free});
}

// The start message: the mime type is cut to its essence, and the imports come with it.
TEST(mime_type_with_parameters_is_cut_to_the_essence) {
  FakeHost h;
  ServiceWorkers sw(h, "");
  sw.addClient(1, 1, ipc::AddServiceClient{1, kPage, false}, at(0));
  ipc::RegisterServiceWorker m;
  m.document = 1;
  m.request = 5;
  m.url = kScript;
  sw.registerWorker(1, 1, m, at(0));
  sw.fetched(h.fetches.back().job, fetchedBody(sw, "body", "Text/JavaScript; charset=utf-8"), at(0));
  EXPECT_EQ(h.started.size(), size_t{1});
  EXPECT(h.started.front().mimeType == "text/javascript");
}

// A body that the store cannot give back fails the start: the worker is not started.
TEST(a_missing_body_fails_the_start) {
  FakeHost h;
  ServiceWorkers sw(h, "");
  sw.addClient(1, 1, ipc::AddServiceClient{1, kPage, false}, at(0));
  ipc::RegisterServiceWorker m;
  m.document = 1;
  m.request = 5;
  m.url = kScript;
  sw.registerWorker(1, 1, m, at(0));
  ScriptResponse lost;
  lost.ok = true;
  lost.mimeType = "text/javascript";
  lost.file = "no-such-file";
  lost.bytes = 4;
  sw.fetched(h.fetches.back().job, lost, at(0));
  EXPECT(h.started.empty());
  const auto* a = answerIn(h.toDocs, 1, 1, 5);
  EXPECT(a != nullptr && a->error == ipc::ServiceWorkerError::None);
  ipc::GetRegistrations get;
  get.request = 6;
  sw.getRegistrations(1, 1, get, at(0));
  const auto list = decodeList(answerIn(h.toDocs, 1, 1, 6)->registrations);
  EXPECT(list.empty() || (list.front().installing.empty() && list.front().active.empty()));
}

// The Host calls back synchronously in startWorker: its answer is queued, and the install event comes after the
// start call has returned, once, in order.
TEST(a_host_that_calls_back_in_start_sees_the_queue_drained_in_order) {
  FakeHost h;
  ServiceWorkers sw(h, "");
  h.calls = &sw;
  h.callBackInStart = true;
  h.now = at(0);
  sw.addClient(1, 1, ipc::AddServiceClient{1, kPage, false}, at(0));
  ipc::RegisterServiceWorker m;
  m.document = 1;
  m.request = 5;
  m.url = kScript;
  sw.registerWorker(1, 1, m, at(0));
  sw.fetched(h.fetches.back().job, fetchedBody(sw, "body"), at(0));
  EXPECT_EQ(h.started.size(), size_t{1});
  const VersionId version = h.started.front().version;
  EXPECT(!h.installWhileStarting);
  EXPECT_EQ(countWorkerEvents(h, version), size_t{1});
  EXPECT(eventOf(h, version, ipc::ServiceWorkerEventKind::Install).has_value());
}

// keepImport: only while the version installs; a known URL is ignored; over the limits, the install fails.
TEST(keep_import_is_only_for_an_installing_version) {
  FakeHost h;
  ServiceWorkers sw(h, "");
  sw.addClient(1, 1, ipc::AddServiceClient{1, kPage, false}, at(0));
  const Installed in = installWorker(sw, h, 1, 1, 5, at(0));
  ipc::KeepImport k;
  k.url = "https://a.test/sw/imported.js";
  k.source = ipc::Bytes::of("x");
  EXPECT(!sw.keepImport(in.version, std::move(k), at(0)));
}

TEST(keep_import_of_a_known_url_is_ignored) {
  FakeHost h;
  ServiceWorkers sw(h, "");
  sw.addClient(1, 1, ipc::AddServiceClient{1, kPage, false}, at(0));
  ipc::RegisterServiceWorker m;
  m.document = 1;
  m.request = 5;
  m.url = kScript;
  sw.registerWorker(1, 1, m, at(0));
  sw.fetched(h.fetches.back().job, fetchedBody(sw, "body"), at(0));
  const VersionId version = h.started.back().version;
  sw.serviceWorkerReady(version, at(0));
  ipc::KeepImport first;
  first.url = "https://a.test/sw/imported.js";
  first.source = ipc::Bytes::of("one");
  EXPECT(sw.keepImport(version, std::move(first), at(0)));
  ipc::KeepImport again;
  again.url = "https://a.test/sw/imported.js";
  again.source = ipc::Bytes::of("two");
  EXPECT(sw.keepImport(version, std::move(again), at(0)));
}

TEST(a_201st_import_fails_the_install) {
  FakeHost h;
  ServiceWorkers sw(h, "");
  sw.addClient(1, 1, ipc::AddServiceClient{1, kPage, false}, at(0));
  ipc::RegisterServiceWorker m;
  m.document = 1;
  m.request = 5;
  m.url = kScript;
  sw.registerWorker(1, 1, m, at(0));
  sw.fetched(h.fetches.back().job, fetchedBody(sw, "body"), at(0));
  const VersionId version = h.started.back().version;
  sw.serviceWorkerReady(version, at(0));
  for (int i = 0; i < 200; ++i) {
    ipc::KeepImport k;
    k.url = "https://a.test/sw/i" + std::to_string(i) + ".js";
    k.source = ipc::Bytes::of("x");
    EXPECT(sw.keepImport(version, std::move(k), at(0)));
  }
  ipc::KeepImport over;
  over.url = "https://a.test/sw/over.js";
  over.source = ipc::Bytes::of("x");
  EXPECT(sw.keepImport(version, std::move(over), at(0)));  // the call is fine; the install is not
  ipc::GetRegistrations get;
  get.request = 6;
  sw.getRegistrations(1, 1, get, at(0));
  const auto list = decodeList(answerIn(h.toDocs, 1, 1, 6)->registrations);
  EXPECT(list.empty() || (list.front().installing.empty() && list.front().waiting.empty()));
}

// findClients and the other misbehaving calls of a worker end it.
TEST(a_worker_asking_for_too_many_ids_is_misbehaving) {
  FakeHost h;
  ServiceWorkers sw(h, "");
  sw.addClient(1, 1, ipc::AddServiceClient{1, kPage, false}, at(0));
  const Installed in = installWorker(sw, h, 1, 1, 5, at(0));
  ipc::FindClients bad;
  bad.request = 3;
  bad.id = {"a", "b"};
  EXPECT(!sw.findClients(in.version, bad, at(0)));
}

// processGone removes all the documents of one process, and only those.
TEST(process_gone_removes_its_documents_only) {
  FakeHost h;
  ServiceWorkers sw(h, "");
  sw.addClient(1, 1, ipc::AddServiceClient{1, kPage, false}, at(0));
  sw.addClient(2, 1, ipc::AddServiceClient{1, kPage, false}, at(0));
  sw.processGone(1, at(0));
  EXPECT(!sw.removeClient(1, 1, at(0)));
  EXPECT(sw.removeClient(2, 1, at(0)));
}

// A message that waits for a worker which has not started is thrown away when the worker fails, or when the state is
// cleared, or unregistered, or when the page that sent it is gone: its ports are dropped with it, each time.
namespace {
// Registers from page 1, runs the fetch, and posts a message with port 5 to the starting version; it waits there.
VersionId postWaitingForStart(ServiceWorkers& sw, FakeHost& h, uint32_t request) {
  sw.addClient(1, 1, ipc::AddServiceClient{1, kPage, false}, at(0));
  ipc::RegisterServiceWorker m;
  m.document = 1;
  m.request = request;
  m.url = kScript;
  sw.registerWorker(1, 1, m, at(0));
  sw.fetched(h.fetches.back().job, fetchedBody(sw, "body"), at(0));
  const VersionId version = h.started.back().version;
  ipc::PostToServiceWorker post;
  post.document = 1;
  post.worker = version;
  post.message = ipc::Bytes::of("waits");
  post.ports = {5};
  sw.postToServiceWorker(1, 1, std::move(post), at(0));
  return version;
}
}  // namespace

TEST(a_message_waiting_for_a_worker_that_fails_to_start_drops_its_ports) {
  FakeHost h;
  ServiceWorkers sw(h, "");
  const VersionId version = postWaitingForStart(sw, h, 5);
  EXPECT(h.dropped.empty());
  sw.workerGone(version, at(0));
  EXPECT_EQ(h.dropped.size(), size_t{1});
  EXPECT(h.dropped.front().first == 1 && h.dropped.front().second == std::vector<uint32_t>{5});
}

TEST(clear_all_drops_the_ports_of_the_messages_waiting) {
  FakeHost h;
  ServiceWorkers sw(h, "");
  postWaitingForStart(sw, h, 5);
  sw.clearAll(at(0));
  EXPECT_EQ(h.dropped.size(), size_t{1});
  EXPECT(h.dropped.front().second == std::vector<uint32_t>{5});
}

// A registration that is unregistered keeps its installing version while its page uses it, and the message that waits
// for the version is not dropped at once. When the worker then fails, the version goes and the ports go with it.
TEST(unregister_drops_the_ports_of_the_messages_waiting) {
  FakeHost h;
  ServiceWorkers sw(h, "");
  const VersionId version = postWaitingForStart(sw, h, 5);
  sw.unregister(1, 1, ipc::Unregister{1, 6, 1}, at(0));
  EXPECT(h.dropped.empty());
  sw.processGone(1, at(0));
  EXPECT(h.dropped.empty());
  sw.workerGone(version, at(0));
  EXPECT_EQ(h.dropped.size(), size_t{1});
  EXPECT(h.dropped.front().second == std::vector<uint32_t>{5});
}

TEST(a_message_of_a_gone_page_is_dropped_with_its_ports_when_its_worker_fails) {
  FakeHost h;
  ServiceWorkers sw(h, "");
  const VersionId version = postWaitingForStart(sw, h, 5);
  sw.processGone(1, at(0));
  sw.workerGone(version, at(0));
  EXPECT_EQ(h.dropped.size(), size_t{1});
  EXPECT(h.dropped.front().first == 1 && h.dropped.front().second == std::vector<uint32_t>{5});
}

// A worker posts to a client that is gone: the message is dropped, and so are its ports.
TEST(a_worker_posting_to_a_gone_client_drops_the_ports_of_the_message) {
  FakeHost h;
  ServiceWorkers sw(h, "");
  sw.addClient(1, 1, ipc::AddServiceClient{1, kPage, false}, at(0));
  std::string client;
  for (const DocMessage& d : h.toDocs) {
    if (const auto* added = std::get_if<ipc::ClientAdded>(&d.message)) client = added->id;
  }
  const Installed in = installWorker(sw, h, 1, 1, 5, at(0));
  EXPECT(!client.empty());
  sw.removeClient(1, 1, at(0));
  ipc::PostToClient reply;
  reply.client = client;
  reply.message = ipc::Bytes::of("too late");
  reply.ports = {5};
  EXPECT(sw.postToClient(in.version, std::move(reply), at(0)));
  EXPECT_EQ(h.dropped.size(), size_t{1});
  EXPECT(h.dropped.front().second == std::vector<uint32_t>{5});
}
