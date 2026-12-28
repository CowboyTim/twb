#include "bindings/scripts.h"

#include <algorithm>

#include "base/strings.h"
#include "bindings/glue.h"
#include "bindings/service_worker.h"
#include "html/encoding.h"

namespace twb::bindings {

using namespace js;

bool isJavaScriptType(std::string_view type) {
  constexpr std::string_view kTypes[] = {
      "application/ecmascript", "application/javascript", "application/x-ecmascript", "application/x-javascript", "text/ecmascript",
      "text/javascript", "text/javascript1.0", "text/javascript1.1", "text/javascript1.2", "text/javascript1.3", "text/javascript1.4",
      "text/javascript1.5", "text/jscript", "text/livescript", "text/x-ecmascript", "text/x-javascript"};
  return std::any_of(std::begin(kTypes), std::end(kTypes), [&](std::string_view t) { return equalsIgnoreAsciiCase(t, type); });
}

namespace {

constexpr size_t kMaxScript = size_t{128} << 20;

std::string sourceOf(const dom::Element& e) {
  std::string out;
  for (const dom::Node* n = e.firstChild(); n; n = n->nextSibling()) {
    if (const dom::Text* t = dom::asText(n)) out += t->data;
  }
  return out;
}

std::string_view trimmed(std::string_view s) {
  while (!s.empty() && dom::isHtmlSpace(s.front())) s.remove_prefix(1);
  while (!s.empty() && dom::isHtmlSpace(s.back())) s.remove_suffix(1);
  return s;
}

// Someone may have put an unfinished tag before a script, so that the script
// became a part of it, together with its nonce.
bool isMadeUp(const dom::Element& e) {
  return e.hadDuplicateAttribute || std::any_of(e.attributes().begin(), e.attributes().end(), [](const dom::Attribute& a) {
    const std::string all = toAsciiLower(a.name.str() + "=" + a.value);
    return all.find("<script") != std::string::npos || all.find("<style") != std::string::npos || all.find("<link") != std::string::npos;
  });
}

}  // namespace

Scripts::~Scripts() = default;

const std::string* Scripts::urlOf(const dom::Element& e) {
  const bool isSvg = e.ns() == dom::Namespace::Svg;
  const std::string* old = nullptr;  // from when SVG had it in XLink
  for (const dom::Attribute& a : e.attributes()) {
    if (a.ns().empty() && a.name == (isSvg ? "href" : "src")) return &a.value;
    if (isSvg && a.ns() == dom::kXlinkUri && a.localName() == "href") old = &a.value;
  }
  return old;
}

void Scripts::keep(std::vector<dom::Node*>& out) const {
  if (current_) out.push_back(current_);
  for (dom::Element* e : inserted_) out.push_back(e);
  for (const ScriptPtr& s : all_) out.push_back(s->element);
}

void Scripts::trace(Tracer& t) {
  for (const ScriptPtr& s : all_) {
    t.visit(s->module);
    t.visit(s->error);
  }
  for (const auto& [url, e] : modules_) {
    t.visit(e->module);
    t.visit(e->error);
  }
}

void Scripts::restart() {
  for (const ScriptPtr& s : all_) {
    if (s->fetch) c_.cancelFetch(s->fetch);
  }
  all_.clear();
  deferred_.clear();
  inOrder_.clear();
  inserted_.clear();
  parserBlocking_ = nullptr;
  pendingAsync_ = 0;
  isParsed_ = isContentLoaded_ = false;
}

// ---- What kind of script it is ----

Scripts::Terms Scripts::termsOf(const dom::Element& e, bool isModule) {
  Terms t;
  const std::string* cors = e.attribute("crossorigin");
  if (cors || isModule) {
    t.mode = FetchRequest::Mode::Cors;
    t.credentials = cors && equalsIgnoreAsciiCase(*cors, "use-credentials") ? FetchRequest::Credentials::Include
                                                                           : FetchRequest::Credentials::SameOrigin;
  }
  t.referrerPolicy = url::referrerPolicyFrom(e.attributeOrEmpty("referrerpolicy")).value_or(url::ReferrerPolicy::Default);
  t.policy = {.nonce = isMadeUp(e) ? "" : e.nonce(), .integrity = e.attributeOrEmpty("integrity"), .isParserInserted = e.isParserInserted};
  return t;
}

Scripts::Terms Scripts::termsOfModule(const Module* m) const {
  const auto it = terms_.find(m);
  return it == terms_.end() ? Terms{.mode = FetchRequest::Mode::Cors, .credentials = FetchRequest::Credentials::SameOrigin} : it->second;
}

Scripts::ScriptPtr Scripts::prepare(dom::Element& e) {
  if (e.isAlreadyStarted || !c_.runsScripts()) return nullptr;
  const bool isFromParser = std::exchange(e.isParserInserted, false);
  if (isFromParser && !e.hasAttribute("async")) e.isForceAsync = true;
  if (!e.isConnected()) return nullptr;
  std::string source = sourceOf(e);
  if (c_.client().requiresTrustedTypes()) {
    // What the page came with is its own business. What scripts have put together
    // since is not, unless they have set it as a whole.
    if (!isFromParser && source != e.trustedText()) {
      source = checkUntrusted(c_, source, TrustedKind::Script, e.ns() == dom::Namespace::Svg ? "SVGScriptElement text" : "HTMLScriptElement text");
      if (c_.vm().isTerminating()) return nullptr;
      if (c_.vm().hasException()) return c_.vm().takeException(), nullptr;
      if (!e.isConnected() || e.isAlreadyStarted) return nullptr;  // by now
    }
    e.setTrustedText(source);
  }
  const std::string* src = urlOf(e);
  if (!src && source.empty()) return nullptr;
  // Nothing waits for this error.
  const auto failLater = [&] {
    auto target = std::make_shared<Handle<NodeWrapper>>(c_.vm(), c_.wrap(e));
    c_.post([this, target] { c_.fire(*target->get(), "error"); });
  };
  const std::string* type = e.attribute("type");
  const std::string& language = e.attributeOrEmpty("language");
  const auto s = std::make_shared<Script>();
  if ((type && type->empty()) || (!type && language.empty())) {
  } else if (type && equalsIgnoreAsciiCase(trimmed(*type), "module")) {
    s->isModule = true;
  } else if (type && equalsIgnoreAsciiCase(*type, "importmap")) {
    e.isAlreadyStarted = true;
    e.setTrustedText("");
    if (src) {
      failLater();
    } else if (c_.client().allowsInline(csp::Inline::Script, source, termsOf(e, false).policy, &e)) {
      const Context::Entry entry(c_, Context::Entry::Then::Nothing);
      importMap_.add(c_, source, c_.baseUrl());
      c_.reportException();
    }
    return nullptr;
  } else if (!isJavaScriptType(type ? trimmed(*type) : "text/" + language)) {
    return nullptr;
  }
  if (isFromParser) {
    e.isParserInserted = true;
    e.isForceAsync = false;
  }
  e.isAlreadyStarted = true;
  e.setTrustedText("");  // it runs only once
  if (!s->isModule && e.hasAttribute("nomodule")) return nullptr;
  s->element = &e;
  s->terms = termsOf(e, s->isModule);
  s->isExternal = src != nullptr;
  s->charset = e.attributeOrEmpty("charset");
  s->url = c_.url().href();
  const bool isAsync = e.hasAttribute("async") || e.isForceAsync;
  if (src || s->isModule) {
    s->when = isAsync                                   ? Script::When::Async
              : !isFromParser                           ? Script::When::InOrder
              : s->isModule || e.hasAttribute("defer") ? Script::When::Deferred
                                                        : Script::When::Blocking;
  } else {
    s->when = isFromParser && c_.client().hasPendingSheets() ? Script::When::Blocking : Script::When::Now;
  }
  if (!src) {
    if (!c_.client().allowsInline(csp::Inline::Script, source, s->terms.policy, &e)) return nullptr;
    s->source = std::move(source);
    return s;
  }
  const auto u = src->empty() ? std::nullopt : c_.resolve(*src);
  if (!u) {
    failLater();
    return nullptr;
  }
  s->url = u->href();
  if (s->isModule && !e.hasAttribute("integrity")) s->terms.policy.integrity = importMap_.integrity(s->url);
  return s;
}

// ---- Loading ----

void Scripts::load(const ScriptPtr& s) {
  if (s->isModule) {
    const auto graph = [this, s](Module* m) {
      loadGraph(m, [this, s](bool ok, Value error, bool isMissing) {
        s->hasFailed = !ok && isMissing;
        if (s->hasFailed) complain(error);
        if (!ok && !isMissing) s->error = error;
        ready(s);
      });
    };
    if (!s->isExternal) {
      const Context::Entry entry(c_);
      s->module = Module::parse(c_.vm(), fromUtf8(s->source), c_.baseUrl().href());
      if (!s->module) {
        s->error = c_.vm().takeException();
        c_.post([this, s] { ready(s); });
        return;
      }
      terms_[s->module] = s->terms;
      terms_[s->module].policy.integrity = "";
      return graph(s->module);
    }
    Entry& e = entry(s->url, "", s->terms);
    const auto done = [this, s, graph, found = &e] {
      if (!found->hasFailed) {
        s->module = found->module;
        return graph(found->module);
      }
      s->hasFailed = found->isMissing;
      if (found->isMissing) {
        complain(found->error);
      } else {
        s->error = found->error;
      }
      ready(s);
    };
    if (e.isLoading) {
      e.waiting.push_back(done);
    } else {
      done();
    }
    return;
  }
  FetchRequest request;
  request.kind = FetchRequest::Kind::Script;
  request.mode = s->terms.mode;
  request.credentials = s->terms.credentials;
  request.referrerPolicy = s->terms.referrerPolicy;
  request.policy = s->terms.policy;
  request.url = s->url;
  const auto bytes = std::make_shared<std::string>();
  FetchHandler h;
  h.onStart = [s](const ResponseHead& head) {
    s->isMuted = head.isOpaque;
    if (!head.charset.empty()) s->charset = head.charset;
    s->hasFailed = head.status < 200 || head.status > 299;
  };
  h.onData = [bytes](std::span<const uint8_t> data) {
    if (bytes->size() <= kMaxScript) bytes->append(reinterpret_cast<const char*>(data.data()), data.size());
  };
  h.onEnd = [this, s, bytes](const std::string& error) {
    s->fetch = 0;
    if (!error.empty() || bytes->size() > kMaxScript) s->hasFailed = true;
    if (const csp::Integrity integrity(s->terms.policy.integrity); !s->hasFailed && !integrity.isEmpty() && (s->isMuted || !integrity.matches(*bytes))) {
      c_.client().console("error", "The script " + s->url + " is not what its 'integrity' says.");
      s->hasFailed = true;
    }
    if (!s->hasFailed) {
      const std::span<const uint8_t> all(reinterpret_cast<const uint8_t*>(bytes->data()), bytes->size());
      s->source = html::decodeText(all, s->charset, html::encodingFromLabel(c_.document().encoding).value_or("UTF-8"));
    }
    ready(s);
  };
  s->fetch = c_.fetch(std::move(request), std::move(h));
}

void Scripts::ready(const ScriptPtr& s) {
  // It may have been given up by document.open().
  if (std::find(all_.begin(), all_.end(), s) == all_.end()) return;
  s->isReady = true;
  switch (s->when) {
    case Script::When::Async:
      --pendingAsync_;
      execute(s);
      break;
    case Script::When::InOrder: runInOrder(); break;
    case Script::When::Deferred: runDeferred(); break;
    case Script::When::Blocking: runBlocking(); break;
    case Script::When::Now: break;
  }
}

// ---- Running ----

bool Scripts::canRun(const Script& s) const { return s.isReady && !c_.client().hasPendingSheets(); }

bool Scripts::parsed(dom::Element& script) {
  const Context::Entry entry(c_);
  const ScriptPtr s = prepare(script);
  if (!s) return true;
  all_.push_back(s);
  switch (s->when) {
    case Script::When::Now:
      s->isReady = true;
      ++parserScripts_;
      c_.client().parserScriptStarts();
      execute(s);
      c_.client().parserScriptEnds();
      --parserScripts_;
      return parserBlocking_ == nullptr;
    case Script::When::Blocking:
      parserBlocking_ = s;
      if (s->isExternal) {
        load(s);
      } else {
        s->isReady = true;
      }
      return false;
    case Script::When::Deferred: deferred_.push_back(s); break;
    case Script::When::InOrder:
      ++pendingAsync_;
      inOrder_.push_back(s);
      break;
    case Script::When::Async: ++pendingAsync_; break;
  }
  load(s);
  return true;
}

void Scripts::runInserted() {
  while (!inserted_.empty()) {
    dom::Element* const e = inserted_.front();
    inserted_.erase(inserted_.begin());
    if (!e->isConnected()) continue;
    const ScriptPtr s = prepare(*e);
    if (!s) continue;
    all_.push_back(s);
    if (s->when == Script::When::Now || s->when == Script::When::Blocking) {
      s->when = Script::When::Now;
      s->isReady = true;
      execute(s);
      continue;
    }
    ++pendingAsync_;
    if (s->when == Script::When::InOrder) inOrder_.push_back(s);
    load(s);
  }
}

void Scripts::runBlocking() {
  if (!parserBlocking_ || !canRun(*parserBlocking_)) return;
  const ScriptPtr s = std::exchange(parserBlocking_, nullptr);
  ++parserScripts_;
  c_.client().parserScriptStarts();
  execute(s);
  c_.client().parserScriptEnds();
  --parserScripts_;
  // One that this script has written may have to be waited for.
  if (!parserBlocking_) c_.client().resumeParser();
}

void Scripts::runInOrder() {
  while (!inOrder_.empty() && inOrder_.front()->isReady) {
    const ScriptPtr s = inOrder_.front();
    inOrder_.pop_front();
    --pendingAsync_;
    execute(s);
  }
}

void Scripts::parsingEnded() {
  if (isParsed_) return;
  isParsed_ = true;
  const Context::Entry entry(c_);
  c_.readyState = "interactive";
  c_.fire(c_.document(), "readystatechange");
  runDeferred();
}

void Scripts::runDeferred() {
  if (!isParsed_ || isContentLoaded_ || isRunningDeferred_) return;
  isRunningDeferred_ = true;
  while (!deferred_.empty() && canRun(*deferred_.front())) {
    const ScriptPtr s = deferred_.front();
    deferred_.pop_front();
    execute(s);
  }
  isRunningDeferred_ = false;
  if (!deferred_.empty() || !isParsed_) return;
  isContentLoaded_ = true;
  c_.fire(c_.document(), "DOMContentLoaded", true);
  // Service worker messages wait until the document has loaded, as they do for startMessages().
  if (c_.client().serviceWorkerClient()) c_.serviceWorkers().startMessages();
}

void Scripts::sheetsLoaded() {
  if (c_.client().hasPendingSheets()) return;
  const Context::Entry entry(c_);
  runBlocking();
  runDeferred();
}

void Scripts::execute(const ScriptPtr& s) {
  const Context::Entry entry(c_);
  // Its element and module must stay until the end.
  const auto done = [&] { std::erase(all_, s); };
  dom::Element& e = *s->element;
  if (&e.document() != &c_.document()) return done();
  if (s->hasFailed) {
    if (s->isExternal || s->isModule) c_.fire(e, "error");
    return done();
  }
  if (!s->isModule) scriptTerms_[s->url] = s->terms;
  VM& vm = c_.vm();
  dom::Element* const before = std::exchange(current_, s->isModule ? nullptr : &e);
  if (!s->error.isUndefined()) {
    c_.report(s->error);
  } else if (s->isModule) {
    runModule(s->module);
  } else {
    vm.runScript(fromUtf8(s->source), s->url, s->isMuted);
    // What the script threw while it was compiled has no place in it, so it is muted here.
    if (s->isMuted && vm.hasException() && !vm.isTerminating()) {
      vm.takeException();
      c_.reportMuted();
    }
    c_.reportException();
  }
  current_ = before;
  c_.world().checkpointBetweenScripts();
  if (s->isExternal) c_.fire(e, "load");
  c_.world().checkpointBetweenScripts();
  done();
}

void Scripts::runModule(Module* m, std::function<void(bool)> done) {
  VM& vm = c_.vm();
  if (!m->link(vm)) {
    c_.reportException();
    if (done) done(false);
    return;
  }
  PromiseObject* const p = m->evaluate(vm);
  if (!p) {
    c_.reportException();
    if (done) done(true);
    return;
  }
  // Without a callback nothing waits, so the answer is not kept.
  const uint32_t id = nextEvaluation_++;
  if (done) evaluations_[id] = std::move(done);
  thenNative(vm, p,
             [](VM& v, Args& args) -> Value {
               Context::of(v).scripts().evaluated(static_cast<uint32_t>(captured(args, 0).asNumber()), true);
               return {};
             },
             [](VM& v, Args& args) -> Value {
               Context::of(v).report(args[0]);
               Context::of(v).scripts().evaluated(static_cast<uint32_t>(captured(args, 0).asNumber()), false);
               return {};
             },
             {Value::number(id)});
  c_.reportException();
}

void Scripts::evaluated(uint32_t id, bool ok) {
  const auto it = evaluations_.find(id);
  if (it == evaluations_.end()) return;
  std::function<void(bool)> done = std::move(it->second);
  evaluations_.erase(it);
  done(ok);
}

void Scripts::runWorker(const std::string& source, const std::string& url, bool isModule, FetchRequest::Credentials credentials,
                        std::function<void(bool)> then) {
  VM& vm = c_.vm();
  const Terms terms{.mode = isModule ? FetchRequest::Mode::Cors : FetchRequest::Mode::NoCors, .credentials = credentials, .policy = {.isParserInserted = false}, .isForOwner = isModule};
  const Context::Entry entry(c_);
  if (!isModule) {
    scriptTerms_[url] = terms;
    js::Cell* const script = vm.compileScript(fromUtf8(source), url);
    if (!script) {
      complain(vm.takeException());
      return then(false);
    }
    vm.runCompiled(script);
    // A service worker whose script throws at its top level does not start: the other workers go on.
    const bool threw = vm.hasException();
    c_.reportException();
    return then(!threw || !c_.isServiceWorker());
  }
  Module* const m = Module::parse(vm, fromUtf8(source), url);
  if (!m) {
    complain(vm.takeException());
    return then(false);
  }
  // The spec forbids top-level await in a service worker: the script would never finish starting, so it fails here.
  if (c_.isServiceWorker() && m->hasTopLevelAwait()) {
    c_.client().console("error", "a service worker's module may not use top-level await: " + url);
    return then(false);
  }
  // Others may import it, too.
  auto& slot = modules_[" " + url];
  slot = std::make_unique<Entry>();
  slot->module = m;
  slot->isLoading = false;
  slot->terms = terms_[m] = terms;
  loadGraph(m, [this, m, then = std::move(then)](bool ok, Value error, bool) {
    if (!ok) {
      complain(error);
      return then(false);
    }
    // A service worker whose module rejects while it is evaluated does not start, as a top-level throw does not.
    if (!c_.isServiceWorker()) {
      runModule(m);
      return then(true);
    }
    runModule(m, [then = std::move(then)](bool evaluated) { then(evaluated); });
  });
}

// ---- Modules ----

void Scripts::complain(Value error) {
  const std::string text = toText(c_.vm(), error);
  if (c_.vm().hasException()) return static_cast<void>(c_.vm().takeException());
  c_.client().console("error", text);
}

Scripts::Entry& Scripts::entry(const std::string& url, const std::string& type, const Terms& terms) {
  auto& slot = modules_[type + " " + url];
  if (slot) return *slot;
  slot = std::make_unique<Entry>();
  Entry& e = *slot;
  e.terms = terms;
  e.terms.policy.integrity = "";  // only of this one, not of what it imports
  FetchRequest request;
  request.kind = FetchRequest::Kind::Module;
  request.mode = terms.mode;
  request.credentials = terms.credentials;
  request.referrerPolicy = terms.referrerPolicy;
  request.policy = terms.policy;
  request.isForOwner = terms.isForOwner;
  request.url = url;
  const auto bytes = std::make_shared<std::string>();
  const auto problem = std::make_shared<std::string>();
  const auto name = std::make_shared<std::string>(url);
  FetchHandler h;
  h.onStart = [problem, name, type, fragment = url.substr(std::min(url.find('#'), url.size()))](const ResponseHead& head) {
    const bool isJson = head.mimeType == "application/json" || head.mimeType == "text/json" || head.mimeType.ends_with("+json");
    if (head.status < 200 || head.status > 299) *problem = "the server answered with " + std::to_string(head.status);
    if (type == "json" ? !isJson : !isJavaScriptType(head.mimeType)) *problem = "'" + head.mimeType + "' is not the type of a module";
    if (!head.url.empty()) *name = head.url + (head.url.find('#') == std::string::npos ? fragment : "");
  };
  h.onData = [bytes](std::span<const uint8_t> data) {
    if (bytes->size() <= kMaxScript) bytes->append(reinterpret_cast<const char*>(data.data()), data.size());
  };
  h.onEnd = [this, &e, url, type, bytes, problem, name, integrity = terms.policy.integrity](const std::string& error) {
    e.isLoading = false;
    if (!error.empty()) *problem = error;
    if (bytes->size() > kMaxScript) *problem = "it is too large";
    if (!csp::Integrity(integrity).matches(*bytes)) *problem = "it is not what 'integrity' says";
    if (type != "" && type != "json") *problem = "modules of the type '" + type + "' are not supported";
    if (problem->empty()) {
      const std::span<const uint8_t> all(reinterpret_cast<const uint8_t*>(bytes->data()), bytes->size());
      parseModule(e, *name, type, html::decodeText(all, "UTF-8"));
    } else {
      e.hasFailed = e.isMissing = true;
      e.error = c_.vm().makeError(ErrorType::TypeError, "the module '" + url + "' could not be loaded: " + *problem);
    }
    for (const auto& then : std::exchange(e.waiting, {})) then();
  };
  c_.fetch(std::move(request), std::move(h));
  return e;
}

void Scripts::parseModule(Entry& e, const std::string& url, const std::string& type, const std::string& source) {
  VM& vm = c_.vm();
  if (type == "json") {
    const Value v = c_.parseJson(source);
    if (!vm.hasException()) e.module = Module::fromValue(vm, v, url);
  } else {
    e.module = Module::parse(vm, fromUtf8(source), url);
  }
  if (!vm.hasException()) {
    terms_[e.module] = e.terms;
    return;
  }
  e.hasFailed = true;
  e.module = nullptr;
  e.error = vm.takeException();
}

// One module with all that it needs.
struct Scripts::Graph {
  explicit Graph(VM& vm) : error(vm) {}
  std::unordered_set<Module*> seen;
  size_t pending = 0;
  ValueList error;  // empty if nothing is wrong
  bool isMissing = false;
  std::function<void(bool, Value, bool)> then;
};

void Scripts::loadGraph(Module* m, std::function<void(bool ok, Value error, bool isMissing)> then) {
  const auto g = std::make_shared<Graph>(c_.vm());
  g->then = std::move(then);
  g->pending = 1;
  visitModule(g, m);
  finishOne(g);
}

void Scripts::finishOne(const std::shared_ptr<Graph>& g) {
  if (--g->pending > 0) return;
  g->then(g->error.empty(), g->error.empty() ? Value() : g->error[0], g->isMissing);
}

void Scripts::visitModule(const std::shared_ptr<Graph>& g, Module* start) {
  std::vector<Module*> todo{start};  // all of them are in `modules_` or a script
  while (!todo.empty()) {
    Module* const m = todo.back();
    todo.pop_back();
    if (!g->seen.insert(m).second) continue;
    m->requested.resize(m->requests.size());
    for (size_t i = 0; i < m->requests.size(); ++i) {
      if (m->requested[i]) {
        todo.push_back(m->requested[i]);
        continue;
      }
      const std::string specifier = m->requests[i].specifier->toUtf8();
      std::string problem;
      const auto url = resolveModule(m->name, specifier, problem);
      if (!url) {
        g->error.push(c_.vm().makeError(ErrorType::TypeError, problem));
        continue;
      }
      Terms terms = termsOfModule(m);
      terms.policy.integrity = importMap_.integrity(*url);
      Entry* const e = &entry(*url, m->requests[i].type, terms);
      const auto take = [g, m, i, e] {
        if (e->hasFailed) {
          g->error.push(e->error);
          g->isMissing |= e->isMissing;
          return false;
        }
        m->requested[i] = e->module;
        return true;
      };
      if (!e->isLoading) {
        if (take()) todo.push_back(e->module);
        continue;
      }
      ++g->pending;
      e->waiting.push_back([this, g, take, e] {
        if (take()) visitModule(g, e->module);
        finishOne(g);
      });
    }
  }
}

void Scripts::importModule(Module* referrer, const std::string& from, const std::string& specifier, const std::string& type, uint32_t token) {
  VM& vm = c_.vm();
  const auto fail = [this, token](Value error) {
    c_.vm().throwValue(error);
    c_.vm().finishImport(token, nullptr);
  };
  // This is only the dynamic path: static imports of modules are loaded by loadGraph(). In a service worker
  // import() always rejects, before anything is looked up or fetched.
  if (c_.isServiceWorker()) return fail(vm.makeError(ErrorType::TypeError, "import() is not allowed in a service worker"));
  std::string problem;
  if (!referrer) {  // eval() in a module
    const auto in = std::find_if(modules_.begin(), modules_.end(), [&](const auto& m) { return m.second->module && m.second->module->name == from; });
    if (in != modules_.end() && !scriptTerms_.contains(from)) referrer = in->second->module;
  }
  const auto script = referrer ? scriptTerms_.end() : scriptTerms_.find(from);
  const bool isKnown = script != scriptTerms_.end();
  const auto url = resolveModule(referrer ? referrer->name : isKnown && from != c_.url().href() ? from : c_.baseUrl().href(), specifier, problem);
  if (!url) return fail(vm.makeError(ErrorType::TypeError, problem));
  // Code that may run decides itself what else it needs.
  Terms terms = termsOfModule(referrer);
  terms.isForOwner = false;
  if (isKnown) {
    // What such a script was loaded without can't be left out here.
    if (script->second.mode == FetchRequest::Mode::Cors) terms.credentials = script->second.credentials;
    terms.referrerPolicy = script->second.referrerPolicy;
    terms.policy = script->second.policy;
  }
  terms.policy.isParserInserted = false;
  terms.policy.integrity = importMap_.integrity(*url);
  Entry* const e = &entry(*url, type, terms);
  const auto done = [this, e, token, fail] {
    if (e->hasFailed) return fail(e->error);
    loadGraph(e->module, [this, e, token, fail](bool ok, Value error, bool) {
      if (!ok) return fail(error);
      c_.vm().finishImport(token, e->module);
    });
  };
  if (e->isLoading) {
    e->waiting.push_back(done);
  } else {
    done();
  }
}

}  // namespace twb::bindings
