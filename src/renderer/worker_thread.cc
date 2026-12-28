#include "renderer/worker_thread.h"

#include <pthread.h>

#include <condition_variable>

#include "base/event_loop.h"
#include "base/log.h"
#include "bindings/null_client.h"
#include "bindings/scripts.h"
#include "bindings/worker.h"
#include "layout/layout.h"
#include "renderer/cache_router.h"
#include "renderer/script_fetch.h"
#include "renderer/secure_url.h"
#include "renderer/service_worker_host.h"
#include "renderer/violations.h"
#include "renderer/web_fonts.h"

namespace twb::renderer {

using bindings::Context;
using std::chrono::milliseconds;

namespace {

constexpr int kMaxWorkers = 128;
constexpr size_t kStackSize = size_t{8} << 20;
constexpr size_t kMaxWaitedFor = size_t{256} << 20;  // of a response

// How others reach a worker, for as long as it is there.
struct Control {
  std::mutex mutex;
  std::condition_variable changed;  // for a worker that waits
  bool isStopped = false;
  EventLoop* loop = nullptr;
  js::VM* vm = nullptr;
  // A page has connected to this shared worker. Only for the thread of the worker, which sets it.
  std::function<void(std::shared_ptr<bindings::PortEnd>)> accept;
  // Connections that come before the worker's loop is there; they go in when it is.
  std::vector<std::shared_ptr<bindings::PortEnd>> waitingAccepts;
  // For a service worker: runs a task in its context. Tasks that come before its loop is there wait for it.
  std::function<void(ServiceTask)> runService;
  std::vector<ServiceTask> waitingServiceTasks;

  // Runs it in the worker.
  void post(std::function<void()> task) {
    {
      const std::lock_guard lock(mutex);
      if (loop && !isStopped) return loop->post(std::move(task));
    }
    task = nullptr;  // not while it is locked, as others may hear of the end of what it holds
  }
  void stop() {
    const std::lock_guard lock(mutex);
    isStopped = true;
    if (vm) vm->terminateForGood();
    if (loop) loop->quit();
    changed.notify_all();
  }
};

// A fetch or socket of a worker, by the number that the page has for it. For the thread of the page.
struct Remote {
  uint32_t id = 0;
};

class WorkerClient final : public bindings::NullClient {
 public:
  WorkerClient(EventLoop& loop, std::shared_ptr<Control> control, bindings::WorkerSetup setup, bindings::Poster toOwner, bindings::WorkerHandler owner,
               std::shared_ptr<PageLink> link, std::shared_ptr<BroadcastHub> hub, WorkerDocumentPtr own, WorkerDocumentPtr creator, WorkerSet::Report reportToOwner,
               std::shared_ptr<const ServiceScript> service)
      : loop_(loop), control_(std::move(control)), setup_(std::move(setup)), toOwner_(std::move(toOwner)), owner_(std::move(owner)),
        link_(std::move(link)), hub_(std::move(hub)), own_(std::move(own)), creator_(std::move(creator)), reportToOwner_(std::move(reportToOwner)),
        policies_(setup_.policies), ofOwner_(setup_.ofOwner), service_(std::move(service)),
        webFonts_(nullptr, [this](ipc::StartFetch m) { return fetchFont(std::move(m)); }, [this](const ipc::StartFetch& m) { return mayLoad(csp::Load::Font, m.url, {}); },
                  [this](const std::string& url) {
                    const auto blob = context_ ? context_->blobAt(url) : std::nullopt;
                    return blob ? blob->second : nullptr;
                  },
                  [] {}, [this] { tellFonts(); }) {
    if (hub_) {
      hub_->add(this, [this, c = control_](const std::string& name, const std::string& message) {
        c->post([this, name, message] {
          run([&] { context_->world().broadcast(name, message, context_->origin()); });
        });
      });
    }
    if (service_) {
      serviceSide_ = std::make_unique<ServiceSide>(ServiceSide::Hooks{
          // The message and its ports go to the page as one task: the page numbers the ports and sends the message then.
          .send =
              [this](ipc::RendererToBrowser m, std::vector<std::shared_ptr<bindings::PortEnd>> ends) {
                link_->ask([message = std::make_shared<ipc::RendererToBrowser>(std::move(m)),
                            ends = std::make_shared<std::vector<std::shared_ptr<bindings::PortEnd>>>(std::move(ends))](WorkerServices& page) {
                  page.sendForService(std::move(*message), std::move(*ends));
                });
              },
          .mayLoad = [this](const std::string& url) { return askPage<bool>(false, [url](WorkerServices& page) { return page.mayLoadForService(url); }); },
          .failInstall = [this] { link_->ask([](WorkerServices& page) { page.failInstallForService(); }); }});
      control_->runService = [this](ServiceTask task) { run([&] { task(*context_, *serviceSide_); }); };
    }
    const auto world = std::make_shared<bindings::World>();
    if (setup_.blobs) world->blobs = setup_.blobs;
    Context::Settings settings{.world = world, .isWorker = true, .isShared = setup_.isShared, .isServiceWorker = service_ != nullptr};
    if (setup_.origin != setup_.url.origin()) settings.origin = setup_.origin;
    context_ = std::make_unique<Context>(*this, document_, setup_.url, std::move(settings));
    // There is no document to wait for, so the fonts that are loading are the only thing to wait for.
    context_->readyState = "complete";
    control_->accept = [this](std::shared_ptr<bindings::PortEnd> end) {
      run([&] { bindings::acceptConnection(*context_, std::move(end)); });
    };
  }

