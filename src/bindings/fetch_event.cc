#include <algorithm>

#include "base/strings.h"
#include "bindings/context.h"
#include "bindings/fetch.h"
#include "bindings/glue.h"
#include "bindings/messages.h"
#include "bindings/objects.h"
#include "bindings/service_worker.h"
#include "bindings/streams.h"
#include "ipc/serialize.h"

// The FetchEvent of a service worker, and the answer to it. The answer goes out as one ServiceFetchAnswer, the body as
// pieces of ServiceFetchData, and one ServiceFetchEnd. The event is over (ServiceWorkerEventDone) after that, and after
// the promises that it waited for. Nothing a script can read of an opaque response goes into the event.
namespace twb::bindings {

using namespace js;

namespace {

// What one ServiceFetchData carries at most. Pieces are gathered up to this size while more of the body is there at once.
constexpr size_t kPieceSize = 64 * 1024;

std::string modeName(ipc::ServiceFetchMode mode) {
  switch (mode) {
    case ipc::ServiceFetchMode::NoCors: return "no-cors";
    case ipc::ServiceFetchMode::Cors: return "cors";
    case ipc::ServiceFetchMode::SameOrigin: return "same-origin";
    case ipc::ServiceFetchMode::Navigate: return "navigate";
  }
  return "cors";
}

std::string credentialsName(ipc::Credentials credentials) {
  switch (credentials) {
    case ipc::Credentials::Omit: return "omit";
    case ipc::Credentials::SameOrigin: return "same-origin";
    case ipc::Credentials::Include: return "include";
  }
  return "same-origin";
}

std::string redirectName(ipc::RedirectMode redirect) {
  switch (redirect) {
    case ipc::RedirectMode::Follow: return "follow";
    case ipc::RedirectMode::Error: return "error";
    case ipc::RedirectMode::Manual: return "manual";
  }
  return "follow";
}

std::string cacheName(ipc::CacheMode cache) {
  switch (cache) {
    case ipc::CacheMode::Normal: return "default";
    case ipc::CacheMode::Validate: return "no-cache";
    case ipc::CacheMode::Bypass: return "reload";
    case ipc::CacheMode::PreferCache: return "force-cache";
    case ipc::CacheMode::NoStore: return "no-store";
  }
  return "default";
}

// The policy in force is named even when the page set none: a fetch event's request has the policy that the page would use.
std::string referrerPolicyName(url::ReferrerPolicy policy) {
  switch (policy) {
    case url::ReferrerPolicy::Default: return "strict-origin-when-cross-origin";
    case url::ReferrerPolicy::NoReferrer: return "no-referrer";
    case url::ReferrerPolicy::NoReferrerWhenDowngrade: return "no-referrer-when-downgrade";
    case url::ReferrerPolicy::SameOrigin: return "same-origin";
    case url::ReferrerPolicy::Origin: return "origin";
    case url::ReferrerPolicy::StrictOrigin: return "strict-origin";
    case url::ReferrerPolicy::OriginWhenCrossOrigin: return "origin-when-cross-origin";
    case url::ReferrerPolicy::StrictOriginWhenCrossOrigin: return "strict-origin-when-cross-origin";
    case url::ReferrerPolicy::UnsafeUrl: return "unsafe-url";
  }
  return "";
}

ipc::ServiceResponseType typeOf(const std::string& type) {
  if (type == "basic") return ipc::ServiceResponseType::Basic;
  if (type == "cors") return ipc::ServiceResponseType::Cors;
  if (type == "opaque") return ipc::ServiceResponseType::Opaque;
  if (type == "opaqueredirect") return ipc::ServiceResponseType::OpaqueRedirect;
  return ipc::ServiceResponseType::Default;
}

// The request of the event. Its body is a stream when a script asks for it, as for any request.
Request* requestFor(Context& c, const std::string& url, const ipc::ServiceFetchHead& head, const std::optional<Content>& body,
                    AbortSignal* signal) {
  auto* r = c.make<Request>(Id::Request);
  r->method = head.method;
  r->url = url;
  r->mode = modeName(head.mode);
  r->credentials = credentialsName(head.credentials);
  r->cache = cacheName(head.cacheMode);
  r->redirect = redirectName(head.redirect);
  r->referrer = head.referrer;
  r->referrerPolicy = referrerPolicyName(head.referrerPolicy);
  r->integrity = head.integrity;
  r->destination = head.destination;
  r->isKeptAlive = head.isKeptAlive;
  r->isReload = head.isReload;
  r->isHistory = head.isHistory;
  r->signal = signal;
  r->headers = c.make<Headers>(Id::Headers);
  r->headers->guard = Headers::Guard::Immutable;
  for (const ipc::HttpHeader& h : head.headers) r->headers->list.push_back({toAsciiLower(h.name), h.value});
  if (body) {
    r->body = *body;
    r->hasBody = true;
  }
  return r;
}

// The head of the answer, as the browser gets it: what the script sees of the response, or what an opaque one hides.
ipc::ServiceResponseHead responseHead(const Response& r) {
  ipc::ServiceResponseHead head;
  head.type = typeOf(r.type);
  const std::string url = r.url.substr(0, r.url.find('#'));
  if (const OpaqueHold* held = r.hidden.get()) {
    head.url = held->url;
    head.status = static_cast<uint16_t>(held->status);
    head.statusText = held->statusText;
    head.isRedirected = held->isRedirected;
    head.location = held->location;
    for (const HttpHeader& h : held->headers) head.headers.push_back({h.name, h.value});
  } else {
    head.url = url;
    head.status = static_cast<uint16_t>(r.status);
    head.statusText = r.statusText;
    head.isRedirected = r.isRedirected;
    if (r.headers) {
      for (const HttpHeader& h : r.headers->list) head.headers.push_back({h.name, h.value});
    }
  }
  return head;
}

// Whether a response can be given to the browser: not used before, not locked, and not an error.
bool isUsableResponse(const Response& r) {
  return r.type != "error" && !r.isUsed && !(r.stream && (r.stream->isDisturbed || isLocked(*r.stream)));
}

}  // namespace

// The state of a fetch event that answers. It goes when its answer has ended, or when the browser stops it.
struct ServiceFetch {
  std::shared_ptr<Handle<PromiseObject>> handled;  // FetchEvent.handled
  std::shared_ptr<Handle<AbortSignal>> signal;     // of the request, aborted when the browser stops the fetch
  std::shared_ptr<Handle<ReadableStream>> stream;  // the body, if it is a stream; read as the browser takes pieces
  Content bytes;                                   // the body, if it is in memory
  uint64_t at = 0;                                 // how much of `bytes` has been taken
  std::string gathered;                            // what goes out in the next pieces, from gatheredAt on
  size_t gatheredAt = 0;                           // how much of `gathered` has gone out
  uint32_t unacked = 0;                            // pieces that the browser has not used yet
  bool isResponding = false;                       // respondWith() was called
  bool isHead = false;                             // a HEAD request: its answer has no body
  bool isReading = false;                          // a chunk of the stream is asked for
  bool isDone = false;                             // the stream has ended
};

// What waits for the next chunk of the body of an answer. Each one comes back to the worker's events, as a task of its own.
class FetchBodyChunks final : public ReadRequest {
 public:
  explicit FetchBodyChunks(uint32_t event) : event_(event) {}
  void chunk(Context& c, Value v) override { c.serviceWorkerGlobal().bodyChunk(event_, v); }
  void close(Context& c, Value) override { c.serviceWorkerGlobal().bodyEnded(event_); }
  void error(Context& c, Value) override { c.serviceWorkerGlobal().bodyFailed(event_); }

