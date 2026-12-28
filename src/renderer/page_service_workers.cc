// The page side of service workers: which documents may have them, what they tell the browser, and what the browser
// tells them. The browser holds the state; see bindings/service_worker.h.

#include "renderer/page_service_workers.h"

#include <chrono>

#include "csp/sandbox.h"
#include "renderer/child_frame.h"
#include "renderer/fetch_router.h"
#include "renderer/page.h"
#include "renderer/remote_ports.h"
#include "renderer/secure_url.h"

namespace twb::renderer {
namespace {

using namespace std::chrono_literals;

// How long a document waits for the browser to add it as a client, before it goes on without.
constexpr auto kMaxClientWait = 2s;

// Whether the browser says that a document is controlled: by a worker that has a `fetch` listener, which is then asked.
FetchRouter::Controlled controlledBy(const std::vector<ipc::ServiceWorkerInfo>& controller) {
  return !controller.empty() && controller[0].hasFetch ? FetchRouter::Controlled::Yes : FetchRouter::Controlled::No;
}

}  // namespace

// ---- The client of a document ----

PageServiceWorkers::PageServiceWorkers(Page& page, ipc::DocumentId document) : page_(&page), alive_(page.alive_), document_(document) {}

void PageServiceWorkers::send(ipc::RendererToBrowser message) {
  if (alive_.expired()) return;
  page_->host_.toBrowser(std::move(message));
  // What was waiting on the ports of the message goes after it; see ServiceWorkerClient::numbersOf().
  page_->host_.remotePorts().releaseDeferred();
}

bool PageServiceWorkers::mayLoadWorker(const std::string& url) {
  if (alive_.expired()) return false;
  // The same check as for a SharedWorker in Page::connectShared(): the policy of the page, as for any worker.
  if (page_->policies_.isEmpty()) return true;
  ipc::StartFetch check;
  check.kind = ipc::FetchKind::Worker;
  check.url = url;
  if (check.url.starts_with("http:") && page_->policies_.upgradesRequests()) check.url.insert(4, 1, 's');
  return page_->mayLoad(check);
}

std::vector<uint32_t> PageServiceWorkers::numbersOf(const std::vector<std::shared_ptr<bindings::PortEnd>>& ends) {
  if (alive_.expired()) return {};
  return page_->host_.remotePorts().numbersOf(ends);
}

std::vector<std::shared_ptr<bindings::PortEnd>> PageServiceWorkers::endsOf(const std::vector<uint32_t>& numbers) {
  if (alive_.expired()) return {};
  return page_->host_.remotePorts().endsOf(numbers);
}

// ---- Documents ----

bool Page::isSecureChain() {
  for (Page* p = this; p; p = p->options_.holder ? &p->options_.holder->parent() : nullptr) {
    if (!p->url_) return false;
    // A document of about: (srcdoc, blank) is a secure context if its ancestors are: its holder is checked next.
    if (p->url_->scheme() == "about") {
      if (!p->options_.holder) return false;
      continue;
    }
    // A blob: document is secure by the origin that it has.
    const auto own = p->url_->scheme() == "blob" ? url::Url::parse(p->url_->origin()) : std::optional(*p->url_);
    if (!own || !isSecureUrl(*own)) return false;
  }
  return true;
}

// The caches of a document: there in a secure context of http(s) that has scripts. An opaque origin has no client; its calls fail.
bool Page::hasCaches() {
  if (!url_ || !options_.javascript || !isSecureChain()) return false;
  // A document of about: has the address of its parent, and inherits the origin; see isSecureChain().
  return url_->isHttp() || url_->scheme() == "about" || url_->scheme() == "blob";
}

bindings::CacheClient* Page::cacheClient() {
  if (!hasCaches() || isOpaque()) return nullptr;
  // As for service workers: the browser takes only documents of the site of the tab, and ends the process otherwise.
  const auto own = url::Url::parse(origin());
  if (tab_->site.empty() || !own || own->site() != tab_->site) return nullptr;
  if (!cache_) {
    // The page's own poster: it runs the jobs of the script after each task, as a reaction of a promise needs.
    cache_ = std::make_unique<CacheClientOf>([this](std::function<void(CacheRouter&)> task) { task(host_.cacheRouter()); }, origin(), poster());
  }
  return cache_.get();
}

// A document that starts here has no caches of the one before. Its client goes with the context it was made for, which
// releases the caches when it is replaced; the handlers go now, while their js values are alive.
void Page::retireCache() {
  if (!cache_) return;
  cache_->dropHandlers();
  retiredCaches_.push_back(std::move(cache_));
}

void Page::startServiceClient() {
  retireCache();
  // The document that starts here has no client of the one before. That one goes with the context it was made for, as the
  // copy of the service workers of that context still refers to it; a wait of the one before is over.
  if (serviceClient_ && context_) context_->keepServiceClient(std::move(serviceClient_));
  serviceClient_.reset();
  waitingForClient_ = false;
  // Nothing of this runs where the host has no browser side of service workers: the page then has none.
  if (!host_.hasServiceWorkers()) return;
  if (isWorkerHost_ || !url_ || !url_->isHttp()) return;
  // A top page of another kind has no scripts, so it has no container; a frame of any kind has one, as its script context
  // is there (startScripts() limits it by the page's own kNoScripts, which does not count here: only the real sandbox does).
  if (isOutermost() && kind_ != Kind::Html) return;
  if (!options_.javascript || (sandbox_ & csp::kNoScripts) || isOpaque()) return;
  // Only a page of the site of the tab, as connectShared() requires for a worker.
  if (tab_->site.empty() || url_->site() != tab_->site || !isSecureChain()) return;
  serviceClient_ = std::make_unique<PageServiceWorkers>(*this, options_.document);
  waitingForClient_ = true;
  // Requests of the document wait until the browser has said whether it is controlled; see FetchRouter.
  host_.setControlled(options_.document, PageHost::Controlled::Waiting);
  host_.toBrowser(ipc::AddServiceClient{.document = options_.document, .url = url_->href(false), .isNested = !isOutermost()});
  // The timer ends only the wait that it was made for, and only if the browser has not answered: a document that has started
  // since has its own. Then the document is not controlled, unless the browser adds it after all.
  const void* wait = serviceClient_.get();
  host_.runAfter(kMaxClientWait, [this, wait, alive = std::weak_ptr<int>(alive_)] {
    if (alive.expired() || serviceClient_.get() != wait || !waitingForClient_) return;
    host_.setControlled(options_.document, PageHost::Controlled::No);
    finishClientWait();
  });
}

bool Page::isHeldForClient() const {
  if (waitingForClient_) return true;
  return options_.holder && options_.holder->parent().isHeldForClient();
}

void Page::finishClientWait() {
  if (!std::exchange(waitingForClient_, false)) return;
  resumeHeld();
}

void Page::resumeHeld() {
  if (isHeldForClient()) return;
  const std::weak_ptr<int> alive = alive_;
  host_.scheduleFrame();  // the painting that was held back
  pump();                 // the scripts that were held back, and the rest of the parsing
  // A script may have removed this frame: then nothing of the page is touched any more.
  if (alive.expired()) return;
  // As resumeParser(): a layout that was made while the wait went on (of a parent, say) is not the last one, so this
  // page must be laid out again, or its load event never fires.
  changed();
  afterTask();
  // The frames inside, at any depth. A script may remove any of them, so each is looked up again; a frame that is still held
  // is left to the page that holds it.
  for (const dom::Element* e : frameElements()) {
    if (alive.expired()) return;
    ChildFrame* const child = childOf(e);
    if (child && child->page()) child->page()->resumeHeld();
  }
}

Page* Page::pageOfDocument(ipc::DocumentId document) {
  if (options_.document == document) return this;
  for (ChildFrame* c : children()) {
    if (!c->page()) continue;
    if (Page* found = c->page()->pageOfDocument(document)) return found;
  }
  return nullptr;
}

void Page::afterTaskOf(ipc::DocumentId document) {
  if (Page* page = pageOfDocument(document)) page->afterTask();
}

// ---- From the browser ----
// A task of a document may run scripts, and a script may remove the frame of the document (and so the Page of it). So nothing
// of a page is used after such a task, and each document is looked up again before it is settled.

void Page::clientAdded(const ipc::ClientAdded& m) {
  Page* page = pageOfDocument(m.document);
  if (!page) return;
  host_.setControlled(m.document, controlledBy(m.controller));
  bindings::Context* c = page->context_.get();
  if (c && c->client().serviceWorkerClient()) c->serviceWorkers().clientAdded(m);
  if (Page* again = pageOfDocument(m.document)) again->finishClientWait();
}

void Page::controllerChanged(const ipc::ControllerChanged& m) {
  Page* page = pageOfDocument(m.document);
  if (page) host_.setControlled(m.document, controlledBy(m.controller));
  bindings::Context* c = page ? page->context_.get() : nullptr;
  if (!c || !c->client().serviceWorkerClient()) return;
  c->serviceWorkers().controllerChanged(m);
  afterTaskOf(m.document);
}

void Page::messageFromServiceWorker(ipc::MessageFromServiceWorker m) {
  const ipc::DocumentId document = m.document;
  Page* page = pageOfDocument(document);
  bindings::Context* c = page ? page->context_.get() : nullptr;
  if (!c || !c->client().serviceWorkerClient()) {
    // Nobody is left to hear it: its ports are closed, so that the other ends hear of that.
    host_.remotePorts().closeNumbers(m.ports);
    return;
  }
  c->serviceWorkers().messageFrom(std::move(m));
  afterTaskOf(document);
}

void Page::registrationChanged(const ipc::RegistrationChanged& m) {
  // Once, for the worker host of this page, if it is one.
  registrationToWorker(m);
  // The documents of this page and of its frames, as plain numbers: a task of one of them may remove frames, and then their
  // pages are gone. Each is looked up again before its task, and skipped if it is gone.
  std::vector<ipc::DocumentId> documents;
  std::function<void(Page&)> collect = [&](Page& page) {
    documents.push_back(page.options_.document);
    for (ChildFrame* c : page.children()) {
      if (c->page()) collect(*c->page());
    }
  };
  collect(*this);
  for (const ipc::DocumentId document : documents) {
    Page* page = pageOfDocument(document);
    if (!page) continue;
    bindings::Context* c = page->context_.get();
    if (c && c->client().serviceWorkerClient()) c->serviceWorkers().registrationChanged(m);
    afterTaskOf(document);  // again: the task above may have run scripts that removed it
  }
}

void Page::serviceAnswered(const ipc::ServiceWorkerAnswer& m) {
  // The answers of a worker host (document 0 there) belong to its worker; they are not routed here.
  if (m.document == 0 && isWorkerHost_) return answerToWorker(m);
  Page* page = pageOfDocument(m.document);
  bindings::Context* c = page ? page->context_.get() : nullptr;
  if (!c || !c->client().serviceWorkerClient()) return;
  c->serviceWorkers().answered(m);
  afterTaskOf(m.document);
}

}  // namespace twb::renderer