  ~WorkerClient() override {
    // The handlers go first, while the js values in them are alive. The context then releases its open caches through the
    // client, which ends the owner after that: what is still open is released exactly once.
    if (cache_) cache_->dropHandlers();
    control_->accept = nullptr;
    control_->runService = nullptr;
    if (hub_) hub_->remove(this);
    for (const auto& [id, f] : fetches_) {
      if (f.remote && !f.isKeptAlive) link_->ask([r = f.remote](WorkerServices& page) { page.cancelForWorker(r->id); });
    }
    for (const auto& [id, s] : sockets_) link_->ask([r = s.remote](WorkerServices& page) { page.closeSocketForWorker(r->id, 1001, ""); });
    for (const auto& [id, r] : fontFetches_) link_->ask([r](WorkerServices& page) { page.cancelForWorker(r->id); });
    context_ = nullptr;
    workers_ = nullptr;
    cache_.reset();
  }

  js::VM& vm() { return context_->vm(); }

  void begin() {
    run([this] {
      // A service worker's copy of its own registration comes before its script, as its events come after it.
      if (service_) context_->serviceWorkerGlobal().start(service_->worker, service_->registration);
      bindings::runWorker(*context_, setup_);
    });
    setup_.source.clear();
  }

  // Everything that happens in the worker goes through here.
  template <typename F>
  void run(F task) {
    if (isOver()) return;
    task();
    if (!isOver()) context_->settle();
  }

  // Tells the one who has started it how it went, unless that one has ended it.
  void tellEnd() {
    if (!isClosed_) return;
    toOwner_([owner = owner_, hasFailed = hasFailed_] { (hasFailed ? owner.onFailed : owner.onEnd)(); });
  }

 private:
  bool isStopped() const {
    const std::lock_guard lock(control_->mutex);
    return control_->isStopped;
  }
  bool isOver() const { return isClosed_ || isStopped(); }

  // ---- Running ----

  void runAfter(milliseconds delay, std::function<void()> task) override {
    loop_.addTimer(delay, [this, task = std::move(task)] { run(task); });
  }
  bindings::Poster poster() override {
    return [this, c = control_](std::function<void()> task) {
      c->post([this, task = std::move(task)] { run(task); });
    };
  }
  void scheduleFrame() override {
    if (std::exchange(isFrameDue_, true)) return;
    runAfter(milliseconds(16), [this] {
      isFrameDue_ = false;
      context_->runFrameCallbacks(context_->now());
    });
  }
  void closeWorker(bool hasFailed) override {
    if (std::exchange(isClosed_, true)) return;
    hasFailed_ = hasFailed;
    loop_.quit();
  }
  void scriptFailed(const bindings::ScriptError& error) override {
    toOwner_([owner = owner_, error] { owner.onError(error); });
  }
  void console(const std::string& level, const std::string& text) override {
    if (!isStopped()) link_->ask([level, text](WorkerServices& page) { page.sayForWorker(level, text); });
  }

  uint32_t startWorker(bindings::WorkerSetup setup, bindings::WorkerHandler handler) override {
    if (!workers_) workers_ = std::make_unique<WorkerSet>(poster(), link_, hub_, [this](const std::vector<csp::Violation>& v) { report(v); });
    setup.creatorHasCaches = hasCaches();
    return workers_->start(std::move(setup), std::move(handler), own_);
  }
  void stopWorker(uint32_t id) override {
    if (workers_) workers_->stop(id);
  }

  // ---- Policies ----

  bindings::PolicySet policies() override { return policies_; }
  bindings::ServiceWorkerClient* serviceWorkerClient() override { return serviceSide_.get(); }

  // ---- Caches ----

  // An opaque worker (data: or a sandbox) has caches whose calls fail. Otherwise they are there in a secure context only.
  bool isOpaqueWorker() const { return setup_.origin == "null"; }
  // A dedicated or nested worker has them if its creator has them. A shared or service worker has them by its own origin,
  // which is that of its page for a blob: script.
  bool hasCaches() override {
    if (!setup_.isShared && !service_) return setup_.creatorHasCaches;
    if (isOpaqueWorker()) return true;
    const auto origin = url::Url::parse(setup_.origin);
    return origin && origin->isHttp() && isSecureUrl(*origin);
  }
  bindings::CacheClient* cacheClient() override {
    if (!hasCaches() || isOpaqueWorker()) return nullptr;
    if (!cache_) {
      // The calls go to the page thread through the link, which does not wait; the router answers on this thread.
      cache_ = std::make_unique<CacheClientOf>([link = link_](std::function<void(CacheRouter&)> task) {
        link->ask([task = std::move(task)](WorkerServices& page) { task(page.cacheRouter()); });
      }, setup_.origin, poster());
    }
    return cache_.get();
  }

