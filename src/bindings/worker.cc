#include "bindings/worker.h"

#include <algorithm>

#include "base/strings.h"
#include "bindings/glue.h"
#include "bindings/scripts.h"
#include "bindings/service_worker.h"
#include "html/encoding.h"

namespace twb::bindings {

using namespace js;

namespace {

constexpr size_t kMaxScript = size_t{128} << 20;

std::string decoded(const std::string& bytes) {
  // It is UTF-8, whatever it begins with. Only the mark for that has a say.
  const std::string all = bytes.starts_with("\xEF\xBB\xBF") ? bytes : "\xEF\xBB\xBF" + bytes;
  return html::decodeText({reinterpret_cast<const uint8_t*>(all.data()), all.size()}, "UTF-8");
}

// What new Worker() was given besides the address.
struct Options {
  bool isModule = false;
  FetchRequest::Credentials credentials = FetchRequest::Credentials::SameOrigin;
  std::string name;
};

bool readOptions(Context& c, Value v, Options& out) {
  VM& vm = c.vm();
  if (!v.isNullish() && !v.isObject()) return vm.throwTypeError("the options are no object"), false;
  const auto word = [&](const char* name, std::string other) {
    const Value given = member(vm, v, name);
    return vm.hasException() || given.isUndefined() ? other : toText(vm, given);
  };
  const std::string credentials = word("credentials", "same-origin");
  if (vm.hasException()) return false;
  out.name = word("name", "");
  if (vm.hasException()) return false;
  const std::string type = word("type", "classic");
  if (vm.hasException()) return false;
  if (type != "classic" && type != "module") return vm.throwTypeError("'" + type + "' is no type of a worker"), false;
  out.isModule = type == "module";
  if (credentials == "omit") {
    out.credentials = FetchRequest::Credentials::Omit;
  } else if (credentials == "include") {
    out.credentials = FetchRequest::Credentials::Include;
  } else if (credentials != "same-origin") {
    return vm.throwTypeError("'" + credentials + "' says nothing about credentials"), false;
  }
  return true;
}

// What a shared worker was given besides the address: the name, which may also be all that there is.
bool readSharedOptions(Context& c, Value v, Options& out) {
  // Anything that is not an object is the name, as a string.
  if (!v.isObject() && !v.isUndefined() && !v.isNull()) {
    out.name = toText(c.vm(), v);
    return !c.vm().hasException();
  }
  return readOptions(c, v, out);
}

void end(Worker& w) {
  if (w.port) w.port->release();
  w.port = nullptr;
  w.running = w.fetch = 0;
}

using Kept = std::shared_ptr<Handle<Worker>>;

void fail(Context& c, const Kept& kept) {
  end(*kept->get());
  c.fire(*kept->get(), "error");
}

// Its script is there.
void start(Context& c, const Kept& kept, WorkerSetup setup) {
  WorkerHandler h;
  h.onFailed = [&c, kept] { fail(c, kept); };
  h.onError = [&c, kept](const ScriptError& e) {
    VM& vm = c.vm();
    Event* const event = c.event(Id::ErrorEvent, "error", false, true,
                                 {{"message", vm.string(e.message)}, {"filename", vm.string(e.file)}, {"lineno", e.line}, {"colno", e.column}, {"error", Value::null()}});
    // The console has it already.
    if (c.dispatch(*event, *kept->get()) && !c.tell(e, Value::null())) c.client().scriptFailed(e);
  };
  h.onEnd = [kept] { end(*kept->get()); };
  kept->get()->running = c.startWorker(std::move(setup), std::move(h));
  if (kept->get()->running == 0) fail(c, kept);
}

// Fetches the script of a worker as new Worker() does, with what the server says of it. `ready` runs once it is in
// `setup`, `failed` if it cannot be had. Returns the number of the fetch.
uint32_t loadScript(Context& c, const std::shared_ptr<WorkerSetup>& setup, bool isModule, std::function<void()> ready, std::function<void()> failed) {
  FetchRequest request;
  request.kind = FetchRequest::Kind::Worker;
  request.mode = FetchRequest::Mode::SameOrigin;
  request.credentials = isModule ? setup->credentials : FetchRequest::Credentials::SameOrigin;
  request.url = setup->url.href(false);
  request.policy.isParserInserted = false;
  FetchHandler h;
  const auto isWrong = std::make_shared<bool>(false);
  h.onStart = [setup, isWrong](const ResponseHead& head) {
    const bool isHttp = setup->url.isHttp();
    *isWrong = head.status < 200 || head.status > 299 || ((isHttp || setup->isModule) && !isJavaScriptType(head.mimeType));
    if (!isHttp) return;
    setup->document = head.document;
    // It has what the server says about it, and nothing of the page.
    const auto& fragment = setup->url.fragment();
    if (auto last = url::Url::parse(head.url + (fragment ? "#" + *fragment : ""))) setup->url = std::move(*last);
    setup->policies.self = setup->url;
    for (const HttpHeader& header : head.headers) {
      const std::string name = toAsciiLower(header.name);
      if (name == "content-security-policy") setup->policies.policies.addHeader(header.value, false);
      if (name == "content-security-policy-report-only") setup->policies.policies.addHeader(header.value, true);
      if (name == "referrer-policy") setup->policies.referrerPolicy = url::referrerPolicyFromHeader(header.value).value_or(url::ReferrerPolicy::Default);
    }
  };
  h.onData = [setup](std::span<const uint8_t> data) {
    if (setup->source.size() <= kMaxScript) setup->source.append(reinterpret_cast<const char*>(data.data()), data.size());
  };
  h.onEnd = [&c, setup, isWrong, ready, failed](const std::string& error) {
    if (!error.empty() || *isWrong || setup->source.size() > kMaxScript) {
      c.client().console("error", "The worker " + setup->url.href() + " could not be loaded" + (error.empty() ? "" : ": " + error));
      return failed();
    }
    setup->source = decoded(setup->source);
    ready();
  };
  return c.fetch(std::move(request), std::move(h));
}

}  // namespace

// ---- For the one who has it ----

void Worker::trace(Tracer& t) {
  EventTarget::trace(t);
  t.visit(port);
}

Worker* Worker_new(Context& c, const std::string& address, Value options) {
  Options o;
  if (!readOptions(c, options, o)) return nullptr;
  const auto url = c.resolve(address);
  if (!url) return c.throwDom("SyntaxError", "'" + address + "' is no valid URL");
  auto* const w = c.make<Worker>(Id::Worker);
  auto [here, there] = makeChannel();
  w->port = c.make<MessagePort>(Id::MessagePort, c, here);
  w->port->target = w;
  w->port->start();
  // It lives as long as something may still come from it.
  const auto kept = std::make_shared<Handle<Worker>>(c.vm(), w);

  const bool isData = url->scheme() == "data";
  if (!isData && url->origin() != c.origin()) {
    c.post([&c, kept] {
      if (kept->get()->port) fail(c, kept);
    });
    return w;
  }
  const auto setup = std::make_shared<WorkerSetup>(WorkerSetup{
      .url = *url, .origin = isData ? "null" : c.origin(), .name = o.name, .isModule = o.isModule, .credentials = o.credentials, .end = there});
  // Nobody else can reach what such an origin has.
  setup->blobs = isData ? std::make_shared<BlobUrls>() : c.world().blobs;
  setup->ofOwner = c.client().policies();
  if (!url->isHttp()) setup->policies = setup->ofOwner;

  w->fetch = loadScript(c, setup, o.isModule, [&c, kept, setup] {
    kept->get()->fetch = 0;
    start(c, kept, std::move(*setup));
  }, [&c, kept] {
    kept->get()->fetch = 0;
    fail(c, kept);
  });
  return w;
}

void Worker_postMessage(Context& c, Worker& self, Value message, Value options) {
  if (self.port) return MessagePort_postMessage(c, *self.port, message, options);
  // What cannot be sent is wrong even if nobody would get it.
  ValueList transfer(c.vm());
  Message m;
  if (readTransfer(c, options, transfer)) pack(c, message, transfer, m);
}

void Worker_terminate(Context& c, Worker& self) {
  if (self.fetch != 0) c.cancelFetch(self.fetch);
  if (self.running != 0) c.stopWorker(self.running);
  end(self);
}

// ---- In the worker ----

// A shared worker: a page has connected. Its end goes to the script as the `connect` event's port.
void fireConnect(Context& c, std::shared_ptr<PortEnd> end) {
  VM& vm = c.vm();
  auto* const port = c.make<MessagePort>(Id::MessagePort, c, std::move(end));
  Array* const list = vm.array();
  list->push(Value(port));
  setIntegrity(vm, list, true);
  c.dispatch(*c.event(Id::MessageEvent, "connect", false, false,
                      {{"data", vm.string(std::string())}, {"origin", vm.string(std::string())}, {"source", Value(port)}, {"ports", list}}),
             c.window());
}

void acceptConnection(Context& c, std::shared_ptr<PortEnd> end) {
  if (!c.worker.isRunning) return c.worker.connections.push_back(std::move(end));
  fireConnect(c, std::move(end));
}

void runWorker(Context& c, const WorkerSetup& setup) {
  c.worker.name = setup.name;
  c.worker.isModule = setup.isModule;
  // A shared worker has no page that started it, so no port of its own.
  if (setup.end) {
    c.worker.port = c.make<MessagePort>(Id::MessagePort, c, setup.end);
    c.worker.port->target = &c.window();
  }
  c.scripts().runWorker(setup.source, setup.url.href(), setup.isModule, setup.credentials, [&c](bool isFine) {
    if (!isFine) return c.client().closeWorker(true);
    // A service worker's events come after this: its script has run to the end.
    // Whether the script listens for fetch: a service worker without that is never asked for one.
    if (c.isServiceWorker()) c.serviceWorkerGlobal().send(ipc::ServiceWorkerReady{.hasFetch = c.window().hasListeners(Atom("fetch"))});
    if (c.worker.port && !c.worker.isClosing) c.worker.port->start();
    c.worker.isRunning = true;
    // Those that came earlier are in order, as they came.
    for (auto& end : std::exchange(c.worker.connections, {})) {
      if (c.worker.isClosing) break;
      fireConnect(c, std::move(end));
    }
  });
}

Value WorkerGlobalScope_self(Context& c, EventTarget&) { return c.global(); }
Plain* WorkerGlobalScope_location(Context& c, EventTarget&) {
  return c.single("location", [&] { return c.make<Plain>(Id::WorkerLocation); });
}
Plain* WorkerGlobalScope_navigator(Context& c, EventTarget&) {
  return c.single("navigator", [&] { return c.make<Plain>(Id::WorkerNavigator); });
}

void WorkerGlobalScope_importScripts(Context& c, EventTarget&, std::span<const Value> addresses) {
  VM& vm = c.vm();
  if (c.worker.isModule) return typeError(c, "a module uses 'import' for this");
  // One of them may revoke the URLs of others.
  std::vector<std::pair<std::string, std::optional<std::pair<std::string, std::shared_ptr<const std::string>>>>> urls;
  for (const Value v : addresses) {
    const std::string address = trusted(c, v, TrustedKind::ScriptUrl, "WorkerGlobalScope importScripts");
    if (vm.hasException()) return;
    const auto url = c.resolve(address);
    if (!url) return domError(c, "SyntaxError", "'" + address + "' is no valid URL");
    urls.emplace_back(url->href(), url->scheme() == "blob" ? c.blobAt(url->href(false)) : std::nullopt);
  }
  for (const auto& [url, blob] : urls) {
    const std::string known = blob ? url.substr(0, url.find('#')) : "";
    const bool isRevoked = blob && !c.blobAt(known);
    if (isRevoked) c.world().blobs->add(known, {blob->first, blob->second}, &c);
    FetchRequest request;
    request.kind = FetchRequest::Kind::Script;
    request.mode = FetchRequest::Mode::NoCors;
    request.credentials = FetchRequest::Credentials::Include;
    request.url = url;
    request.policy.isParserInserted = false;
    const FetchResult r = c.client().fetchNow(std::move(request));
    if (isRevoked) c.world().blobs->remove(known);
    if (vm.shouldCheck() && !vm.checkLimits()) return;
    if (!r.error.empty() || (!r.head.isOpaque && (r.head.status < 200 || r.head.status > 299)) || !isJavaScriptType(r.head.mimeType)) {
      return domError(c, "NetworkError", "the script '" + url + "' could not be loaded" + (r.error.empty() ? "" : ": " + r.error));
    }
    vm.runScript(fromUtf8(decoded(r.body)), r.head.url.empty() ? url : r.head.url);
    if (vm.isTerminating() || !vm.hasException()) {
      if (vm.hasException()) return;
      continue;
    }
    if (r.head.isOpaque) {
      vm.takeException();
      domError(c, "NetworkError", "a script of another site has failed");
    }
    return;
  }
}

std::string DedicatedWorkerGlobalScope_name(Context& c, EventTarget&) { return c.worker.name; }
void DedicatedWorkerGlobalScope_postMessage(Context& c, EventTarget&, Value message, Value options) {
  MessagePort_postMessage(c, *c.worker.port, message, options);
}
void DedicatedWorkerGlobalScope_close(Context& c, EventTarget&) {
  if (std::exchange(c.worker.isClosing, true)) return;
  c.client().closeWorker(false);
}
std::string SharedWorkerGlobalScope_name(Context& c, EventTarget&) { return c.worker.name; }
void SharedWorkerGlobalScope_close(Context& c, EventTarget& self) { DedicatedWorkerGlobalScope_close(c, self); }

// ---- The page's side ----

void SharedWorker::trace(Tracer& t) {
  EventTarget::trace(t);
  t.visit(port);
}

SharedWorker* SharedWorker_new(Context& c, const std::string& address, Value options) {
  Options o;
  if (!readSharedOptions(c, options, o)) return nullptr;
  const auto url = c.resolve(address);
  if (!url) return c.throwDom("SyntaxError", "'" + address + "' is no valid URL");
  const bool isBlob = url->scheme() == "blob", isData = url->scheme() == "data";
  // Only the scripts of the origin of the page can be shared with it; for others, as for the others below, the page hears of it as an error.
  // A blob: address has the origin inside it, which the page checks, and a data: one has an origin of its own.
  const bool isOther = !isBlob && !isData && url->origin() != c.origin() && c.origin() != "null";
  auto* const w = c.make<SharedWorker>(Id::SharedWorker);
  auto [here, there] = makeChannel();
  w->port = c.make<MessagePort>(Id::MessagePort, c, here);
  // It lives as long as it may be told that the worker has failed.
  const auto kept = std::make_shared<Handle<SharedWorker>>(c.vm(), w);
  const auto failed = [&c, kept] {
    c.post([&c, kept] {
      if (kept->get()) c.fire(*kept->get(), "error");
    });
  };
  if (isOther || !(url->isHttp() || isBlob || isData) || c.origin() == "null") {
    failed();
    return w;
  }
  SharedRequest request{.url = url->href(), .name = o.name, .isModule = o.isModule, .credentials = o.credentials};
  if (isBlob) {
    // Looked up now, as the page may revoke it at once. A revoked one connects to a worker that is running.
    const std::string known = url->href(false);
    if (const auto found = c.blobAt(known)) {
      request.source = *found->second;
      request.mimeType = found->first;
    } else if (c.world().blobs->find(known)) {
      // Too big to be read: the page hears of it as an error.
      failed();
      return w;
    }
  }
  if (!c.client().connectShared(request, there, c.keepShared(failed))) failed();
  return w;
}

MessagePort* SharedWorker_port(Context&, SharedWorker& self) { return self.port; }

void startSharedWorker(Context& c, const SharedRequest& request, WorkerHandler handler, std::function<void(uint32_t)> started) {
  const auto url = c.resolve(request.url);
  const bool isBlobOrData = url && (url->scheme() == "blob" || url->scheme() == "data");
  if (!url || !(url->isHttp() || isBlobOrData)) {
    started(0);
    return handler.onFailed();
  }
  const auto setup = std::make_shared<WorkerSetup>(WorkerSetup{.url = *url,
                                                               .origin = c.origin(),
                                                               .name = request.name,
                                                               .isModule = request.isModule,
                                                               .credentials = request.credentials,
                                                               .isShared = true});
  setup->blobs = c.world().blobs;
  setup->ofOwner = c.client().policies();
  if (isBlobOrData) {
    // The script is the one that the page had; its policies are those of the page. Nothing is loaded.
    if (!request.source || (request.isModule && !isJavaScriptType(request.mimeType))) {
      started(0);
      return handler.onFailed();
    }
    setup->source = decoded(*request.source);
    setup->policies.self = *url;
    for (const auto& [text, isReportOnly] : request.policies) setup->policies.policies.addHeader(text, isReportOnly);
    setup->policies.referrerPolicy = request.referrerPolicy;
    const uint32_t id = c.startWorker(std::move(*setup), handler);
    started(id);
    if (id == 0) handler.onFailed();
    return;
  }
  loadScript(c, setup, request.isModule, [&c, setup, handler, started] {
    const uint32_t id = c.startWorker(std::move(*setup), handler);
    started(id);
    if (id == 0) handler.onFailed();
  }, [handler, started] {
    started(0);
    handler.onFailed();
  });
}

// ---- Where it is ----

std::string WorkerLocation_href(Context& c, Plain&) { return c.url().href(); }
std::string WorkerLocation_origin(Context& c, Plain&) { return c.url().origin(); }
#define TWB_LOCATION_PART(name, part) \
  std::string WorkerLocation_##name(Context& c, Plain&) { return urlPart(c.url(), UrlPart::part); }
TWB_LOCATION_PART(protocol, Protocol)
TWB_LOCATION_PART(host, Host)
TWB_LOCATION_PART(hostname, Hostname)
TWB_LOCATION_PART(port, Port)
TWB_LOCATION_PART(pathname, Pathname)
TWB_LOCATION_PART(search, Search)
TWB_LOCATION_PART(hash, Hash)
#undef TWB_LOCATION_PART

}  // namespace twb::bindings
