// The page side of service workers: which documents may have them, what they tell the browser, and what the browser
// tells them. The browser holds the state; see bindings/service_worker.h.

#include "renderer/page_service_workers.h"

#include <chrono>

#include "csp/sandbox.h"
#include "renderer/child_frame.h"
#include "renderer/page.h"
#include "renderer/remote_ports.h"

namespace twb::renderer {
namespace {

using namespace std::chrono_literals;

// How long a document waits for the browser to add it as a client, before it goes on without.
constexpr auto kMaxClientWait = 2s;

// As bindings::isSecureContext() says it for a context: https, or a local host.
bool isSecureUrl(const url::Url& url) {
  const std::string host = url.host();
  return url.scheme() == "https" || host == "localhost" || host.ends_with(".localhost") || host == "[::1]" ||
         (host.starts_with("127.") && host.find_first_not_of("0123456789.") == std::string::npos);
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
    if (!p->url_ || !isSecureUrl(*p->url_)) return false;
  }
  return true;
}

void Page::startServiceClient() {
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
  host_.toBrowser(ipc::AddServiceClient{.document = options_.document, .url = url_->href(false), .isNested = !isOutermost()});
  // The timer ends only the wait that it was made for: a document that has started since has its own.
  const void* wait = serviceClient_.get();
  host_.runAfter(kMaxClientWait, [this, wait, alive = std::weak_ptr<int>(alive_)] {
    if (!alive.expired() && serviceClient_.get() == wait) finishClientWait();
  });
}

void Page::finishClientWait() {
  if (!std::exchange(waitingForClient_, false)) return;
  const std::weak_ptr<int> alive = alive_;
  host_.scheduleFrame();  // the painting that was held back
  pump();                 // the scripts that were held back, and the rest of the parsing
  // A script may have removed this frame: then nothing of the page is touched any more.
  if (alive.expired()) return;
  // As resumeParser(): a layout that was made while the wait went on (of a parent, say) is not the last one, so this
  // page must be laid out again, or its load event never fires.
  changed();
  afterTask();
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
  bindings::Context* c = page->context_.get();
  if (c && c->client().serviceWorkerClient()) c->serviceWorkers().clientAdded(m);
  if (Page* again = pageOfDocument(m.document)) again->finishClientWait();
}

void Page::controllerChanged(const ipc::ControllerChanged& m) {
  Page* page = pageOfDocument(m.document);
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