  void report(const std::vector<csp::Violation>& violations) {
    if (violations.empty()) return;
    ViolationPlace place{.page = setup_.url.href(false), .status = setup_.url.isHttp() ? 200 : 0};
    place.setScript(context_.get());
    for (const csp::Violation& v : violations) {
      console("error", violationText(v));
      context_->post([this, v, place] { context_->dispatch(*violationEvent(*context_, v, place), context_->window()); });
      for (ipc::StartFetch& m : violationReports(v, place, reports_)) send(std::move(m), {});
    }
  }
  template <typename Ask>
  bool isAllowed(Ask ask) {
    if (policies_.policies.isEmpty()) return true;
    std::vector<csp::Violation> violations;
    const bool is = ask(policies_.policies, &violations);
    report(violations);
    return is;
  }
  bool mayLoad(csp::Load what, const std::string& address, const csp::Credentials& credentials, bool isForOwner = false) {
    if (isForOwner) {
      const auto target = url::Url::parse(address);
      std::vector<csp::Violation> violations;
      const bool is = !target || ofOwner_.policies.allowsLoad(what, *target, ofOwner_.self, credentials, &violations);
      tellOwner(std::move(violations));
      return is;
    }
    return isAllowed([&](const csp::Policies& p, auto* v) {
      const auto target = url::Url::parse(address);
      return !target || p.allowsLoad(what, *target, policies_.self, credentials, v);
    });
  }
  void tellOwner(std::vector<csp::Violation> violations) {
    if (!violations.empty()) toOwner_([to = reportToOwner_, v = std::move(violations)] { to(v); });
  }
  bool allowsEval(const std::string& source) override {
    return isAllowed([&](const csp::Policies& p, auto* v) { return p.allowsEval(source, v); });
  }
  bool allowsConnection(const std::string& address) override { return mayLoad(csp::Load::Connect, address, {}); }
  bool requiresTrustedTypes() override { return policies_.policies.requiresTrustedTypes(); }
  bool allowsUntrusted(const std::string& sink, const std::string& source) override {
    return isAllowed([&](const csp::Policies& p, auto* v) { return p.allowsUntrusted(sink, source, v); });
  }
  bool allowsTrustedTypePolicy(const std::string& name, bool isKnown) override {
    return isAllowed([&](const csp::Policies& p, auto* v) { return p.allowsTrustedTypePolicy(name, isKnown, v); });
  }

  // ---- Loading ----

  struct Fetch {
    std::shared_ptr<bindings::FetchHandler> handler;
    std::shared_ptr<Remote> remote;  // null if nobody else is asked
    csp::Load what = csp::Load::Connect;
    std::string address;
    bool isKeptAlive = false, isForOwner = false;
  };

  std::shared_ptr<Remote> send(ipc::StartFetch m, WorkerServices::Fetch handler, bool isForOwner = false) {
    if (m.referrerPolicy == url::ReferrerPolicy::Default) m.referrerPolicy = (isForOwner ? ofOwner_ : policies_).referrerPolicy;
    const auto remote = std::make_shared<Remote>();
    // A message can only be moved, and a task is copied.
    link_->ask([remote, isForOwner, own = isForOwner ? creator_ : own_, message = std::make_shared<ipc::StartFetch>(std::move(m)), handler = std::move(handler)](WorkerServices& page) {
      message->document = isForOwner && !own ? page.ownDocument() : own->id;
      remote->id = page.fetchForWorker(std::move(*message), handler);
    });
    return remote;
  }

  // Nullopt if no other process is to be asked.
  std::optional<ipc::StartFetch> messageOf(bindings::FetchRequest& request) {
    auto url = url::Url::parse(request.url);
    if (!url || !url->isHttp()) return std::nullopt;
    if (url->scheme() == "http" && (request.isForOwner ? ofOwner_ : policies_).policies.upgradesRequests()) {
      request.url = url->href(false).insert(4, 1, 's');
      url = url::Url::parse(request.url);
    }
    return messageFor(std::move(request), *url);
  }

  static bindings::ResponseHead headOf(const ipc::ResponseStart& m, const WorkerDocumentPtr& made) {
    bindings::ResponseHead head = headFrom(m);
    head.document = made;
    return head;
  }

  // What a policy has had to say about a redirect.
  void check(const ipc::ResponseEnd& m, csp::Load what, const std::string& address, bool isForOwner = false) {
    const csp::Policies& policies = (isForOwner ? ofOwner_ : policies_).policies;
    const auto target = url::Url::parse(address);
    if (m.forbiddenBy == 0 || !target) return;
    std::vector<csp::Violation> violations;
    const size_t count = std::min<size_t>(policies.all().size(), 64);
    for (size_t i = 0; i < count; ++i) {
      if (m.forbiddenBy >> i & 1) violations.push_back(policies.violationOf(i, what, *target));
    }
    if (isForOwner) return tellOwner(std::move(violations));
    report(violations);
  }