 private:
  uint32_t event_;
};

// ---- FetchEvent ----

Event* FetchEvent_new(Context& c, const std::string& type, Value init) {
  VM& vm = c.vm();
  if (!init.isObject()) return vm.throwTypeError("a FetchEvent needs a request");
  TRY(const Value request, member(vm, init, "request"));
  if (!objectOf<Request>(c, request, Id::Request)) return vm.throwTypeError("a FetchEvent needs a request");
  Event* e = Event_make(c, Id::FetchEvent, type, init);
  if (!e) return nullptr;
  std::string ids[3];
  const char* const names[3] = {"clientId", "resultingClientId", "replacesClientId"};
  for (size_t i = 0; i < 3; ++i) {
    TRY(const Value id, member(vm, init, names[i]));
    if (!id.isUndefined()) {
      TRY(ids[i], toText(vm, id));
    }
  }
  e->fields.emplace_back("request", request);
  e->fields.emplace_back("clientId", vm.string(ids[0]));
  e->fields.emplace_back("resultingClientId", vm.string(ids[1]));
  e->fields.emplace_back("replacesClientId", vm.string(ids[2]));
  e->fields.emplace_back("handled", Value(newPromise(vm)));
  PromiseObject* const preload = newPromise(vm);
  resolvePromise(vm, preload, Value());
  e->fields.emplace_back("preloadResponse", Value(preload));
  return e;
}

Request* FetchEvent_request(Context& c, Event& self) { return objectOf<Request>(c, field(c, self, "request"), Id::Request); }
Value FetchEvent_preloadResponse(Context& c, Event& self) { return field(c, self, "preloadResponse"); }
std::string FetchEvent_clientId(Context& c, Event& self) { return text(c, field(c, self, "clientId")); }
std::string FetchEvent_resultingClientId(Context& c, Event& self) { return text(c, field(c, self, "resultingClientId")); }
std::string FetchEvent_replacesClientId(Context& c, Event& self) { return text(c, field(c, self, "replacesClientId")); }
Value FetchEvent_handled(Context& c, Event& self) { return field(c, self, "handled"); }
void FetchEvent_respondWith(Context& c, Event& self, Value response) { c.serviceWorkerGlobal().respondWith(&self, response); }

// ---- The worker's side ----

void ServiceWorkerGlobal::fetch(ipc::ServiceWorkerFetch event) {
  Context::Entry entry(c_);  // the browser's task: the promises that settle here run before it returns
  const uint32_t number = event.event;
  if (running_.contains(number)) return;  // the browser numbers events once
  std::optional<ipc::ServiceFetchHead> head;
  if (const auto text = event.head.take(ipc::kMaxServiceFetchHead)) {
    head = ipc::decode<ipc::ServiceFetchHead>({reinterpret_cast<const uint8_t*>(text->data()), text->size()});
  }
  std::optional<Content> body;
  if (event.body.size() == 1) body = event.body[0].take();
  if (!head || event.body.size() > 1 || (event.body.size() == 1 && !body)) {
    // Nothing can be answered for a request that is not readable.
    client_.send(ipc::ServiceFetchAnswer{.number = number, .result = ipc::ServiceFetchResult::Error});
    client_.send(ipc::ServiceWorkerEventDone{.event = number, .isOk = false});
    return;
  }
  AbortSignal* const signal = c_.make<AbortSignal>(Id::AbortSignal);
  Request* const request = requestFor(c_, event.url, *head, body, signal);
  PromiseObject* const handled = newPromise(vm_);
  PromiseObject* const preload = newPromise(vm_);
  resolvePromise(vm_, preload, Value());
  Event* const e = c_.event(Id::FetchEvent, "fetch", false, true,
                            {{"request", Value(request)},
                             {"preloadResponse", Value(preload)},
                             {"clientId", vm_.string(event.client)},
                             {"resultingClientId", vm_.string(event.resultingClient)},
                             {"replacesClientId", vm_.string(event.replacedClient)},
                             {"handled", Value(handled)}});
  auto state = std::make_shared<ServiceFetch>();
  state->handled = std::make_shared<Handle<PromiseObject>>(vm_, handled);
  state->signal = std::make_shared<Handle<AbortSignal>>(vm_, signal);
  state->isHead = head->method == "HEAD";
  fetches_[number] = state;
  Running& running = running_[number];
  running.number = number;
  running.event = std::make_shared<Handle<Event>>(vm_, e);
  running.pending = 1;  // the answer, until it has ended
  c_.dispatch(*e, c_.window());
  const auto it = running_.find(number);
  if (it == running_.end()) return;
  it->second.isDispatched = true;
  // Without respondWith(), the browser loads the request itself, or fails it if the event was cancelled.
  if (!state->isResponding) answerWithoutResponse(number);
  finishIfOver(number);
}

void ServiceWorkerGlobal::respondWith(Event* event, Value response) {
  uint32_t number = 0;
  bool isRunning = false;
  for (const auto& [n, running] : running_) {
    if (running.event->get() == event) {
      number = n;
      isRunning = true;
    }
  }
  const auto found = isRunning ? fetches_.find(number) : fetches_.end();
  if (found == fetches_.end() || !event->isDispatching) return domError(c_, "InvalidStateError", "the event is not waiting for a response");
  const auto state = found->second;
  if (state->isResponding) return domError(c_, "InvalidStateError", "respondWith() was called already");
  state->isResponding = true;
  // No other listener may respond.
  event->isStopped = event->isStoppedNow = true;
  PromiseObject* const p = newPromise(vm_);
  resolvePromise(vm_, p, response);
  thenNative(
      vm_, p,
      [](VM& vm, Args& args) -> Value {
        Context::of(vm).serviceWorkerGlobal().answerWith(static_cast<uint32_t>(captured(args, 0).asNumber()), args[0]);
        return {};
      },
      [](VM& vm, Args& args) -> Value {
        Context::of(vm).serviceWorkerGlobal().answerFailed(static_cast<uint32_t>(captured(args, 0).asNumber()));
        return {};
      },
      {Value::number(number)});
}

void ServiceWorkerGlobal::answerWithoutResponse(uint32_t number) {
  const auto running = running_.find(number);
  if (running == running_.end()) return;
  if (running->second.event->get()->isCancelled) return answerWithError(number, "the event was cancelled, and so it cannot be answered");
  const auto found = fetches_.find(number);
  if (found == fetches_.end()) return;
  const auto state = found->second;
  // The browser loads it, as it would without a worker.
  client_.send(ipc::ServiceFetchAnswer{.number = number, .result = ipc::ServiceFetchResult::Network});
  resolvePromise(vm_, state->handled->get(), Value());
  fetches_.erase(number);
  settled(number, true);
}

void ServiceWorkerGlobal::answerWithError(uint32_t number, const std::string& message) {
  const auto found = fetches_.find(number);
  if (found == fetches_.end()) return;
  const auto state = found->second;
  client_.send(ipc::ServiceFetchAnswer{.number = number, .result = ipc::ServiceFetchResult::Error});
  rejectQuietly(c_, state->handled->get(), Value(vm_.makeError(ErrorType::TypeError, message)));
  fetches_.erase(number);
  settled(number, false);
}

void ServiceWorkerGlobal::answerFailed(uint32_t number) { answerWithError(number, "the promise given to respondWith() was rejected"); }

void ServiceWorkerGlobal::answerWith(uint32_t number, Value value) {
  const auto found = fetches_.find(number);
  if (found == fetches_.end()) return;  // stopped, or over
  const auto state = found->second;
  Response* const r = static_cast<Response*>(native(c_, value, Id::Response));
  if (!r || !isUsableResponse(*r)) return answerWithError(number, "the response cannot be used");
  const OpaqueHold* const held = r->hidden.get();
  const uint32_t status = held ? held->status : r->status;
  // The body: a stream of a response that is still loading, or its bytes; an opaque one has the held body.
  ReadableStream* stream = nullptr;
  Content bytes;
  if (!state->isHead && !hasNoBodyStatus(status)) {
    if (held) {
      stream = held->stream;
    } else if (r->stream) {
      stream = r->stream;
    } else if (r->isLoading) {
      stream = Body_body(c_, *r);
    } else if (r->hasBody) {
      bytes = r->body;
    }
  }
  if (stream && (stream->isDisturbed || isLocked(*stream))) return answerWithError(number, "the body of the response is in use");
  const ipc::ServiceResponseHead head = responseHead(*r);
  const auto encoded = ipc::encode(head);
  if (encoded.size() > ipc::kMaxServiceFetchHead) return answerWithError(number, "the response is too large");
  // The script cannot read the body after this: the browser has it now.
  r->isUsed = true;
  client_.send(ipc::ServiceFetchAnswer{.number = number,
                                       .result = ipc::ServiceFetchResult::Response,
                                       .head = ipc::Bytes::of(std::string(encoded.begin(), encoded.end()))});
  resolvePromise(vm_, state->handled->get(), Value());
  if (stream) {
    acquireReader(c_, *stream);
    stream->isDisturbed = true;
    state->stream = std::make_shared<Handle<ReadableStream>>(vm_, stream);
  }
  state->bytes = std::move(bytes);
  pumpBody(number);
}

void ServiceWorkerGlobal::pumpBody(uint32_t number) {
  for (;;) {
    const auto found = fetches_.find(number);
    if (found == fetches_.end()) return;
    const auto state = found->second;
    if (state->isReading) return;
    const bool hasWindow = state->unacked < ipc::kServiceFetchWindow;
    ReadableStream* const stream = state->stream ? state->stream->get() : nullptr;
    // What is left: a stream that has not ended, or bytes that are not all taken yet.
    const bool hasMore = stream ? !state->isDone : state->at < state->bytes.size();
    // A stream is read on while more of it is in its queue, so that small chunks go out together.
    const bool isMoreAtHand = !stream || (stream->controller && stream->controller->total() > 0);
    const size_t available = state->gathered.size() - state->gatheredAt;
    if (available > 0 && hasWindow && (available >= kPieceSize || !hasMore || !isMoreAtHand)) {
      const size_t n = std::min(available, kPieceSize);
      client_.send(ipc::ServiceFetchData{.number = number, .data = ipc::Bytes::of(state->gathered.substr(state->gatheredAt, n))});
      state->gatheredAt += n;
      // The sent part is dropped once it is at least half of what is kept, so that the copying stays in proportion.
      if (state->gatheredAt == state->gathered.size()) {
        state->gathered.clear();
        state->gatheredAt = 0;
      } else if (state->gatheredAt >= state->gathered.size() / 2) {
        state->gathered.erase(0, state->gatheredAt);
        state->gatheredAt = 0;
      }
      ++state->unacked;
      continue;
    }
    if (!hasMore && available == 0) return endAnswer(number, true);
    if (!hasWindow) return;  // goes on when the browser has used a piece
    if (stream) {
      state->isReading = true;
      readFrom(c_, *stream->reader, vm_.heap().make<FetchBodyChunks>(number));
      return;
    }
    const size_t n = std::min<uint64_t>(kPieceSize, state->bytes.size() - state->at);
    std::string part(n, '\0');
    if (!state->bytes.read(state->at, part)) return bodyFailed(number);
    state->at += n;
    state->gathered += part;
  }
}

void ServiceWorkerGlobal::bodyChunk(uint32_t number, Value chunk) {
  const auto found = fetches_.find(number);
  if (found == fetches_.end()) return;  // stopped
  found->second->isReading = false;
  const auto* const bytes = as<TypedArray>(chunk);
  // Only bytes can be sent; anything else breaks the body off.
  if (!bytes || bytes->type != ElementType::Uint8) return bodyFailed(number);
  found->second->gathered.append(reinterpret_cast<const char*>(bytes->data()), bytes->length());
  inMicrotask(c_, [](VM& vm, Args& args) -> Value {
    Context::of(vm).serviceWorkerGlobal().pumpBody(static_cast<uint32_t>(args[0].asNumber()));
    return {};
  }, Value::number(number));
}

void ServiceWorkerGlobal::bodyEnded(uint32_t number) {
  const auto found = fetches_.find(number);
  if (found == fetches_.end()) return;
  found->second->isReading = false;
  found->second->isDone = true;
  inMicrotask(c_, [](VM& vm, Args& args) -> Value {
    Context::of(vm).serviceWorkerGlobal().pumpBody(static_cast<uint32_t>(args[0].asNumber()));
    return {};
  }, Value::number(number));
}

void ServiceWorkerGlobal::bodyFailed(uint32_t number) {
  const auto found = fetches_.find(number);
  if (found == fetches_.end()) return;
  const auto state = found->second;
  state->isReading = false;
  if (state->stream && state->stream->get()->state == ReadableStream::State::Readable) {
    cancelReadable(c_, *state->stream->get(), Value())->isHandled = true;
  }
  endAnswer(number, false);
}

void ServiceWorkerGlobal::endAnswer(uint32_t number, bool isOk) {
  if (!fetches_.contains(number)) return;
  client_.send(ipc::ServiceFetchEnd{.number = number, .isOk = isOk});
  fetches_.erase(number);
  settled(number, isOk);
}

void ServiceWorkerGlobal::stopFetch(uint32_t number) {
  Context::Entry entry(c_);
  const auto found = fetches_.find(number);
  if (found == fetches_.end()) return;
  const auto state = found->second;
  fetches_.erase(found);
  // The script sees the request as aborted, and the body that is left is dropped. A promise of respondWith() that
  // settles later finds no answer to give, and so it is dropped too.
  Value error(c_.domException("AbortError", "the fetch was stopped"));
  rejectQuietly(c_, state->handled->get(), error);
  AbortSignal* const signal = state->signal->get();
  if (signal && !signal->isAborted) abortSignal(c_, *signal, error);
  ReadableStream* const stream = state->stream ? state->stream->get() : nullptr;
  if (stream && stream->state == ReadableStream::State::Readable) cancelReadable(c_, *stream, Value())->isHandled = true;
  // The answer is over for the browser, so the event waits for nothing of it any more.
  settled(number, true);
}

void ServiceWorkerGlobal::pieceUsed(uint32_t number) {
  Context::Entry entry(c_);
  const auto found = fetches_.find(number);
  if (found == fetches_.end()) return;
  if (found->second->unacked > 0) --found->second->unacked;
  pumpBody(number);
}

}  // namespace twb::bindings
