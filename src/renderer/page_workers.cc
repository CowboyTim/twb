// What a page does for the workers that it or they have started.

#include "bindings/worker.h"
#include "renderer/page.h"
#include "renderer/data_url.h"
#include "ipc/serialize.h"
#include "renderer/remote_ports.h"

namespace twb::renderer {

bindings::Poster Page::poster() {
  auto post = host_.poster();
  if (!post) return {};
  return [this, post = std::move(post), alive = std::weak_ptr<int>(alive_)](std::function<void()> task) {
    post([this, alive, task = std::move(task)] {
      if (alive.expired()) return;
      task();
      // The task may have removed this page, by a script that removes the frame it is in.
      if (alive.expired()) return;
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
  setup.creatorHasCaches = hasCaches();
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
  if (isOpaque) opaqueWorkerDocuments_.insert(id);
  return id;
}

bool Page::isInOpaqueWorker(ipc::DocumentId document) const {
  // A document is made by one that is known before it, so the walk ends at the page.
  for (auto it = workerDocuments_.find(document); it != workerDocuments_.end(); it = workerDocuments_.find(it->second)) {
    if (opaqueWorkerDocuments_.contains(it->first)) return true;
  }
  return false;
}

void Page::removeWorkerDocument(ipc::DocumentId id) {
  if (!workerDocuments_.erase(id)) return;
  opaqueWorkerDocuments_.erase(id);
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
  // A worker's fetch is that of the page which owns it, whatever document the worker has. Not for a worker of an opaque
  // origin: nothing of it is asked of a service worker, since no service worker serves that origin.
  const ipc::FetchId id = isInOpaqueWorker(request.document) ? host_.fetch(std::move(request))
                                                             : host_.fetchFor(options_.document, headMaker(), std::move(request));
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

namespace {

// The essence of a MIME type, as the browser takes it: what is before any parameter, without spaces around it,
// and cut to the most that the browser accepts.
std::string mimeEssence(std::string_view type) {
  std::string_view essence = type.substr(0, type.find(';'));
  while (!essence.empty() && essence.front() == ' ') essence.remove_prefix(1);
  while (!essence.empty() && essence.back() == ' ') essence.remove_suffix(1);
  return std::string(essence.substr(0, ipc::kMaxWorkerMimeType));
}

}  // namespace

bool Page::connectShared(const bindings::SharedRequest& request, std::shared_ptr<bindings::PortEnd> end, std::function<void()> onFailed) {
  if (!host_.poster()) return false;
  const auto script = url::Url::parse(request.url);
  if (!script || tab_->origin == "null") return false;
  const bool isBlob = script->scheme() == "blob", isData = script->scheme() == "data";
  // The browser ends the whole tab for a script of another site than its top page, and frames of other sites
  // share this process. Such a frame gets an error. An opaque top page has no site, so it gets none either.
  // For a blob: address the origin inside it is the one that counts. A data: one has an origin of its own.
  if (!isData) {
    const auto inner = isBlob ? url::Url::parse(script->href(false).substr(std::string_view("blob:").size())) : script;
    if (!inner || tab_->site.empty() || inner->site() != tab_->site) return false;
  }
  // A data: address is decoded by the worker host, so it has to be valid here, and is limited as a source is.
  if (isData && (script->href().size() > ipc::kMaxWorkerSource || !parseDataUrl(*script))) return false;
  if (request.source && request.source->size() > ipc::kMaxWorkerSource) return false;
  // The name and the address are limited as the browser takes them: one too long is an error at the constructor.
  if (request.name.size() > ipc::kMaxWorkerName) return false;
  // The page fetches nothing for it, so its policy is checked as that of any worker: as with load(), and
  // with the same report. A forbidden one is an error at the constructor.
  ipc::StartFetch check;
  check.kind = ipc::FetchKind::Worker;
  check.url = request.url;
  if (!policies_.isEmpty()) {
    if (check.url.starts_with("http:") && policies_.upgradesRequests()) check.url.insert(4, 1, 's');
  }
  if (!isData && check.url.size() > ipc::kMaxWorkerAddress) return false;
  if (!policies_.isEmpty() && !mayLoad(check)) return false;
  ipc::ConnectWorker m{.port = 0,
                       .url = ipc::Bytes::of(check.url),
                       .name = request.name,
                       .isModule = request.isModule,
                       .credentials = static_cast<uint8_t>(static_cast<ipc::Credentials>(request.credentials))};
  // A blob: script comes along if the page still has it; a revoked one connects to a worker that runs. The
  // policies of the page are those that the worker of either inherits.
  if (isBlob && request.source) {
    m.source = ipc::Bytes::of(*request.source);
    m.mimeType = mimeEssence(request.mimeType);
  }
  // The list is always sent, even when it is empty, as the browser reads it as one.
  std::vector<ipc::PolicyText> list;
  if (isBlob || isData) {
    for (const csp::Policy& p : policies_.all()) list.push_back({.isReportOnly = p.isReportOnly(), .text = p.text()});
    // The referrer policy in force now, as a meta element added later counts too.
    m.referrerPolicy = effective(url::ReferrerPolicy::Default);
  }
  // Too many, or too large once encoded, is an error at the constructor, as a forbidden policy is.
  if (list.size() > ipc::kMaxWorkerPolicies) return false;
  const std::vector<uint8_t> encoded = ipc::encode(list);
  if (encoded.size() > ipc::kMaxWorkerPolicyBytes) return false;
  m.policies = ipc::Bytes::of(std::string(encoded.begin(), encoded.end()));
  RemotePorts& ports = host_.remotePorts();
  m.port = ports.newNumber();
  const ipc::PortId number = m.port;
  // The browser learns of the port before anything can be sent to it.
  host_.toBrowser(std::move(m));
  ports.bridge(end, number, std::move(onFailed));
  return true;
}

void Page::startAsHost(const std::string& address) {
  const auto target = url::Url::parse(address);
  if (!target || parser_) return;  // once only: a second start would replace the context in use
  url_ = target;
  kind_ = Kind::Html;
  isWorkerHost_ = true;  // its scripts run whatever its address, as an opaque one for data:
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