  uint32_t fetch(bindings::FetchRequest request, bindings::FetchHandler handler) override {
    if (service_ && isScriptKind(request.kind)) return fetchForService(std::move(request), std::move(handler));
    return fetchOf(std::move(request), std::move(handler));
  }
  uint32_t fetchOf(bindings::FetchRequest request, bindings::FetchHandler handler) {
    const uint32_t id = ++lastId_;
    Fetch& f = fetches_[id];
    f = {.handler = std::make_shared<bindings::FetchHandler>(std::move(handler)), .remote = nullptr, .what = loadOf(kindOf(request.kind)), .address = request.url, .isKeptAlive = request.isKeptAlive, .isForOwner = request.isForOwner};
    const bool isForOwner = request.isForOwner;
    const bool mayBe = mayLoad(f.what, request.url, request.policy, isForOwner);
    const bindings::FetchRequest asked = {.kind = request.kind, .method = request.method, .url = request.url};
    if (auto m = mayBe ? messageOf(request) : std::nullopt) {
      const auto in = [this, c = control_, id](auto use) {
        c->post([this, id, use] {
          run([&] {
            if (const auto it = fetches_.find(id); it != fetches_.end()) use(*std::shared_ptr(it->second.handler));
          });
        });
      };
      f.remote = send(std::move(*m), {.onSent = [in](uint64_t bytes) { in([bytes](const bindings::FetchHandler& h) { if (h.onSent) h.onSent(bytes); }); },
                                      .onStart = [in](const ipc::ResponseStart& r, const WorkerDocumentPtr& made) {
                                        in([r, made](const bindings::FetchHandler& h) { h.onStart(headOf(r, made)); });
                                      },
                                      .onData = [in](const std::vector<uint8_t>& bytes) { in([bytes](const bindings::FetchHandler& h) { h.onData(bytes); }); },
                                      .onEnd = [this, c = control_, id](const ipc::ResponseEnd& r) {
                                        c->post([this, id, r] { run([&] { ended(id, r); }); });
                                      }}, isForOwner);
      return id;
    }
    runAfter(milliseconds(0), [this, id, mayBe, asked] {
      const auto it = fetches_.find(id);
      if (it == fetches_.end()) return;
      const auto h = it->second.handler;
      const auto response = mayBe ? localResponse(asked, *context_) : std::nullopt;
      if (response) {
        h->onStart(response->head);
        if (fetches_.contains(id) && !response->bytes.empty()) h->onData(response->bytes);
      }
      if (fetches_.erase(id)) h->onEnd(response ? "" : mayBe ? "this address cannot be loaded" : "the policy of the worker forbids it");
    });
    return id;
  }

  void ended(uint32_t id, const ipc::ResponseEnd& m) {
    const auto f = fetches_.extract(id);
    if (!f) return;
    check(m, f.mapped().what, f.mapped().address, f.mapped().isForOwner);
    f.mapped().handler->onEnd(m.error);
  }

  void cancelFetch(uint32_t id) override {
    const auto f = fetches_.extract(id);
    if (f && f.mapped().remote) link_->ask([r = f.mapped().remote](WorkerServices& page) { page.cancelForWorker(r->id); });
  }

