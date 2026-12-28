#include "renderer/fetch_router.h"

#include <algorithm>
#include <utility>

#include "base/strings.h"
#include "url/url.h"

namespace twb::renderer {
namespace {

// What a browser asks the worker for, and how it is told of the request: the accepted types are those that loader.cc sends.
std::string acceptOf(ipc::FetchKind kind) {
  switch (kind) {
    case ipc::FetchKind::Document: return "text/html,application/xhtml+xml,application/xml;q=0.9,*/*;q=0.8";
    case ipc::FetchKind::Image: return "image/avif,image/webp,image/png,image/svg+xml,image/*;q=0.8,*/*;q=0.5";
    case ipc::FetchKind::Stylesheet: return "text/css,*/*;q=0.1";
    default: return "*/*";
  }
}

std::string destinationOf(ipc::FetchKind kind) {
  switch (kind) {
    case ipc::FetchKind::Image: return "image";
    case ipc::FetchKind::Stylesheet: return "style";
    case ipc::FetchKind::Font: return "font";
    case ipc::FetchKind::Script:
    case ipc::FetchKind::Module: return "script";
    case ipc::FetchKind::Worker: return "worker";
    case ipc::FetchKind::Document: return "iframe";
    case ipc::FetchKind::Fetch:
    case ipc::FetchKind::Report: return "";
  }
  return "";
}

}  // namespace

FetchRouter::FetchRouter(Hooks hooks) : hooks_(std::move(hooks)) {}

FetchRouter::~FetchRouter() = default;

bool FetchRouter::isTooLong(const ipc::StartFetch& request) {
  size_t size = request.url.size() + request.method.size() + request.nonce.size() + request.integrity.size();
  for (const ipc::HttpHeader& h : request.headers) size += h.name.size() + h.value.size() + 8;
  return size >= ipc::kMaxMessageSize / 2;
}

bool FetchRouter::makesDocument(const ipc::StartFetch& request) {
  return request.kind == ipc::FetchKind::Document || request.kind == ipc::FetchKind::Worker;
}

bool FetchRouter::isFrame(const ipc::StartFetch& request) { return request.kind == ipc::FetchKind::Document && request.frame != 0; }

// ---- The way of a request ----

bool FetchRouter::send(Entry& e, std::optional<ipc::Bytes> answer) {
  ipc::StartFetch m = std::move(e.request);
  if (e.body) {
    auto body = ipc::RequestBody::of(*e.body);
    if (!body) return false;
    m.body.clear();
    m.body.push_back(std::move(*body));
  }
  if (answer) m.answer.push_back(std::move(*answer));
  m.fetch = e.network = ++lastNetwork_;
  e.stage = Stage::Sent;
  byNetwork_[e.network] = e.page;
  if (makesDocument(m)) sentDocument_ = std::max(sentDocument_, m.frame);
  hooks_.toNetwork(std::move(m));
  return true;
}

bool FetchRouter::takeBody(Entry& e) {
  if (e.request.body.empty()) return true;
  auto content = e.request.body[0].take();
  e.request.body.clear();
  // Checked now, as a body that cannot be made again would fail the request later.
  if (!content || !ipc::RequestBody::of(*content)) return false;
  e.body = std::move(*content);
  return true;
}

void FetchRouter::ask(Entry& e) {
  const auto encoded = ipc::encode(*e.head);
  const std::string& url = e.request.url;
  const auto parsed = url::Url::parse(url);
  // The browser only takes addresses of http(s) that fit; anything else is loaded by the network, which answers as usual.
  if (!parsed || !parsed->isHttp() || encoded.size() > ipc::kMaxServiceFetchHead || url.size() > ipc::kMaxServiceFetchUrl) {
    e.head.reset();
    if (!send(e)) failLater(e.page, "the request body cannot be read");
    return;
  }
  e.stage = Stage::Queued;
  queue_.push_back(e.page);
  pump();
}

void FetchRouter::pump() {
  while (asked_ < ipc::kMaxServiceFetches && !queue_.empty()) {
    const ipc::FetchId id = queue_.front();
    queue_.pop_front();
    const auto it = entries_.find(id);
    if (it == entries_.end() || it->second.stage != Stage::Queued) continue;
    Entry& e = it->second;
    const auto encoded = ipc::encode(*e.head);
    ipc::StartServiceFetch m{.document = e.client,
                             .request = id,
                             .frame = isFrame(e.request) ? e.request.frame : 0,
                             .url = e.request.url,
                             .head = ipc::Bytes::of(std::string(encoded.begin(), encoded.end())),
                             .body = {}};
    if (e.body) {
      auto body = ipc::RequestBody::of(*e.body);
      if (!body) {
        failLater(id, "the request body cannot be read");
        continue;
      }
      m.body.push_back(std::move(*body));
    }
    e.stage = Stage::Asked;
    e.isBrowserOpen = true;
    e.head.reset();
    ++asked_;
    hooks_.toBrowser(std::move(m));
  }
}

void FetchRouter::endBrowser(Entry& e) {
  if (!e.isBrowserOpen) return;
  e.isBrowserOpen = false;
  --asked_;
  pump();
}

std::optional<FetchRouter::Entry> FetchRouter::take(ipc::FetchId id) {
  const auto it = entries_.find(id);
  if (it == entries_.end()) return std::nullopt;
  Entry e = std::move(it->second);
  entries_.erase(it);
  if (e.network) byNetwork_.erase(e.network);
  if (e.isBrowserOpen) {
    e.isBrowserOpen = false;
    --asked_;
    hooks_.toBrowser(ipc::CancelServiceFetch{id});
    pump();
  }
  return e;
}

void FetchRouter::fail(ipc::FetchId id, std::string error) {
  if (take(id)) hooks_.toPage(ipc::ResponseEnd{id, std::move(error)});
}

void FetchRouter::failLater(ipc::FetchId id, std::string error) {
  hooks_.post([this, id, error = std::move(error)]() mutable { fail(id, std::move(error)); });
}

void FetchRouter::notifyLater(ipc::FetchId id, std::string error) {
  hooks_.post([this, id, error = std::move(error)] { hooks_.toPage(ipc::ResponseEnd{id, error}); });
}

// ---- Requests of the page ----

ipc::FetchId FetchRouter::fetch(ipc::StartFetch request) {
  const ipc::FetchId id = ++lastPage_;
  Entry& e = entries_[id];
  e.page = id;
  e.request = std::move(request);
  if (isTooLong(e.request)) {
    failLater(id, "the request is too long");
  } else if (!send(e)) {
    failLater(id, "the request body cannot be read");
  }
  return id;
}

ipc::FetchId FetchRouter::fetchFor(ipc::DocumentId client, HeadOf head, ipc::StartFetch request) {
  const ipc::FetchId id = ++lastPage_;
  Entry& e = entries_[id];
  e.page = id;
  e.client = client;
  e.request = std::move(request);
  if (isTooLong(e.request)) {
    failLater(id, "the request is too long");
    return id;
  }
  const auto state = clients_.find(client);
  // A report is never asked. A frame without an origin of its own is never asked either: a service worker serves only the
  // origin it is of, and the browser cannot tell such a frame apart. A document that is not known to the browser, or has no
  // controller, has nothing to ask; a frame is asked whenever its parent is known, since the browser looks for the worker by
  // the address of the frame.
  if (e.request.kind == ipc::FetchKind::Report || e.request.isOpaque || state == clients_.end() ||
      (state->second == Controlled::No && !isFrame(e.request))) {
    if (!send(e)) failLater(id, "the request body cannot be read");
    return id;
  }
  e.head = head(e.request);
  if (!takeBody(e)) {
    failLater(id, "the request body cannot be read");
    return id;
  }
  if (state->second == Controlled::Waiting && !isFrame(e.request)) {
    e.stage = Stage::Waiting;
    held_[client].push_back(id);
    return id;
  }
  ask(e);
  return id;
}

void FetchRouter::cancel(ipc::FetchId id) {
  const auto it = entries_.find(id);
  if (it == entries_.end() || it->second.isPageDone || it->second.isOrphan) return;
  const auto e = take(id);
  if (e && e->network) hooks_.toNetwork(ipc::CancelFetch{e->network});
}

void FetchRouter::setControlled(ipc::DocumentId client, Controlled how) {
  clients_[client] = how;
  if (how == Controlled::Waiting) return;
  const auto held = held_.extract(client);
  if (held.empty()) return;
  for (const ipc::FetchId id : held.mapped()) {
    const auto it = entries_.find(id);
    if (it == entries_.end() || it->second.stage != Stage::Waiting) continue;
    if (how == Controlled::Yes) {
      ask(it->second);
    } else if (!send(it->second)) {
      failLater(id, "the request body cannot be read");
    }
  }
}

void FetchRouter::addDocument(const ipc::AddDocument& m) {
  sentDocument_ = std::max(sentDocument_, m.document);
  hooks_.toNetwork(m);
}

void FetchRouter::removeDocument(ipc::DocumentId document) {
  held_.erase(document);
  clients_.erase(document);
  // Those that the network process has not got yet are ended as it would end them: the requests of the document, of its
  // frames and of its workers. Those it has got are left to it.
  std::vector<ipc::FetchId> ids;
  for (const auto& [id, e] : entries_) {
    const ipc::StartFetch& r = e.request;
    if (e.stage == Stage::Sent || e.isOrphan) continue;
    const bool isOfDocument = e.client == document || r.document == document || r.parent == document;
    if (isOfDocument || (makesDocument(r) && r.frame == document)) ids.push_back(id);
  }
  // A keep-alive request goes on: one not yet asked is sent now, before the network hears that the document is gone. This is
  // first, as taking the others frees room for the queue, which would ask it.
  for (const ipc::FetchId id : ids) {
    const auto it = entries_.find(id);
    if (it == entries_.end()) continue;
    Entry& e = it->second;
    if (e.request.isKeptAlive && (e.stage == Stage::Waiting || e.stage == Stage::Queued) && !send(e)) {
      failLater(id, "the request body cannot be read");
    }
  }
  for (const ipc::FetchId id : ids) {
    const auto it = entries_.find(id);
    if (it == entries_.end() || it->second.stage == Stage::Sent) continue;
    Entry& e = it->second;
    // One that the browser is asked for runs on, without the page; a Network answer then has nowhere to go.
    if (e.request.isKeptAlive && e.stage == Stage::Asked) {
      e.isOrphan = true;
      continue;
    }
    const ipc::StartFetch& r = e.request;
    const bool notifies = makesDocument(r) && r.parent != document && r.frame != document;
    if (!take(id)) continue;
    if (notifies) notifyLater(id, "the page that wanted it is gone");
  }
  if (document <= sentDocument_) hooks_.toNetwork(ipc::RemoveDocument{document});
}

// ---- From the network process ----

// The page's number of a network fetch, if it is open.
bool FetchRouter::pageNumber(ipc::FetchId network, ipc::FetchId& page) const {
  if (network == 0) {
    page = 0;
    return true;
  }
  const auto b = byNetwork_.find(network);
  if (b == byNetwork_.end()) return false;
  page = b->second;
  return true;
}

void FetchRouter::onNetwork(ipc::ResponseStart m) {
  if (!pageNumber(m.fetch, m.fetch)) return;
  hooks_.toPage(std::move(m));
}

void FetchRouter::onNetwork(ipc::FetchProgress m) {
  if (!pageNumber(m.fetch, m.fetch)) return;
  hooks_.toPage(std::move(m));
}

void FetchRouter::onNetwork(ipc::ResponseData m) {
  // Acknowledged before the page gets it, as the page may cancel the fetch from within.
  const ipc::FetchId network = m.fetch;
  hooks_.toNetwork(ipc::DataUsed{network, static_cast<uint32_t>(m.bytes.size())});
  if (!pageNumber(network, m.fetch)) return;
  hooks_.toPage(std::move(m));
}

void FetchRouter::onNetwork(ipc::ResponseEnd m) {
  if (m.fetch == 0) {
    isPageLoading_ = false;
    return hooks_.toPage(std::move(m));
  }
  const auto b = byNetwork_.find(m.fetch);
  if (b == byNetwork_.end()) return;
  const ipc::FetchId id = b->second;
  const auto it = entries_.find(id);
  // An empty end of an answer that the browser is still sending (a download, say) ends the page's part only: the network
  // still needs the pieces, so the relay goes on until the browser ends it.
  if (it != entries_.end() && m.error.empty() && it->second.isAnswered && it->second.isBrowserOpen) {
    it->second.isPageDone = true;
    m.fetch = id;
    return hooks_.toPage(std::move(m));
  }
  // Taken first: the browser is told that it is over if it is still asked, and the page may end the fetch from within.
  if (!take(id)) return;
  m.fetch = id;
  hooks_.toPage(std::move(m));
}

void FetchRouter::onNetwork(ipc::AnswerUsed m) {
  const auto b = byNetwork_.find(m.fetch);
  if (b == byNetwork_.end()) return;
  const auto it = entries_.find(b->second);
  // After the end of the answer, the browser has nothing more to send, so it is not told of the use of the last pieces.
  if (it != entries_.end() && it->second.isBrowserOpen) hooks_.toBrowser(ipc::ServiceFetchUsed{b->second});
}

void FetchRouter::networkGone() {
  held_.clear();
  std::vector<ipc::FetchId> ids;
  for (const auto& [id, e] : entries_) ids.push_back(id);
  for (const ipc::FetchId id : ids) {
    const auto e = take(id);
    // What the page has had already, or what has no page any more, is not told of the end.
    if (e && !e->isPageDone && !e->isOrphan) hooks_.toPage(ipc::ResponseEnd{id, "network process gone"});
  }
  byNetwork_.clear();
  if (std::exchange(isPageLoading_, false)) hooks_.toPage(ipc::ResponseEnd{0, "network process gone"});
}

// ---- From the browser ----

void FetchRouter::onBrowser(ipc::ServiceFetchAnswer m) {
  const auto it = entries_.find(m.number);
  if (it == entries_.end() || it->second.stage != Stage::Asked) return;
  Entry& e = it->second;
  if (e.isOrphan) {
    // Its document is gone: the answer has nowhere to go. A response is only read, to acknowledge its pieces.
    if (m.result == ipc::ServiceFetchResult::Response) {
      e.isAnswered = true;
      return;
    }
    endBrowser(e);
    take(m.number);
    return;
  }
  switch (m.result) {
    case ipc::ServiceFetchResult::Network:
      endBrowser(e);
      if (!send(e)) fail(m.number, "the request body cannot be read");
      return;
    case ipc::ServiceFetchResult::Response:
      e.isAnswered = true;
      if (!send(e, std::move(m.head))) fail(m.number, "the request body cannot be read");
      return;
    case ipc::ServiceFetchResult::Error:
      endBrowser(e);
      fail(m.number, "the service worker failed");
      return;
  }
}

void FetchRouter::onBrowser(ipc::ServiceFetchData m) {
  const auto it = entries_.find(m.number);
  if (it == entries_.end() || !it->second.isAnswered || !it->second.isBrowserOpen) return;
  // A piece of an orphan is only acknowledged, so that the browser can send the next one.
  if (it->second.isOrphan) return hooks_.toBrowser(ipc::ServiceFetchUsed{m.number});
  if (it->second.stage != Stage::Sent) return;
  hooks_.toNetwork(ipc::AnswerData{it->second.network, std::move(m.data)});
}

void FetchRouter::onBrowser(ipc::ServiceFetchEnd m) {
  const auto it = entries_.find(m.number);
  if (it == entries_.end() || !it->second.isAnswered || !it->second.isBrowserOpen) return;
  Entry& e = it->second;
  if (e.isOrphan) {
    endBrowser(e);
    take(m.number);
    return;
  }
  if (e.stage != Stage::Sent) return;
  hooks_.toNetwork(ipc::AnswerEnd{e.network, m.isOk});
  endBrowser(e);
  // The page had its end already: the relay was all that was left.
  if (e.isPageDone) take(m.number);
}

// ---- The head ----

ipc::ServiceFetchHead serviceFetchHeadOf(const ipc::StartFetch& request, const std::string& referrer) {
  ipc::ServiceFetchHead head;
  head.method = request.method;
  head.headers = request.headers;
  // Header names are not case-sensitive.
  const bool hasAccept = std::any_of(head.headers.begin(), head.headers.end(),
                                     [](const ipc::HttpHeader& h) { return equalsIgnoreAsciiCase(h.name, "Accept"); });
  if (!hasAccept) head.headers.push_back({"Accept", acceptOf(request.kind)});
  const bool isDocument = request.kind == ipc::FetchKind::Document;
  if (isDocument && request.frame != 0) head.headers.push_back({"Upgrade-Insecure-Requests", "1"});
  // The mode that the network process gives the request, as Client::startFetch() does for each kind.
  head.mode = ipc::ServiceFetchMode::NoCors;
  switch (request.mode) {
    case ipc::RequestMode::NoCors: head.mode = ipc::ServiceFetchMode::NoCors; break;
    case ipc::RequestMode::Cors: head.mode = ipc::ServiceFetchMode::Cors; break;
    case ipc::RequestMode::SameOrigin: head.mode = ipc::ServiceFetchMode::SameOrigin; break;
  }
  switch (request.kind) {
    case ipc::FetchKind::Font: head.mode = ipc::ServiceFetchMode::Cors; break;
    case ipc::FetchKind::Module:
      if (request.mode == ipc::RequestMode::NoCors) head.mode = ipc::ServiceFetchMode::Cors;
      break;
    case ipc::FetchKind::Worker: head.mode = ipc::ServiceFetchMode::SameOrigin; break;
    case ipc::FetchKind::Document: head.mode = ipc::ServiceFetchMode::Navigate; break;
    default: break;
  }
  head.credentials = isDocument ? ipc::Credentials::Include : request.credentials;
  head.redirect = isDocument ? ipc::RedirectMode::Manual : request.redirect;
  head.cacheMode = request.cacheMode;
  head.referrerPolicy = request.referrerPolicy;
  head.referrer = referrer;
  head.destination = destinationOf(request.kind);
  head.integrity = request.integrity;
  head.isKeptAlive = request.isKeptAlive;
  head.isReload = isDocument && request.cacheMode == ipc::CacheMode::Validate;
  head.isHistory = isDocument && request.cacheMode == ipc::CacheMode::PreferCache;
  return head;
}

}  // namespace twb::renderer
