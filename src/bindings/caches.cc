#include "bindings/caches.h"

#include <cstring>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "bindings/cache_details.h"
#include "bindings/context.h"
#include "bindings/fetch.h"
#include "bindings/glue.h"
#include "bindings/objects.h"
#include "bindings/streams.h"
#include "ipc/serialize.h"

namespace twb::bindings {

using namespace js;

// The requests of one addAll, each fetched in turn; their entries are put together once all are there.
struct AddAll {
  std::shared_ptr<CacheSession> session;
  uint32_t cache = 0;
  std::shared_ptr<js::Handle<js::Object>> owner;  // the Cache object, which must not be collected before the put is sent
  std::shared_ptr<js::Handle<PromiseObject>> result;
  std::vector<ipc::CachePut> entries;
  size_t pending = 0;
};


// In fetch.cc: what fetch() and new Request() make of their arguments, and the body read as a Blob.
Request* Request_new(Context& c, Value input, Value init);
Value consume(Context& c, BodyObject& b, BodyObject::Form form);

namespace {

using ipc::CacheOp;

// ---- Bytes and values ----

std::string bytesOf(const std::vector<uint8_t>& v) {
  return std::string(reinterpret_cast<const char*>(v.data()), v.size());
}

std::span<const uint8_t> spanOf(const std::string& s) {
  return {reinterpret_cast<const uint8_t*>(s.data()), s.size()};
}

std::string withoutFragment(const std::string& url) {
  const size_t hash = url.find('#');
  return hash == std::string::npos ? url : url.substr(0, hash);
}

// A DOMException, as a value.
Value exceptionOf(Context& c, const char* name, const std::string& message) { return toJs(c, c.domException(name, message)); }

// A name as the messages carry it: UTF-16, as it is, lone surrogates included.
bool nameOf(Context& c, Value v, std::vector<ipc::Bytes>& out) {
  js::String* s = js::toString(c.vm(), v);
  if (c.vm().hasException()) return false;
  const std::u16string text = s->toU16();
  if (text.size() * sizeof(char16_t) > ipc::kMaxCacheName) {
    domError(c, "QuotaExceededError", "the name is too long");
    return false;
  }
  out.push_back(ipc::Bytes::of(std::string(reinterpret_cast<const char*>(text.data()), text.size() * sizeof(char16_t))));
  return true;
}

// The options of a match: a dictionary, which may be missing.
struct Options {
  bool ignoreSearch = false, ignoreMethod = false, ignoreVary = false;
};
bool optionsOf(Context& c, Value v, Options& o) {
  if (v.isUndefined() || v.isNull()) return true;
  if (!v.isObject()) {
    typeError(c, "the options are not an object");
    return false;
  }
  VM& vm = c.vm();
  o.ignoreSearch = js::toBoolean(member(vm, v, "ignoreSearch"));
  o.ignoreMethod = js::toBoolean(member(vm, v, "ignoreMethod"));
  o.ignoreVary = js::toBoolean(member(vm, v, "ignoreVary"));
  return !vm.hasException();
}

// The request that a method is given: a Request, or what one is made of (its URL, usually).
Request* requestOf(Context& c, Value v) {
  Request* r = Request_new(c, v, Value());
  return c.vm().hasException() ? nullptr : r;
}

std::vector<ipc::CachedHeader> headersOf(const Headers* headers) {
  std::vector<ipc::CachedHeader> out;
  if (!headers) return out;
  for (const HttpHeader& h : headers->list) out.push_back({h.name, h.value});
  return out;
}

Headers* makeHeaders(Context& c, const std::vector<ipc::CachedHeader>& list, Headers::Guard guard) {
  Headers* headers = c.make<Headers>(Id::Headers);
  headers->guard = guard;
  for (const ipc::CachedHeader& h : list) headers->list.push_back({h.name, h.value});
  return headers;
}

// The headers of a response as the cache keeps them: those that an opaque response hides are kept too.
std::vector<ipc::CachedHeader> cachedHeadersOf(const std::vector<HttpHeader>& list) {
  std::vector<ipc::CachedHeader> out;
  for (const HttpHeader& h : list) out.push_back({h.name, h.value});
  return out;
}

// The Vary of a response: all the values of the header, with commas between them. Empty if there is none. Of an
// opaque response, the Vary is the one it hides, as the entry keeps it.
std::string varyOf(const Response* r) {
  std::string vary;
  const std::vector<HttpHeader> none;
  const std::vector<HttpHeader>& list = r->hidden ? r->hidden->headers : r->headers ? r->headers->list : none;
  for (const HttpHeader& h : list) {
    if (h.name != "vary") continue;
    vary += vary.empty() ? h.value : ", " + h.value;
  }
  return vary;
}

// Whether a Vary names everything: `*` among its names.
bool varyAll(const std::string& vary) {
  size_t at = 0;
  while (at <= vary.size()) {
    size_t comma = vary.find(',', at);
    if (comma == std::string::npos) comma = vary.size();
    std::string token = vary.substr(at, comma - at);
    while (!token.empty() && (token.front() == ' ' || token.front() == '\t')) token.erase(0, 1);
    while (!token.empty() && (token.back() == ' ' || token.back() == '\t')) token.pop_back();
    if (token == "*") return true;
    at = comma + 1;
  }
  return false;
}

// The query of a match: the request, with what the options ignore.
bool queryOf(Context& c, const Request* r, const Options& o, std::vector<ipc::Bytes>& out) {
  ipc::CacheQuery q;
  q.url = withoutFragment(r->url);
  q.method = r->method;
  q.headers = headersOf(r->headers);
  q.ignoresSearch = o.ignoreSearch;
  q.ignoresMethod = o.ignoreMethod;
  q.ignoresVary = o.ignoreVary;
  std::string bytes = encodeCacheQuery(q);
  if (bytes.empty()) {
    domError(c, "QuotaExceededError", "the request is too large");
    return false;
  }
  out.push_back(ipc::Bytes::of(std::move(bytes)));
  return true;
}

// ---- Entries ----

// Why a request or a response may not be put: the error that it throws, as a name and a message.
struct Refusal {
  const char* name;
  std::string message;
};

// The head of the entry of a request and a response, after the rules that a put has (GET, http(s), not 206, no Vary: *).
std::optional<Refusal> headOf(const Request* request, Response* response, ipc::CachePut& entry) {
  if (request->method != "GET") return Refusal{"TypeError", "only GET requests can be put in a cache"};
  if (!request->url.starts_with("http://") && !request->url.starts_with("https://")) {
    return Refusal{"TypeError", "only http and https requests can be put in a cache"};
  }
  if ((response->hidden ? response->hidden->status : response->status) == 206) return Refusal{"TypeError", "a partial response cannot be put in a cache"};
  const std::string vary = varyOf(response);
  if (varyAll(vary)) return Refusal{"TypeError", "a response with Vary: * cannot be put in a cache"};

  CacheDetails details;
  details.type = response->type;
  details.url = response->url;
  details.statusText = response->statusText;
  details.status = response->status;
  details.redirected = response->isRedirected;
  details.headers = headersOf(response->headers);
  details.mode = request->mode;
  details.credentials = request->credentials;
  details.cache = request->cache;
  details.redirect = request->redirect;
  details.referrer = request->referrer;
  details.referrerPolicy = request->referrerPolicy;
  details.integrity = request->integrity;
  details.keepalive = request->isKeptAlive;
  details.destination = request->destination;
  details.isReload = request->isReload;
  details.isHistory = request->isHistory;
  if (const OpaqueHold* held = response->hidden.get()) {
    details.hidden = {.isHeld = true,
                      .url = held->url,
                      .statusText = held->statusText,
                      .location = held->location,
                      .status = held->status,
                      .redirected = held->isRedirected,
                      .headers = cachedHeadersOf(held->headers)};
  }

  ipc::CachedHead head;
  head.url = request->url;  // with the fragment: the browser leaves it out when it compares, and keys() gives it back
  head.method = request->method;
  head.headers = headersOf(request->headers);
  head.vary = vary;
  head.details = encodeCacheDetails(details);
  const std::string headBytes = bytesOf(ipc::encode(head));
  if (head.details.empty() || headBytes.size() > ipc::kMaxCacheHead) return Refusal{"QuotaExceededError", "the response is too large"};
  entry.head = ipc::Bytes::of(headBytes);
  return std::nullopt;
}

void raise(Context& c, const Refusal& r) {
  if (std::string_view(r.name) == "TypeError") return typeError(c, r.message);
  domError(c, r.name, r.message);
}

Value refusalValue(Context& c, const Refusal& r) {
  if (std::string_view(r.name) == "TypeError") return toJs(c, c.vm().makeError(ErrorType::TypeError, r.message));
  return exceptionOf(c, r.name, r.message);
}

// ---- Results ----

// A result of the browser, as the page reads it.
struct Found {
  ipc::CachedHead head;
  CacheDetails details;
  bool hasBody = false;
  std::string body;
};

// Nothing if the result is damaged: it comes from the browser, and is checked as hostile input.
std::optional<Found> decodeFound(const ipc::CacheFound& f) {
  Found out;
  const auto headBytes = f.head.take(ipc::kMaxCacheHead);
  if (!headBytes) return std::nullopt;
  auto head = ipc::decode<ipc::CachedHead>(spanOf(*headBytes));
  if (!head) return std::nullopt;
  auto details = decodeCacheDetails(head->details);
  if (!details) return std::nullopt;
  out.head = std::move(*head);
  out.details = std::move(*details);
  if (f.body.size() > 1) return std::nullopt;
  if (f.body.size() == 1) {
    auto body = f.body[0].take(ipc::kMaxCacheBody);
    if (!body) return std::nullopt;
    out.hasBody = true;
    out.body = std::move(*body);
  }
  return out;
}

Response* responseOf(Context& c, Found& f) {
  Response* r = c.make<Response>(Id::Response);
  r->type = f.details.type;
  r->url = f.details.url;
  r->statusText = f.details.statusText;
  r->status = f.details.status;
  r->isRedirected = f.details.redirected;
  r->headers = makeHeaders(c, f.details.headers, Headers::Guard::Immutable);
  if (f.details.hidden.isHeld) {
    // What the opaque response hides comes back as a stream, which holds the body as it was put.
    const HiddenDetails& h = f.details.hidden;
    auto held = std::make_shared<OpaqueHold>();
    held->url = h.url;
    held->statusText = h.statusText;
    held->location = h.location;
    held->status = h.status;
    held->isRedirected = h.redirected;
    for (const ipc::CachedHeader& one : h.headers) held->headers.push_back({one.name, one.value});
    if (f.hasBody) {
      held->stream = makeByteStream(c, {}, {});
      static_cast<ByteController*>(held->stream->controller)->enqueueBytes(c, f.body);
      finishBytes(c, *held->stream);
    }
    r->hidden = held;
    return r;
  }
  if (f.hasBody) {
    r->body = Content(std::move(f.body));
    r->hasBody = true;
  }
  return r;
}

Request* requestOfKey(Context& c, const Found& f) {
  Request* r = c.make<Request>(Id::Request);
  r->method = f.head.method;
  r->url = f.head.url;
  r->mode = f.details.mode;
  r->credentials = f.details.credentials;
  r->cache = f.details.cache;
  r->redirect = f.details.redirect;
  r->referrer = f.details.referrer;
  r->referrerPolicy = f.details.referrerPolicy;
  r->integrity = f.details.integrity;
  r->isKeptAlive = f.details.keepalive;
  r->destination = f.details.destination;
  r->isReload = f.details.isReload;
  r->isHistory = f.details.isHistory;
  r->headers = makeHeaders(c, f.head.headers, Headers::Guard::Request);
  r->signal = c.make<AbortSignal>(Id::AbortSignal);
  return r;
}

// The DOMException of an error of the browser.
Value errorOf(Context& c, ipc::CacheError error) {
  switch (error) {
    case ipc::CacheError::Quota: return exceptionOf(c, "QuotaExceededError", "the caches are full");
    case ipc::CacheError::Invalid: return exceptionOf(c, "InvalidStateError", "two entries of one put match each other");
    case ipc::CacheError::Gone: return exceptionOf(c, "UnknownError", "the caches were cleared");
    default: return exceptionOf(c, "UnknownError", "the caches cannot be used");
  }
}

// ---- Calls ----

// One call that waits for the browser. Its results gather here until its answer comes.
struct Pending {
  bool isPut = false;
  CacheOp op = CacheOp::Open;
  std::shared_ptr<CacheSession> session;
  std::shared_ptr<js::Handle<PromiseObject>> promise;
  std::vector<std::shared_ptr<const ipc::CacheFound>> found;
};

void finish(Context& c, Pending& p, const ipc::CacheAnswer& a);

// Results come to the context that asked, as its own tasks. Once the context has ended, nothing does.
CacheHandler handlerFor(const std::shared_ptr<Pending>& p) {
  CacheHandler h;
  const std::weak_ptr<CacheSession> alive = p->session;
  h.onFound = [p, alive](std::shared_ptr<const ipc::CacheFound> f) {
    const auto s = alive.lock();
    if (!s || s->ended) return;
    p->found.push_back(std::move(f));
  };
  h.onAnswer = [p, alive](const ipc::CacheAnswer& a) {
    const auto s = alive.lock();
    if (!s || s->ended) return;
    Context& c = *s->context;
    {
      // Around the settling, so that the reactions of the promise run before the entry ends. Nothing of the context is
      // used after it: those reactions may remove the frame.
      const Context::Entry entry(c);
      finish(c, *p, a);
    }
  };
  return h;
}

// Settles the promise of one call with the browser's answer.
void finish(Context& c, Pending& p, const ipc::CacheAnswer& a) {
  VM& vm = c.vm();
  PromiseObject* promise = p.promise->get();
  if (!promise) return;
  if (a.error != ipc::CacheError::None) return rejectPromise(vm, promise, errorOf(c, a.error));
  if (p.isPut) return resolvePromise(vm, promise, Value());
  switch (p.op) {
    case CacheOp::Open: {
      if (a.cache == 0) return rejectPromise(vm, promise, exceptionOf(c, "UnknownError", "the cache is missing"));
      Cache* cache = c.make<Cache>(Id::Cache, p.session, a.cache);
      return resolvePromise(vm, promise, toJs(c, cache));
    }
    case CacheOp::Has:
    case CacheOp::Delete:
    case CacheOp::Remove: return resolvePromise(vm, promise, toJs(c, a.value));
    case CacheOp::Names: {
      const auto raw = a.names.take(ipc::kMaxCacheList);
      const auto list = raw ? ipc::decode<std::vector<std::string>>(spanOf(*raw)) : std::nullopt;
      if (!list) return rejectPromise(vm, promise, exceptionOf(c, "UnknownError", "the names cannot be read"));
      js::Array* names = vm.array();
      for (const std::string& name : *list) {
        if (name.size() % sizeof(char16_t) != 0) return rejectPromise(vm, promise, exceptionOf(c, "UnknownError", "a name is damaged"));
        std::u16string text(name.size() / sizeof(char16_t), u'\0');
        if (!text.empty()) std::memcpy(text.data(), name.data(), name.size());
        names->push(vm.string(std::u16string_view(text)));
      }
      return resolvePromise(vm, promise, toJs(c, static_cast<const js::Object*>(names)));
    }
    case CacheOp::Match:
    case CacheOp::MatchAll:
    case CacheOp::Keys: {
      js::Array* list = p.op == CacheOp::Match ? nullptr : vm.array();
      for (const auto& f : p.found) {
        auto found = decodeFound(*f);
        if (!found) return rejectPromise(vm, promise, exceptionOf(c, "UnknownError", "an entry is damaged"));
        if (p.op == CacheOp::Match) return resolvePromise(vm, promise, toJs(c, responseOf(c, *found)));
        const Wrapper* item = p.op == CacheOp::Keys ? static_cast<const Wrapper*>(requestOfKey(c, *found))
                                                    : static_cast<const Wrapper*>(responseOf(c, *found));
        list->push(toJs(c, item));
      }
      if (p.op == CacheOp::Match) return resolvePromise(vm, promise, Value());
      return resolvePromise(vm, promise, toJs(c, static_cast<const js::Object*>(list)));
    }
    default: return rejectPromise(vm, promise, exceptionOf(c, "UnknownError", "the answer is unknown"));
  }
}

// Remembers a promise that waits for the browser, so that the session can drop it when the context ends.
void waitingFor(CacheSession& session, const std::shared_ptr<js::Handle<PromiseObject>>& promise) {
  if (session.waiting.size() >= 64) {
    std::erase_if(session.waiting, [](const std::weak_ptr<js::Handle<PromiseObject>>& w) { return w.expired(); });
  }
  session.waiting.push_back(promise);
}

// Sends entries to one cache, together, and settles `promise` with the answer.
void sendPut(const std::shared_ptr<CacheSession>& session, uint32_t cache, std::vector<ipc::CachePut> entries,
             const std::shared_ptr<js::Handle<PromiseObject>>& promise) {
  auto p = std::make_shared<Pending>();
  p->isPut = true;
  p->session = session;
  p->promise = promise;
  for (ipc::CachePut& e : entries) {
    e.cache = cache;
    e.count = static_cast<uint32_t>(entries.size());
  }
  waitingFor(*session, promise);
  session->client->put(std::move(entries), handlerFor(p));
}

// Asks the browser and returns the promise of the answer. Nothing is sent if the origin is opaque.
Value ask(Context& c, CacheOp op, ipc::CacheCall call) {
  const std::shared_ptr<CacheSession>& session = c.caches().session();
  if (!session->client) {
    domError(c, "SecurityError", "the caches are not available to this origin");
    return {};
  }
  auto p = std::make_shared<Pending>();
  p->op = op;
  p->session = session;
  p->promise = std::make_shared<js::Handle<PromiseObject>>(c.vm(), newPromise(c.vm()));
  waitingFor(*session, p->promise);
  call.op = op;
  call.origin = c.origin();
  session->client->call(std::move(call), handlerFor(p));
  return toJs(c, static_cast<const js::Object*>(p->promise->get()));
}

// ---- add and addAll ----

// The add is over with an error: its promise is rejected, and what the others fetch is not put.
void failAdd(Context& c, uint32_t id, Value error) {
  auto& adds = c.caches().adds();
  const auto it = adds.find(id);
  if (it == adds.end()) return;
  const auto add = it->second;
  adds.erase(it);
  rejectPromise(c.vm(), add->result->get(), error);
}

// A request whose signal is aborted fails its batch with the reason, whenever that happens. An aborted one fails now.
void watchSignal(Context& c, const std::shared_ptr<CacheSession>& session, uint32_t id, const Request* request) {
  AbortSignal* signal = request->signal;
  if (!signal) return;
  if (signal->isAborted) return failAdd(c, id, signal->reason);
  // The algorithm keeps the signal; the session is looked at again, as the context may have ended.
  const std::weak_ptr<CacheSession> alive = session;
  signal->algorithms.push_back({toJs(c, static_cast<const js::Object*>(signal)), [alive, id, signal] {
    const auto s = alive.lock();
    if (!s || s->ended) return;
    Context& context = *s->context;
    const Context::Entry entry(context);
    failAdd(context, id, signal->reason);
  }});
}

// The entry of one request is there. When the last one is, all of them are put.
void store(Context& c, uint32_t id, uint32_t index, ipc::CachePut&& entry) {
  auto& adds = c.caches().adds();
  const auto it = adds.find(id);
  if (it == adds.end()) return;
  const auto add = it->second;
  add->entries[index] = std::move(entry);
  if (--add->pending > 0) return;
  adds.erase(it);
  sendPut(add->session, add->cache, std::move(add->entries), add->result);
}

// Captured: the add, the index, and a pair of the request and the response.
Value onBlob(VM& vm, Args& args) {
  Context& c = Context::of(vm);
  const auto id = static_cast<uint32_t>(captured(args, 0).asNumber());
  const auto index = static_cast<uint32_t>(captured(args, 1).asNumber());
  auto* pair = static_cast<js::Array*>(captured(args, 2).asObject());
  auto* request = static_cast<Request*>(pair->elements()[0].asObject());
  auto* response = static_cast<Response*>(pair->elements()[1].asObject());
  auto* blob = static_cast<Blob*>(native(c, args[0], Id::Blob));
  if (!blob) return failAdd(c, id, toJs(c, vm.makeError(ErrorType::TypeError, "the body cannot be read"))), Value();
  const auto text = readAll(c, blob->content);
  if (!text) return failAdd(c, id, vm.takeException()), Value();
  ipc::CachePut entry;
  if (auto refusal = headOf(request, response, entry)) return failAdd(c, id, refusalValue(c, *refusal)), Value();
  if (text->size() > ipc::kMaxCacheBody) return failAdd(c, id, exceptionOf(c, "QuotaExceededError", "the response is too large")), Value();
  if (response->hasBody) entry.body.push_back(ipc::Bytes::of(std::string(*text)));
  store(c, id, index, std::move(entry));
  return {};
}

// Captured: the add, the index and the pair of the request and the response, as for onBlob. The bytes are those that an
// opaque response hides; they are read as a Uint8Array.
Value onHeldBytes(VM& vm, Args& args) {
  Context& c = Context::of(vm);
  const auto id = static_cast<uint32_t>(captured(args, 0).asNumber());
  const auto index = static_cast<uint32_t>(captured(args, 1).asNumber());
  auto* pair = static_cast<js::Array*>(captured(args, 2).asObject());
  auto* request = static_cast<Request*>(pair->elements()[0].asObject());
  auto* response = static_cast<Response*>(pair->elements()[1].asObject());
  std::span<uint8_t> bytes;
  if (!js::bytesOf(args[0], bytes)) return failAdd(c, id, toJs(c, vm.makeError(ErrorType::TypeError, "the body cannot be read"))), Value();
  ipc::CachePut entry;
  if (auto refusal = headOf(request, response, entry)) return failAdd(c, id, refusalValue(c, *refusal)), Value();
  if (bytes.size() > ipc::kMaxCacheBody) return failAdd(c, id, exceptionOf(c, "QuotaExceededError", "the response is too large")), Value();
  if (!bytes.empty()) entry.body.push_back(ipc::Bytes::of(std::string(reinterpret_cast<const char*>(bytes.data()), bytes.size())));
  store(c, id, index, std::move(entry));
  return {};
}

// The reason of the body, or of the fetch, is the reason of the batch: it is passed on as it is.
Value onFailed(VM& vm, Args& args) {
  failAdd(Context::of(vm), static_cast<uint32_t>(captured(args, 0).asNumber()), args[0]);
  return {};
}

// Reads the body of one response as a Blob, which shares its content, and stores the entry once it is there. Those
// that cannot be put fail the batch. consume() refuses a body that is used or locked, and passes on a stream's error.
void readEntry(Context& c, uint32_t id, uint32_t index, Request* request, Response* response) {
  VM& vm = c.vm();
  if (!c.caches().adds().count(id)) return;  // failed already, for example by an abort
  ipc::CachePut entry;
  if (auto refusal = headOf(request, response, entry)) return failAdd(c, id, refusalValue(c, *refusal));
  // What an opaque response hides is read from its stream, as the body of a response that is still loading would be.
  const bool isHeld = response->hidden && response->hidden->stream;
  if (!response->hasBody && !isHeld) return store(c, id, index, std::move(entry));
  js::Array* pair = vm.array();
  pair->push(toJs(c, static_cast<const js::Object*>(request)));
  pair->push(toJs(c, static_cast<const js::Object*>(response)));
  if (isHeld) {
    auto* held = static_cast<PromiseObject*>(readAllBytes(c, *response->hidden->stream));
    thenNative(vm, held, onHeldBytes, onFailed, {Value::number(id), Value::number(index), toJs(c, static_cast<const js::Object*>(pair))});
    return;
  }
  auto* read = static_cast<PromiseObject*>(consume(c, *response, BodyObject::Form::Blob).asObject());
  thenNative(vm, read, onBlob, onFailed, {Value::number(id), Value::number(index), toJs(c, static_cast<const js::Object*>(pair))});
}

// Captured: the add and the index. The request and the response are the argument, as a pair.
Value onFetched(VM& vm, Args& args) {
  Context& c = Context::of(vm);
  const auto id = static_cast<uint32_t>(captured(args, 0).asNumber());
  const auto index = static_cast<uint32_t>(captured(args, 1).asNumber());
  auto* pair = static_cast<js::Array*>(captured(args, 2).asObject());
  auto* request = static_cast<Request*>(pair->elements()[0].asObject());
  auto* response = static_cast<Response*>(native(c, args[0], Id::Response));
  if (!response || response->status < 200 || response->status > 299) {
    return failAdd(c, id, toJs(c, vm.makeError(ErrorType::TypeError, "a request did not give an ok response"))), Value();
  }
  readEntry(c, id, index, request, response);
  return {};
}

// The fetch's own reason is passed on, as it is.
Value onFetchFailed(VM& vm, Args& args) { return onFailed(vm, args); }

// The values of an array, in order.
std::vector<Value> valuesOf(js::Array* a) {
  std::vector<Value> out;
  for (size_t k = 0; k < a->elements().size(); ++k) out.push_back(a->elements()[k]);
  return out;
}

// A batch: entries that are read one by one and put together once all are there. The owner is kept alive until then.
uint32_t newBatch(Context& c, const std::shared_ptr<CacheSession>& session, Cache& owner, size_t count,
                  const std::shared_ptr<js::Handle<PromiseObject>>& result) {
  auto add = std::make_shared<AddAll>();
  add->session = session;
  add->cache = owner.number;
  add->owner = std::make_shared<js::Handle<js::Object>>(c.vm(), static_cast<js::Object*>(&owner));
  add->result = result;
  add->entries.resize(count);
  add->pending = count;
  const uint32_t id = c.caches().nextAdd()++;
  c.caches().adds()[id] = add;
  return id;
}

// add and addAll. `requests` are Request objects, kept in a JS array by the caller while this runs.
Value addAll(Context& c, Cache& owner, const std::vector<Value>& requests) {
  VM& vm = c.vm();
  const std::shared_ptr<CacheSession>& session = c.caches().session();
  if (!session->client) {
    domError(c, "SecurityError", "the caches are not available to this origin");
    return {};
  }
  auto result = std::make_shared<js::Handle<PromiseObject>>(vm, newPromise(vm));
  waitingFor(*session, result);
  if (requests.empty()) {
    resolvePromise(vm, result->get(), Value());
    return toJs(c, static_cast<const js::Object*>(result->get()));
  }
  if (requests.size() > ipc::kMaxCachePut) {
    domError(c, "QuotaExceededError", "too many requests at once");
    return {};
  }
  // Refused before anything is fetched: only GET requests of http(s) can be added.
  for (const Value& v : requests) {
    const auto* r = static_cast<const Request*>(native(c, v, Id::Request));
    if (!r || r->method != "GET") {
      typeError(c, "only GET requests can be added to a cache");
      return {};
    }
    if (!r->url.starts_with("http://") && !r->url.starts_with("https://")) {
      typeError(c, "only http and https requests can be added to a cache");
      return {};
    }
  }
  if (!native(c, toJs(c, c.global()), Id::EventTarget)) {
    typeError(c, "there is no window or worker to fetch with");
    return {};
  }
  const uint32_t id = newBatch(c, session, owner, requests.size(), result);
  for (const Value& v : requests) watchSignal(c, session, id, static_cast<const Request*>(native(c, v, Id::Request)));
  for (uint32_t i = 0; i < requests.size(); ++i) {
    if (!c.caches().adds().count(id)) break;  // one failed already
    js::Array* pair = vm.array();
    pair->push(requests[i]);
    const Value fetched = fetchRequest(c, requests[i], Value(), true);
    if (vm.hasException()) {
      failAdd(c, id, vm.takeException());
      break;
    }
    thenNative(vm, static_cast<PromiseObject*>(fetched.asObject()), onFetched, onFetchFailed,
               {Value::number(id), Value::number(i), toJs(c, static_cast<const js::Object*>(pair))});
  }
  return toJs(c, static_cast<const js::Object*>(result->get()));
}

}  // namespace

// ---- Caches ----

Caches::Caches(Context& c, CacheClient* client) : session_(std::make_shared<CacheSession>()) {
  session_->context = &c;
  session_->client = client;
  storage_ = c.make<Plain>(Id::CacheStorage);
}

Caches::~Caches() { end(); }

void Caches::trace(js::Tracer& t) { t.visit(storage_); }

void Caches::end() {
  if (session_->ended) return;
  session_->ended = true;
  // Each open cache is released once; a Cache object that is collected later sends nothing more.
  for (Cache* cache : session_->open) {
    if (cache->released) continue;
    cache->released = true;
    if (session_->client) session_->client->release(cache->number);
  }
  session_->open.clear();
  // The promises that wait for the browser are dropped by their handles; the handlers keep only the pending state.
  for (const auto& w : session_->waiting) {
    if (const auto h = w.lock()) h->reset(nullptr);
  }
  session_->waiting.clear();
  adds_.clear();
}

Cache::Cache(js::Shape* shape, Id i, std::shared_ptr<CacheSession> s, ipc::CacheId n) : Wrapper(shape, i), session(std::move(s)), number(n) {
  session->open.insert(this);
}

Cache::~Cache() {
  session->open.erase(this);
  if (released || session->ended || !session->client) return;
  released = true;
  session->client->release(number);
}

Caches& Context::caches() {
  if (!caches_) caches_ = std::make_shared<Caches>(*this, client().cacheClient());
  return *caches_;
}

// ---- The interface ----

Plain* CacheGlobal_caches(Context& c, EventTarget&) { return c.caches().storage(); }

Value CacheStorage_match(Context& c, Plain&, Value request, Value options) {
  Options o;
  if (!optionsOf(c, options, o)) return {};
  ipc::CacheCall call;
  Request* r = requestOf(c, request);
  if (!r || !queryOf(c, r, o, call.query)) return {};
  // The option cacheName: one name, even an empty one, which is the only cache that is looked in.
  if (options.isObject()) {
    const Value name = member(c.vm(), options, "cacheName");
    if (c.vm().hasException()) return {};
    if (!name.isUndefined() && !nameOf(c, name, call.name)) return {};
  }
  return ask(c, CacheOp::Match, std::move(call));
}

Value CacheStorage_has(Context& c, Plain&, Value name) {
  ipc::CacheCall call;
  if (!nameOf(c, name, call.name)) return {};
  return ask(c, CacheOp::Has, std::move(call));
}

Value CacheStorage_open(Context& c, Plain&, Value name) {
  ipc::CacheCall call;
  if (!nameOf(c, name, call.name)) return {};
  return ask(c, CacheOp::Open, std::move(call));
}

Value CacheStorage_delete(Context& c, Plain&, Value name) {
  ipc::CacheCall call;
  if (!nameOf(c, name, call.name)) return {};
  return ask(c, CacheOp::Delete, std::move(call));
}

Value CacheStorage_keys(Context& c, Plain&) { return ask(c, CacheOp::Names, ipc::CacheCall{}); }

Value Cache_match(Context& c, Cache& self, Value request, Value options) {
  Options o;
  if (!optionsOf(c, options, o)) return {};
  Request* r = requestOf(c, request);
  if (!r) return {};
  ipc::CacheCall call;
  call.cache = self.number;
  if (!queryOf(c, r, o, call.query)) return {};
  return ask(c, CacheOp::Match, std::move(call));
}

Value Cache_matchAll(Context& c, Cache& self, Value request, Value options) {
  Options o;
  if (!optionsOf(c, options, o)) return {};
  ipc::CacheCall call;
  call.cache = self.number;
  if (!request.isUndefined()) {
    Request* r = requestOf(c, request);
    if (!r || !queryOf(c, r, o, call.query)) return {};
  }
  return ask(c, CacheOp::MatchAll, std::move(call));
}

Value Cache_keys(Context& c, Cache& self, Value request, Value options) {
  Options o;
  if (!optionsOf(c, options, o)) return {};
  ipc::CacheCall call;
  call.cache = self.number;
  if (!request.isUndefined()) {
    Request* r = requestOf(c, request);
    if (!r || !queryOf(c, r, o, call.query)) return {};
  }
  return ask(c, CacheOp::Keys, std::move(call));
}

Value Cache_delete(Context& c, Cache& self, Value request, Value options) {
  Options o;
  if (!optionsOf(c, options, o)) return {};
  Request* r = requestOf(c, request);
  if (!r) return {};
  ipc::CacheCall call;
  call.cache = self.number;
  if (!queryOf(c, r, o, call.query)) return {};
  return ask(c, CacheOp::Remove, std::move(call));
}

Value Cache_put(Context& c, Cache& self, Value request, Value response) {
  Request* r = requestOf(c, request);
  if (!r) return {};
  auto* res = static_cast<Response*>(native(c, response, Id::Response));
  if (!res) {
    typeError(c, "the response is not a Response");
    return {};
  }
  // The rules of the head first; the body is read after them, as a batch of one entry.
  ipc::CachePut probe;
  if (auto refusal = headOf(r, res, probe)) {
    raise(c, *refusal);
    return {};
  }
  const std::shared_ptr<CacheSession>& session = c.caches().session();
  if (!session->client) {
    domError(c, "SecurityError", "the caches are not available to this origin");
    return {};
  }
  auto result = std::make_shared<js::Handle<PromiseObject>>(c.vm(), newPromise(c.vm()));
  waitingFor(*session, result);
  const uint32_t id = newBatch(c, session, self, 1, result);
  watchSignal(c, session, id, r);
  readEntry(c, id, 0, r, res);
  return toJs(c, static_cast<const js::Object*>(result->get()));
}

// The request is kept in an array while the add runs, so that the collector does not take it.
Value Cache_add(Context& c, Cache& self, Value request) {
  js::Handle<js::Array> roots(c.vm(), c.vm().array());
  Request* r = requestOf(c, request);
  if (!r) return {};
  roots->push(toJs(c, static_cast<const js::Object*>(r)));
  return addAll(c, self, valuesOf(roots.get()));
}

Value Cache_addAll(Context& c, Cache& self, Value requests) {
  VM& vm = c.vm();
  js::Handle<js::Array> roots(vm, vm.array());
  const bool listed = js::iterate(vm, requests, [&](Value one) {
    Request* r = requestOf(c, one);
    if (!r) return false;
    roots->push(toJs(c, static_cast<const js::Object*>(r)));
    return true;
  });
  if (!listed || vm.hasException()) return {};
  return addAll(c, self, valuesOf(roots.get()));
}

}  // namespace twb::bindings