  bindings::FetchResult fetchNow(bindings::FetchRequest request) override {
    if (!service_ || !isScriptKind(request.kind)) return fetchNowOf(std::move(request));
    bindings::FetchResult result;
    // What was kept by this installation, and what the browser stored, are answered first, also while it installs. The bytes
    // of a kept import are held once, here, and only copied into the answer.
    if (const auto it = kept_.find(request.url); it != kept_.end()) {
      result.head = scriptHead(request.url);
      result.body = *it->second;
      return result;
    }
    if (const auto it = service_->imports.find(request.url); it != service_->imports.end()) {
      result.head = scriptHead(request.url);
      result.body = it->second;
      return result;
    }
    if (!isInstalling()) return result.error = "the script is not stored, and the worker is not installing", result;
    // While it installs, a script that is not stored is loaded, and kept for the next start. Its cache mode follows updateViaCache:
    // with "none", the registration's own imports are checked with the server.
    const std::string url = request.url;
    if (service_->registration.updateViaCache == ipc::ServiceWorkerCache::None) request.cache = bindings::FetchRequest::Cache::NoCache;
    result = fetchNowOf(std::move(request));
    if (!result.error.empty() || result.head.status < 200 || result.head.status > 299) return result;
    // A script that is not JavaScript is refused, and not kept.
    if (!bindings::isJavaScriptType(result.head.mimeType)) {
      result.error = "the script '" + url + "' has a type that is not JavaScript";
      result.body.clear();
      return result;
    }
    if (!keepImportOf(url, result.body)) {
      result.error = "the script is too large to be kept with the worker";
      result.body.clear();
      return result;
    }
    kept_[url] = std::make_shared<const std::string>(result.body);
    return result;
  }
  // The imports that this worker keeps for its next start, by URL, shared with the answers to importScripts().
  std::map<std::string, std::shared_ptr<const std::string>> kept_;
  // Sends an import to be kept for the next start. One too large cannot be sent: the browser would fail the install on it, so
  // the install is failed here instead, and the import with it. False if it is too large.
  bool keepImportOf(const std::string& url, const std::string& body) {
    if (body.size() > ipc::kMaxServiceWorkerScript) {
      serviceSide_->failInstall();
      return false;
    }
    serviceSide_->send(ipc::KeepImport{.url = url, .source = ipc::Bytes::of(body)});
    return true;
  }
  bindings::FetchResult fetchNowOf(bindings::FetchRequest request) {
    bindings::FetchResult result;
    const csp::Load what = loadOf(kindOf(request.kind));
    const std::string address = request.url;
    if (!mayLoad(what, address, request.policy)) return result.error = "the policy of the worker forbids it", result;
    const bindings::FetchRequest asked = {.kind = request.kind, .method = request.method, .url = request.url};
    auto m = messageOf(request);
    if (!m) {
      if (auto r = localResponse(asked, *context_)) {
        result.head = std::move(r->head);
        result.body.assign(r->bytes.begin(), r->bytes.end());
      } else {
        result.error = "this address cannot be loaded";
      }
      return result;
    }
    // The thread of the page fills it, under the lock of the worker.
    struct Answer {
      bindings::ResponseHead head;
      std::string body;
      std::optional<ipc::ResponseEnd> end;
      bool isTooLong = false;
    };
    const auto answer = std::make_shared<Answer>();
    const auto remote = send(std::move(*m), {.onStart = [answer, c = control_](const ipc::ResponseStart& r, const WorkerDocumentPtr&) {
                                               const std::lock_guard lock(c->mutex);
                                               answer->head = headFrom(r);
                                             },
                                             .onData = [answer, c = control_](const std::vector<uint8_t>& bytes) {
                                               const std::lock_guard lock(c->mutex);
                                               answer->isTooLong |= answer->body.size() + bytes.size() > kMaxWaitedFor;
                                               if (!answer->isTooLong) answer->body.append(bytes.begin(), bytes.end());
                                             },
                                             .onEnd = [answer, c = control_](const ipc::ResponseEnd& r) {
                                               const std::lock_guard lock(c->mutex);
                                               answer->end = r;
                                               c->changed.notify_all();
                                             }});
    std::unique_lock lock(control_->mutex);
    control_->changed.wait(lock, [&] { return control_->isStopped || answer->end; });
    if (!answer->end) {
      lock.unlock();
      link_->ask([remote](WorkerServices& page) { page.cancelForWorker(remote->id); });
      return result.error = "the worker has been ended", result;
    }
    result.head = std::move(answer->head);
    result.body = std::move(answer->body);
    result.error = answer->isTooLong ? "it is too long" : answer->end->error;
    lock.unlock();
    check(*answer->end, what, address);
    return result;
  }

  // ---- Service workers ----

  // The scripts that a service worker loads, as importScripts() and its module imports do. Those it has stored are answered
  // from the stored bytes; others are loaded only while its version installs, and then kept for the next start.
  static bool isScriptKind(bindings::FetchRequest::Kind kind) { return kind == bindings::FetchRequest::Kind::Script || kind == bindings::FetchRequest::Kind::Module; }
  static bindings::ResponseHead scriptHead(const std::string& url) {
    bindings::ResponseHead head;
    head.url = url;
    head.status = 200;
    head.mimeType = "text/javascript";
    return head;
  }
  bool isInstalling() {
    const auto* version = context_->serviceWorkers().version(context_->serviceWorkerGlobal().version);
    return version && version->stage == ipc::ServiceWorkerStage::Installing;
  }
  uint32_t fetchForService(bindings::FetchRequest request, bindings::FetchHandler handler) {
    const auto h = std::make_shared<bindings::FetchHandler>(std::move(handler));
    if (const auto it = service_->imports.find(request.url); it != service_->imports.end()) {
      runAfter(milliseconds(0), [h, head = scriptHead(request.url), body = it->second] {
        h->onStart(head);
        if (!body.empty()) h->onData(std::span(reinterpret_cast<const uint8_t*>(body.data()), body.size()));
        h->onEnd("");
      });
      return ++lastId_;
    }
    if (!isInstalling()) {
      runAfter(milliseconds(0), [h] { h->onEnd("the script is not stored, and the worker is not installing"); });
      return ++lastId_;
    }
    const auto bytes = std::make_shared<std::string>();
    const auto isOk = std::make_shared<bool>(false);
    bindings::FetchHandler kept;
    kept.onSent = [h](uint64_t n) {
      if (h->onSent) h->onSent(n);
    };
    kept.onStart = [h, isOk](const bindings::ResponseHead& head) {
      *isOk = head.status >= 200 && head.status <= 299;
      h->onStart(head);
    };
    kept.onData = [h, bytes](std::span<const uint8_t> data) {
      bytes->append(reinterpret_cast<const char*>(data.data()), data.size());
      h->onData(data);
    };
    kept.onEnd = [this, h, isOk, bytes, url = request.url](const std::string& error) {
      if (error.empty() && *isOk && !keepImportOf(url, *bytes)) {
        h->onEnd("the script is too large to be kept with the worker");
        return;
      }
      h->onEnd(error);
    };
    return fetchOf(std::move(request), std::move(kept));
  }
  // Asks the page and waits for its answer, which is `fallback` if the worker is ended first.
  template <typename R, typename Ask>
  R askPage(R fallback, Ask ask) {
    struct Answer {
      std::optional<R> value;
    };
    const auto answer = std::make_shared<Answer>();
    link_->ask([answer, c = control_, ask = std::move(ask)](WorkerServices& page) {
      R value = ask(page);
      const std::lock_guard lock(c->mutex);
      answer->value = std::move(value);
      c->changed.notify_all();
    });
    std::unique_lock lock(control_->mutex);
    control_->changed.wait(lock, [&] { return control_->isStopped || answer->value.has_value(); });
    return answer->value ? std::move(*answer->value) : fallback;
  }

