#include "bindings/worker.h"

#include <algorithm>

#include "base/strings.h"
#include "bindings/glue.h"
#include "bindings/scripts.h"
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

  FetchRequest request;
  request.kind = FetchRequest::Kind::Worker;
  request.mode = FetchRequest::Mode::SameOrigin;
  request.credentials = o.isModule ? o.credentials : FetchRequest::Credentials::SameOrigin;
  request.url = url->href(false);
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
  h.onEnd = [&c, kept, setup, isWrong](const std::string& error) {
    kept->get()->fetch = 0;
    if (!error.empty() || *isWrong || setup->source.size() > kMaxScript) {
      c.client().console("error", "The worker " + setup->url.href() + " could not be loaded" + (error.empty() ? "" : ": " + error));
      return fail(c, kept);
    }
    setup->source = decoded(setup->source);
    start(c, kept, std::move(*setup));
  };
  w->fetch = c.fetch(std::move(request), std::move(h));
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

void runWorker(Context& c, const WorkerSetup& setup) {
  c.worker.name = setup.name;
  c.worker.isModule = setup.isModule;
  c.worker.port = c.make<MessagePort>(Id::MessagePort, c, setup.end);
  c.worker.port->target = &c.window();
  c.scripts().runWorker(setup.source, setup.url.href(), setup.isModule, setup.credentials, [&c](bool isFine) {
    if (!isFine) return c.client().closeWorker(true);
    if (!c.worker.isClosing) c.worker.port->start();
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
