// What a page does for the workers that it or they have started.

#include "bindings/worker.h"
#include "renderer/page.h"
#include "renderer/remote_ports.h"

namespace twb::renderer {

bindings::Poster Page::poster() {
  auto post = host_.poster();
  if (!post) return {};
  return [this, post = std::move(post), alive = std::weak_ptr<int>(alive_)](std::function<void()> task) {
    post([this, alive, task = std::move(task)] {
      if (alive.expired()) return;
      task();
      afterTask();
    });
  };
}

std::shared_ptr<PageLink> Page::workerLink() {
  if (!workerLink_) {
    WorkerServices& services = *this;
    workerLink_ = std::make_shared<PageLink>(host_.poster(), services);
  }
  return workerLink_;
}

uint32_t Page::startWorker(bindings::WorkerSetup setup, bindings::WorkerHandler handler) {
  if (!host_.poster()) return 0;
  if (!workers_) {
    hub();
    workers_ = std::make_unique<WorkerSet>(poster(), workerLink(), std::static_pointer_cast<BroadcastHub>(context_->world().ofClient),
                                           [this](const std::vector<csp::Violation>& v) { report(v, nullptr); });
  }
  return workers_->start(std::move(setup), std::move(handler), nullptr);
}

BroadcastHub& Page::hub() {
  std::shared_ptr<void>& hub = context_->world().ofClient;
  if (!hub) hub = std::make_shared<BroadcastHub>();
  return *static_cast<BroadcastHub*>(hub.get());
}

void Page::stopWorker(uint32_t id) {
  if (workers_) workers_->stop(id);
}

void Page::endWorkers() {
  workers_ = nullptr;
  if (workerLink_) workerLink_->end();
  for (const auto& [id, fetch] : workerFetches_) host_.cancelFetch(id);
  workerFetches_.clear();
  while (!workerDocuments_.empty()) removeWorkerDocument(workerDocuments_.begin()->first);
}

// ---- Documents ----

ipc::DocumentId Page::addWorkerDocument(std::optional<ipc::DocumentId> creator, bool isOpaque) {
  if (creator && !workerDocuments_.contains(*creator)) return WorkerDocument::kNone;
  const ipc::DocumentId id = ++tab_->lastDocument, parent = creator.value_or(options_.document);
  host_.addDocument({id, parent, parent, isOpaque});
  workerDocuments_[id] = parent;
  return id;
}

void Page::removeWorkerDocument(ipc::DocumentId id) {
  if (!workerDocuments_.erase(id)) return;
  // What its own workers have left goes first.
  for (;;) {
    const auto child = std::find_if(workerDocuments_.begin(), workerDocuments_.end(), [&](const auto& d) { return d.second == id; });
    if (child == workerDocuments_.end()) break;
    removeWorkerDocument(child->first);
  }
  host_.removeDocument(id);
}

WorkerDocumentPtr Page::takeWorkerDocument(ipc::FetchId fetch) {
  const auto made = madeByFetch_.extract(fetch);
  if (!made) return nullptr;
  const auto document = std::make_shared<WorkerDocument>(workerLink());
  document->id = made.mapped();
  return document;
}

void Page::dropWorkerDocument(ipc::FetchId fetch) {
  if (const auto made = madeByFetch_.extract(fetch)) removeWorkerDocument(made.mapped());
}

// ---- Loading ----

ipc::FetchId Page::fetchForWorker(ipc::StartFetch request, WorkerServices::Fetch fetch) {
  if (request.document != options_.document && !workerDocuments_.contains(request.document)) {
    if (fetch.onEnd) fetch.onEnd({0, "the worker has been ended"});
    return 0;
  }
  const ipc::DocumentId made = request.kind == ipc::FetchKind::Worker ? ++tab_->lastDocument : 0;
  if (made != 0) {
    request.parent = request.document;
    request.frame = made;
    workerDocuments_[made] = request.document;
  }
  const ipc::FetchId id = host_.fetch(std::move(request));
  if (made != 0) madeByFetch_[id] = made;
  if (fetch.onEnd) workerFetches_[id] = std::make_shared<WorkerServices::Fetch>(std::move(fetch));
  return id;
}

void Page::cancelForWorker(ipc::FetchId id) {
  if (!workerFetches_.erase(id)) return;
  host_.cancelFetch(id);
  dropWorkerDocument(id);
}

// ---- The rest ----

ipc::SocketId Page::openSocketForWorker(ipc::OpenSocket request, bindings::SocketHandler handler) {
  if (!workerDocuments_.contains(request.document)) return handler.onClosed(1006, "", false), 0;
  const ipc::SocketId id = host_.openSocket(std::move(request));
  sockets_.emplace(id, std::make_shared<bindings::SocketHandler>(std::move(handler)));
  return id;
}

bool Page::connectShared(const bindings::SharedRequest& request, std::shared_ptr<bindings::PortEnd> end, std::function<void()> onFailed) {
  if (!host_.poster()) return false;
  // The browser ends the whole tab for a script of another site than its top page, and frames of other sites
  // share this process. Such a frame gets an error. An opaque top page has no site, so it gets none either.
  const auto script = url::Url::parse(request.url);
  if (!script || tab_->origin == "null" || tab_->site.empty() || script->site() != tab_->site) return false;
  // The page fetches nothing for it, so its policy is checked as that of any worker: as with load(), and
  // with the same report. A forbidden one is an error at the constructor.
  ipc::StartFetch check;
  check.kind = ipc::FetchKind::Worker;
  check.url = request.url;
  if (!policies_.isEmpty()) {
    if (check.url.starts_with("http:") && policies_.upgradesRequests()) check.url.insert(4, 1, 's');
    if (!mayLoad(check)) return false;
  }
  RemotePorts& ports = host_.remotePorts();
  const ipc::PortId number = ports.newNumber();
  // The browser learns of the port before anything can be sent to it.
  host_.toBrowser(ipc::ConnectWorker{.port = number,
                                     .url = check.url,
                                     .name = request.name,
                                     .isModule = request.isModule,
                                     .credentials = static_cast<uint8_t>(static_cast<ipc::Credentials>(request.credentials))});
  ports.bridge(end, number, std::move(onFailed));
  return true;
}

void Page::startAsHost(const std::string& address) {
  const auto target = url::Url::parse(address);
  if (!target || parser_) return;  // once only: a second start would replace the context in use
  url_ = target;
  kind_ = Kind::Html;
  startScripts();
  parser_ = std::make_unique<html::Parser>(document_, html::ParserOptions{.scripting = context_ && context_->runsScripts(), .hasShadows = true});
  parser_->finish();
  inputEnded_ = true;
  pump();
}

void Page::runSharedWorker(const bindings::SharedRequest& request, bindings::WorkerHandler handler) {
  if (!context_) {
    handler.onFailed();
    return;
  }
  bindings::startSharedWorker(*context_, request, std::move(handler), [this](uint32_t id) {
    sharedWorker_ = id;
    // Those that came earlier go on now. If the worker did not start, their ports are closed with them.
    for (auto& end : std::exchange(pendingConnections_, {})) acceptConnection(std::move(end));
  });
}

void Page::acceptConnection(std::shared_ptr<bindings::PortEnd> end) {
  if (!sharedWorker_) return pendingConnections_.push_back(std::move(end));
  if (*sharedWorker_ != 0 && workers_) workers_->accept(*sharedWorker_, std::move(end));
}

void Page::broadcastFromWorker(const std::string& name, const std::string& message) {
  if (context_) context_->world().broadcast(name, message, origin());
  if (!isOpaque() && origin() == tab_->origin) host_.broadcast(name, message);
}

}  // namespace twb::renderer