  // ---- Fonts ----

  // Fonts are fetched by the worker, under its policies, and the answers are for WebFonts.
  ipc::FetchId fetchFont(ipc::StartFetch request) {
    const uint32_t id = ++lastId_;
    if (!mayLoad(csp::Load::Font, request.url, {})) {
      runAfter(milliseconds(0), [this, id] {
        webFonts_.onResponseEnd({.fetch = id, .error = "the policy of the worker forbids it"});
        tellFonts();
      });
      return id;
    }
    const auto in = [this, c = control_](auto use) {
      c->post([this, use] { run(use); });
    };
    fontFetches_[id] = send(std::move(request), {.onStart = [this, id, in](const ipc::ResponseStart& r, const WorkerDocumentPtr&) {
                                                    in([this, id, status = r.status] { webFonts_.onResponseStart({.fetch = id, .status = status}); });
                                                  },
                                                  .onData = [this, id, in](const std::vector<uint8_t>& bytes) {
                                                    in([this, id, bytes] { webFonts_.onResponseData(id, bytes); });
                                                  },
                                                  .onEnd = [this, id, in](const ipc::ResponseEnd& r) {
                                                    in([this, id, error = r.error] {
                                                      fontFetches_.erase(id);
                                                      webFonts_.onResponseEnd({.fetch = id, .error = error});
                                                      tellFonts();
                                                    });
                                                  }});
    return id;
  }
  // The scripts hear of what the fonts have come to, later.
  void tellFonts() {
    if (context_) context_->post([this] { context_->fontsChanged(); });
  }
  bindings::FontBook* fonts() override { return &webFonts_; }
  gfx::TextLine shapeText(const css::ComputedStyle& style, const std::string& text) override {
    gfx::TextLine line = layout::shapeLine(webFonts_, style, text);
    if (webFonts_.isWaiting()) tellFonts();  // what started the loading of a font has to be heard of
    return line;
  }
  const gfx::Font* fontOf(const css::ComputedStyle& style) override {
    const gfx::Font* font = webFonts_.fontFor(style, layout::FontProvider::kAnyCharacter);
    if (webFonts_.isWaiting()) tellFonts();
    return font;
  }

  // ---- WebSockets ----

  struct Socket {
    std::shared_ptr<bindings::SocketHandler> handler;
    std::shared_ptr<Remote> remote = std::make_shared<Remote>();
  };

  uint32_t openSocket(bindings::SocketRequest request, bindings::SocketHandler handler) override {
    if (request.url.starts_with("ws:") && policies_.policies.upgradesRequests()) request.url.insert(2, 1, 's');
    const uint32_t id = ++lastId_;
    const Socket& s = sockets_[id] = {.handler = std::make_shared<bindings::SocketHandler>(std::move(handler))};
    if (!allowsConnection("http" + request.url.substr(2))) {
      runAfter(milliseconds(0), [this, id] { closed(id, 1006, "", false); });
      return id;
    }
    const auto in = [this, c = control_, id](auto use) {
      c->post([this, id, use] {
        run([&] {
          if (const auto it = sockets_.find(id); it != sockets_.end()) use(*std::shared_ptr(it->second.handler));
        });
      });
    };
    using Handler = bindings::SocketHandler;
    const Handler outer{
        .onOpen = [in](const std::string& protocol) { in([protocol](const Handler& h) { h.onOpen(protocol); }); },
        .onMessage = [in](bool isText, bool isLast, std::span<const uint8_t> piece) {
          in([isText, isLast, bytes = std::vector<uint8_t>(piece.begin(), piece.end())](const Handler& h) { h.onMessage(isText, isLast, bytes); });
        },
        .onSent = [in](uint64_t bytes) { in([bytes](const Handler& h) { h.onSent(bytes); }); },
        .onClosed = [this, c = control_, id](uint16_t code, const std::string& reason, bool isClean) {
          c->post([this, id, code, reason, isClean] { run([&] { closed(id, code, reason, isClean); }); });
        }};
    link_->ask([r = s.remote, own = own_, request, outer](WorkerServices& page) {
      r->id = page.openSocketForWorker({.url = request.url, .document = own->id, .protocols = request.protocols}, outer);
    });
    return id;
  }
  void closed(uint32_t id, uint16_t code, const std::string& reason, bool isClean) {
    if (const auto s = sockets_.extract(id)) s.mapped().handler->onClosed(code, reason, isClean);
  }
  void sendToSocket(uint32_t id, bool isText, std::string message) override {
    if (const auto it = sockets_.find(id); it != sockets_.end()) {
      link_->ask([r = it->second.remote, isText, message = std::move(message)](WorkerServices& page) { page.sendForWorker(r->id, isText, message); });
    }
  }
  void closeSocket(uint32_t id, uint16_t code, const std::string& reason) override {
    if (const auto it = sockets_.find(id); it != sockets_.end()) {
      link_->ask([r = it->second.remote, code, reason](WorkerServices& page) { page.closeSocketForWorker(r->id, code, reason); });
    }
  }

  // ---- The rest ----

  void decodeImage(const std::string& file, std::function<void(std::shared_ptr<const gfx::Bitmap>)> then) override {
    const uint32_t id = ++lastId_;
    decoding_[id] = std::move(then);
    link_->ask([this, id, file, c = control_](WorkerServices& page) {
      page.decodeForWorker(file, [this, id, c](std::shared_ptr<const gfx::Bitmap> bitmap) {
        c->post([this, id, bitmap = std::move(bitmap)] {
          run([&] {
            if (const auto known = decoding_.extract(id)) known.mapped()(bitmap);
          });
        });
      });
    });
  }
  void broadcast(const std::string& name, const std::string& message) override {
    if (!hub_) return;
    hub_->tell(name, message, this);
    link_->ask([name, message](WorkerServices& page) { page.broadcastFromWorker(name, message); });
  }

  EventLoop& loop_;
  const std::shared_ptr<Control> control_;
  bindings::WorkerSetup setup_;
  const bindings::Poster toOwner_;
  const bindings::WorkerHandler owner_;
  const std::shared_ptr<PageLink> link_;
  const std::shared_ptr<BroadcastHub> hub_;
  const WorkerDocumentPtr own_, creator_;  // the latter is null for the page
  const WorkerSet::Report reportToOwner_;
  const bindings::PolicySet policies_, ofOwner_;
  const std::shared_ptr<const ServiceScript> service_;  // null unless this is a service worker
  dom::Document document_;  // empty
  // Before the context, which uses it for as long as it is there.
  std::unique_ptr<ServiceSide> serviceSide_;
  std::unique_ptr<CacheClientOf> cache_;  // made when the worker has caches that are not opaque
  std::unique_ptr<Context> context_;
  std::unique_ptr<WorkerSet> workers_;
  WebFonts webFonts_;
  std::map<uint32_t, Fetch> fetches_;
  std::map<uint32_t, Socket> sockets_;
  std::map<uint32_t, std::shared_ptr<Remote>> fontFetches_;  // those of fonts that are not over
  std::map<uint32_t, std::function<void(std::shared_ptr<const gfx::Bitmap>)>> decoding_;
  uint32_t lastId_ = 0;
  int reports_ = 0;
  bool isClosed_ = false, hasFailed_ = false, isFrameDue_ = false;
};

}  // namespace

// ---- To the page ----

void PageLink::ask(std::function<void(WorkerServices&)> what) {
  post_([self = shared_from_this(), what = std::move(what)] {
    if (self->page_) what(*self->page_);
  });
}

WorkerDocument::~WorkerDocument() {
  link->ask([number = id](WorkerServices& page) { page.removeWorkerDocument(number); });
}

void BroadcastHub::add(const void* who, Listener listener) {
  const std::lock_guard lock(mutex_);
  listeners_[who] = std::move(listener);
}
void BroadcastHub::remove(const void* who) {
  const std::lock_guard lock(mutex_);
  listeners_.erase(who);
}
void BroadcastHub::tell(const std::string& name, const std::string& message, const void* from) {
  const std::lock_guard lock(mutex_);
  for (const auto& [who, listener] : listeners_) {
    if (who != from) listener(name, message);
  }
}

// ---- Threads ----

class WorkerThread {
 public:
  WorkerThread(bindings::WorkerSetup setup, bindings::WorkerHandler handler, bindings::Poster toOwner, std::function<void()> onGone,
               std::shared_ptr<PageLink> link, std::shared_ptr<BroadcastHub> hub, WorkerDocumentPtr own, WorkerDocumentPtr creator, WorkerSet::Report report,
               std::shared_ptr<const ServiceScript> service)
      : setup_(std::move(setup)), handler_(std::move(handler)), toOwner_(std::move(toOwner)), onGone_(std::move(onGone)), link_(std::move(link)),
        hub_(std::move(hub)), own_(std::move(own)), creator_(std::move(creator)), report_(std::move(report)), service_(std::move(service)) {
    pthread_attr_t attributes;
    pthread_attr_init(&attributes);
    pthread_attr_setstacksize(&attributes, kStackSize);
    hasStarted_ = pthread_create(&thread_, &attributes, [](void* self) -> void* { return static_cast<WorkerThread*>(self)->run(), nullptr; }, this) == 0;
    pthread_attr_destroy(&attributes);
  }
  ~WorkerThread() {
    if (!hasStarted_) return;
    stop();
    pthread_join(thread_, nullptr);
  }
  WorkerThread(const WorkerThread&) = delete;
  WorkerThread& operator=(const WorkerThread&) = delete;

  bool hasStarted() const { return hasStarted_; }
  void stop() { control_->stop(); }
  // A task for the context of a service worker, on its thread. Before the thread has its loop, it waits for it.
  // False if the worker has stopped, and the task is dropped.
  bool postService(ServiceTask task) {
    const std::lock_guard lock(control_->mutex);
    if (control_->isStopped) return false;
    if (!control_->loop) {
      control_->waitingServiceTasks.push_back(std::move(task));
      return true;
    }
    control_->loop->post([c = control_, task = std::move(task)]() mutable {
      if (c->runService) c->runService(std::move(task));
    });
    return true;
  }
  // A page has connected: the worker gets the end, on its own thread. Unlike other tasks, this one waits for the thread.
  void accept(std::shared_ptr<bindings::PortEnd> end) {
    const std::lock_guard lock(control_->mutex);
    if (control_->isStopped) return;
    if (!control_->loop) return control_->waitingAccepts.push_back(std::move(end));
    control_->loop->post([c = control_, end = std::move(end)]() mutable {
      if (c->accept) c->accept(std::move(end));
    });
  }

 private:
  void run() {
    {
      EventLoop loop;
      WorkerClient client(loop, control_, std::move(setup_), toOwner_, std::move(handler_), std::move(link_), std::move(hub_), std::move(own_),
                          std::move(creator_), std::move(report_), std::move(service_));
      {
        const std::lock_guard lock(control_->mutex);
        control_->loop = &loop;
        control_->vm = &client.vm();
        for (auto& end : std::exchange(control_->waitingAccepts, {})) {
          loop.post([c = control_, end = std::move(end)]() mutable {
            if (c->accept) c->accept(std::move(end));
          });
        }
        for (auto& task : std::exchange(control_->waitingServiceTasks, {})) {
          loop.post([c = control_, task = std::move(task)]() mutable {
            if (c->runService) c->runService(std::move(task));
          });
        }
        if (control_->isStopped) {
          loop.quit();
          client.vm().terminateForGood();
        }
      }
      client.begin();
      loop.run();
      {
        const std::lock_guard lock(control_->mutex);
        control_->loop = nullptr;
        control_->vm = nullptr;
      }
      client.tellEnd();
    }
    toOwner_(std::move(onGone_));
  }

  const std::shared_ptr<Control> control_ = std::make_shared<Control>();
  bindings::WorkerSetup setup_;
  bindings::WorkerHandler handler_;
  const bindings::Poster toOwner_;
  std::function<void()> onGone_;
  std::shared_ptr<PageLink> link_;
  std::shared_ptr<BroadcastHub> hub_;
  WorkerDocumentPtr own_, creator_;
  WorkerSet::Report report_;
  std::shared_ptr<const ServiceScript> service_;
  pthread_t thread_{};
  bool hasStarted_ = false;
};

WorkerSet::WorkerSet(bindings::Poster post, std::shared_ptr<PageLink> link, std::shared_ptr<BroadcastHub> hub, Report report)
    : post_(std::move(post)), link_(std::move(link)), hub_(std::move(hub)), report_(std::move(report)) {}

WorkerSet::~WorkerSet() {
  // All at once, and then wait for each.
  for (const auto& [id, t] : threads_) t->stop();
  link_->workers -= static_cast<int>(threads_.size());
}

uint32_t WorkerSet::start(bindings::WorkerSetup setup, bindings::WorkerHandler handler, const WorkerDocumentPtr& creator) {
  return start(std::move(setup), std::move(handler), creator, nullptr);
}

uint32_t WorkerSet::start(bindings::WorkerSetup setup, bindings::WorkerHandler handler, const WorkerDocumentPtr& creator, std::shared_ptr<const ServiceScript> service) {
  if (++link_->workers > kMaxWorkers) return --link_->workers, 0;
  auto own = std::static_pointer_cast<const WorkerDocument>(std::exchange(setup.document, nullptr));
  const bool isOpaque = setup.origin == "null", isStranger = setup.url.scheme() == "data";
  if (!own) {
    const auto made = std::make_shared<WorkerDocument>(link_);
    link_->ask([made, creator, isOpaque](WorkerServices& page) { made->id = page.addWorkerDocument(creator ? std::optional(creator->id) : std::nullopt, isOpaque); });
    own = made;
  }
  const uint32_t id = ++last_;
  auto onGone = [this, id, alive = std::weak_ptr<int>(alive_)] {
    if (alive.expired()) return;
    if (threads_.erase(id)) --link_->workers;
  };
  auto t = std::make_unique<WorkerThread>(std::move(setup), std::move(handler), post_, std::move(onGone), link_, isStranger ? nullptr : hub_, std::move(own),
                                          creator, report_, std::move(service));
  if (!t->hasStarted()) {
    TWB_LOG(Warning) << "there can be no more threads";
    return --link_->workers, 0;
  }
  threads_.emplace(id, std::move(t));
  return id;
}

void WorkerSet::stop(uint32_t id) {
  if (const auto it = threads_.find(id); it != threads_.end()) it->second->stop();
}

void WorkerSet::accept(uint32_t id, std::shared_ptr<bindings::PortEnd> end) {
  if (const auto it = threads_.find(id); it != threads_.end()) it->second->accept(std::move(end));
}

bool WorkerSet::onService(uint32_t id, ServiceTask task) {
  const auto it = threads_.find(id);
  return it != threads_.end() && it->second->postService(std::move(task));
}

}  // namespace twb::renderer
