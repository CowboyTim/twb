#include <cstdlib>
#include <deque>
#include <map>
#include <set>

#include "bindings/cache_client.h"
#include "bindings/caches.h"
#include "bindings/cache_details.h"
#include "bindings/form_util.h"
#include "bindings/messages.h"
#include "bindings/service_worker.h"
#include "bindings/worker.h"
#include "csp/sandbox.h"
#include "bindings/objects.h"
#include "bindings/scripts.h"
#include "html/parser.h"
#include "ipc/serialize.h"
#include "test.h"

using namespace twb;
using namespace twb::bindings;

namespace {

struct Area final : StorageArea {
  const std::map<std::u16string, std::u16string>& items() override { return values; }
  bool set(const std::u16string& key, const std::u16string& value) override {
    if (value.size() > 100) return false;
    values[key] = value;
    return true;
  }
  void remove(const std::u16string& key) override { values.erase(key); }
  void clear() override { values.clear(); }
  std::map<std::u16string, std::u16string> values;
};

// The browser as service workers see it from a page: it keeps what the page sends, and the test answers it.
struct FakeBrowser final : ServiceWorkerClient {
  uint32_t document() override { return 7; }
  void send(ipc::RendererToBrowser message) override { sent.push_back(std::move(message)); }
  bool mayLoadWorker(const std::string&) override { return mayLoad; }
  std::vector<ipc::RendererToBrowser> sent;
  bool mayLoad = true;  // what the policy of the page says
  // Ports: each end that goes out gets the next number from 100; a number that comes in gets a new end, whose other end is kept.
  uint32_t nextNumber = 100;
  size_t numbersCalls = 0;
  std::vector<uint32_t> lastInbound;
  std::vector<std::shared_ptr<PortEnd>> theirs;
  std::vector<uint32_t> numbersOf(const std::vector<std::shared_ptr<PortEnd>>& ends) override {
    ++numbersCalls;
    std::vector<uint32_t> out;
    for (size_t i = 0; i < ends.size(); ++i) out.push_back(nextNumber++);
    return out;
  }
  std::vector<std::shared_ptr<PortEnd>> endsOf(const std::vector<uint32_t>& numbers) override {
    lastInbound = numbers;
    std::vector<std::shared_ptr<PortEnd>> out;
    for (size_t i = 0; i < numbers.size(); ++i) {
      auto [mine, other] = makeChannel();
      theirs.push_back(other);
      out.push_back(mine);
    }
    return out;
  }
};

// The browser side of the Cache API, as the tests make it: each call waits until the test answers it.
struct FakeCaches final : CacheClient {
  struct Waiting {
    ipc::CacheCall call;
    std::vector<ipc::CachePut> put;  // of a put
    bool isPut = false;
    CacheHandler handler;
  };
  std::deque<Waiting> waiting;
  std::vector<ipc::CacheId> released;
  std::vector<std::string> log;  // "put" or "release", in the order they come
  void call(ipc::CacheCall m, CacheHandler h) override { waiting.push_back({std::move(m), {}, false, std::move(h)}); }
  void put(std::vector<ipc::CachePut> e, CacheHandler h) override {
    log.push_back("put");
    waiting.push_back({{}, std::move(e), true, std::move(h)});
  }
  void release(ipc::CacheId id) override {
    log.push_back("release");
    released.push_back(id);
  }
};

// A page without a layout, with time that only passes when the tests say so.
class Fake final : public Client {
 public:
  struct Answer {
    std::string body, mimeType = "text/javascript";
    int status = 200;
    std::vector<HttpHeader> headers = {};
    // Of another origin, answered to a request without CORS: the network tells the head and body only to a request that
    // wants them (a service worker's), and otherwise gives an opaque answer with nothing in it.
    bool isOpaque = false;
    // A redirect that was not followed: the network gives its location, and nothing else of it.
    bool isOpaqueRedirect = false;
    std::string location;
  };

  explicit Fake(const std::string& html, std::map<std::string, Answer> files = {}, Context::Settings settings = {},
                const std::string& address = "https://example.com/dir/page?q=1#part", bool serviceWorkers = false,
                bool loadLater = false, bool cachesApi = false)
      : answers(std::move(files)) {
    document.url = address;
    withServiceWorkers = serviceWorkers;
    withCaches = cachesApi;
    context = std::make_unique<Context>(*this, document, *url::Url::parse(document.url), std::move(settings));
    // To find objects that are collected too early.
    if (const char* n = std::getenv("TWB_GC_STRESS")) context->vm().heap().setStress(static_cast<uint32_t>(std::atoi(n)));
    parser = std::make_unique<html::Parser>(document, html::ParserOptions{.scripting = true});
    parser->write(html);
    if (!loadLater) load();
  }
  // The end of the document: its DOMContentLoaded, and what is waiting for it.
  void load() {
    parser->finish();
    pump();
    run();
  }
  ~Fake() override {
    parser.reset();
    // The handles of these hold the VM, so they go before the context does.
    reads.clear();
    // The calls that wait hold handles of the VM too.
    cacheBrowser.waiting.clear();
    context.reset();
  }

  void pump() {
    while (parser->isPaused()) {
      dom::Element* script = parser->takeScript();
      if (!script) return;
      if (!context->scripts().parsed(*script)) return;
      parser->resume();
    }
    if (!isParsed) {
      isParsed = true;
      context->scripts().parsingEnded();
    }
  }
  // Until nothing is left to do.
  void run(int limit = 1000) {
    while (!tasks.empty() && limit-- > 0) {
      const auto first = tasks.begin();
      time = std::max(time, first->first);
      const auto task = std::move(first->second);
      tasks.erase(first);
      task();
      context->sweep(parser->nodes(), [](dom::Node&) {});
    }
  }
  std::string eval(const std::string& script) {
    out.clear();
    {
      const Context::Entry entry(*context);
      const js::Value v = context->vm().runScriptUtf8(script, "test");
      if (context->vm().hasException()) {
        context->reportException();
      } else if (!v.isUndefined()) {
        out += (out.empty() ? "" : "\n") + (v.isString() ? v.asString()->toUtf8() : inspect(*context, v));
      }
    }
    run();
    return out;
  }

  // Service workers: the page has them only if the test says so, and only from a secure address.
  FakeBrowser browser;
  bool withServiceWorkers = false;
  ServiceWorkerClient* serviceWorkerClient() override {
    return withServiceWorkers && document.url.starts_with("https://") ? &browser : nullptr;
  }

  // The Cache API: only where the page is secure, and the test says so.
  bool withCaches = false;
  FakeCaches cacheBrowser;
  bool hasCaches() override { return withCaches && document.url.starts_with("https://"); }
  CacheClient* cacheClient() override { return hasCaches() ? &cacheBrowser : nullptr; }
  // Answers the oldest call that waits, with what the browser would send, and lets the page run.
  void answerCache(const ipc::CacheAnswer& a, std::vector<ipc::CacheFound> found = {}) {
    if (cacheBrowser.waiting.empty()) return;
    FakeCaches::Waiting w = std::move(cacheBrowser.waiting.front());
    cacheBrowser.waiting.pop_front();
    // As the page makes its tasks: in an entry, so that the promises that settle run before it ends.
    {
      const Context::Entry entry(*context);
      for (ipc::CacheFound& f : found) w.handler.onFound(std::make_shared<const ipc::CacheFound>(std::move(f)));
      w.handler.onAnswer(a);
    }
    run();
  }

  // The clipboard: writes go to `written`; each read waits in `reads` until the test answers it.
  bool clipboardMayWrite = true, clipboardMayRead = true;
  std::string written;
  std::vector<std::function<void(bool, const std::string&)>> reads;
  bool mayScriptClipboard() override { return clipboardMayWrite; }
  void setClipboard(const std::string& text) override { written = text; }
  uint32_t askClipboard(std::function<void(bool, const std::string&)> then) override {
    if (!clipboardMayRead) return 0;
    reads.push_back(std::move(then));
    return static_cast<uint32_t>(reads.size());
  }

  uint32_t fetch(FetchRequest request, FetchHandler handler) override {
    const uint32_t id = ++lastFetch;
    active.insert(id);
    requests.push_back(request);
    const auto it = answers.find(request.url);
    const Answer a = it == answers.end() ? Answer{"", "text/plain", 404} : it->second;
    const std::string url = request.url;
    // A script loaded without CORS gets its body, as a page's does, with only the head telling that it is opaque.
    const bool wantsOpaque = request.wantsOpaque || request.kind == FetchRequest::Kind::Script;
    tasks.emplace(time + 10, [this, id, a, url, handler, wantsOpaque] {
      if (!active.contains(id)) return;
      if (a.status == 0) return handler.onEnd("no connection");
      ResponseHead head;
      head.url = url;
      head.status = a.status;
      head.statusText = a.status == 200 ? "OK" : "Not Found";
      head.mimeType = a.mimeType;
      head.headers = a.headers;
      head.headers.push_back({"Content-Type", a.mimeType});
      head.isOpaque = a.isOpaque;
      head.location = a.location;
      const bool hides = a.isOpaqueRedirect || (a.isOpaque && !wantsOpaque);
      if (hides) {
        head.url.clear();
        head.status = 0;
        head.statusText.clear();
        head.headers.clear();
      }
      handler.onStart(head);
      if (!active.contains(id)) return;
      if (!hides) handler.onData({reinterpret_cast<const uint8_t*>(a.body.data()), a.body.size()});
      if (active.contains(id)) handler.onEnd("");
    });
    return id;
  }
  uint32_t openSocket(SocketRequest request, SocketHandler handler) override {
    socket = std::move(request);
    sockets = std::move(handler);
    return 1;
  }
  void sendToSocket(uint32_t, bool isText, std::string message) override { toSocket += (isText ? "text" : "bytes") + message + "|"; }
  void closeSocket(uint32_t, uint16_t code, const std::string& reason) override { toSocket += "close" + std::to_string(code) + reason + "|"; }
  SocketRequest socket;  // the last one
  SocketHandler sockets;
  std::string toSocket;
  void cancelFetch(uint32_t id) override { active.erase(id); }
  void runAfter(std::chrono::milliseconds delay, std::function<void()> task) override { tasks.emplace(time + delay.count(), std::move(task)); }
  void console(const std::string& level, const std::string& text) override {
    if (!out.empty()) out += '\n';
    out += level == "log" ? text : level + ": " + text;
  }
  // What scripts ask, as "kind:text:initial", and the answers that the user gives, in order.
  std::vector<std::string> asked;
  std::deque<DialogAnswer> dialogAnswers;
  DialogAnswer ask(DialogKind kind, const std::string& text, const std::string& initial) override {
    asked.push_back(std::to_string(static_cast<int>(kind)) + ":" + text + ":" + initial);
    if (dialogAnswers.empty()) return {};
    const DialogAnswer answer = dialogAnswers.front();
    dialogAnswers.pop_front();
    return answer;
  }
  void documentChanged() override { ++changes; }
  void scheduleFrame() override {
    tasks.emplace(time, [this] { context->runFrameCallbacks(context->now()); });
  }
  bool hasPendingSheets() override { return pendingSheets; }
  void resumeParser() override {
    parser->resume();
    pump();
  }
  void writeDocument(const std::string& html) override {
    parser->insert(html);
    while (parser->isPaused()) {
      dom::Element* script = parser->takeScript();
      if (!script || !context->scripts().parsed(*script)) break;
      parser->resumeInserted();
    }
  }
  void parserScriptStarts() override { starts.push_back(parser->beginScript()); }
  void parserScriptEnds() override {
    parser->endScript(starts.back());
    starts.pop_back();
  }
  std::vector<size_t> starts;
  void openDocument() override {}
  void closeDocument() override {}
  Metrics metrics(const dom::Element&) override { return {}; }
  std::optional<css::ComputedStyle> style(const dom::Element& e, std::optional<css::PseudoElement>) override {
    css::StyleEngine engine(document, {});
    std::vector<const dom::Element*> chain;
    for (const dom::Element* p = &e; p; p = p->parentElement()) chain.push_back(p);
    css::ComputedStyle s;
    for (size_t i = chain.size(); i-- > 0;) s = engine.styleFor(*chain[i], i + 1 == chain.size() ? nullptr : &s);
    return s;
  }
  dom::Element* elementAt(float, float) override { return nullptr; }
  void scrollTo(float x, float y) override { scroll = {x, y}; }
  using Client::scrollPosition;
  using Client::scrollTo;
  std::pair<float, float> scrollPosition() override { return scroll; }
  css::Viewport viewport() override { return {800, 600, 1}; }
  bool matchesMedia(const std::string& query) override {
    css::StyleEngine engine(document, {});
    engine.setViewport(viewport());
    return engine.matchesMedia(query);
  }
  ImageState imageState(const dom::Element&) override { return {}; }
  void imageChanged(dom::Element&) override {}
  void metaChanged(dom::Element&, bool) override {}
  bool allowsInline(csp::Inline, const std::string&, const csp::Credentials&, dom::Element*, bool) override { return true; }
  bool allowsEval(const std::string&) override { return true; }
  bool allowsStyle(dom::Element&) override { return true; }
  bool allowsBase(const url::Url&) override { return true; }
  bool allowsConnection(const std::string&) override { return true; }
  bool hidesNonces() override { return false; }
  bool requiresTrustedTypes() override { return isTrustRequired; }
  bool allowsUntrusted(const std::string& sink, const std::string& source) override {
    untrusted.push_back(sink + "|" + source);
    return false;
  }
  bool allowsTrustedTypePolicy(const std::string& name, bool isKnown) override { return name != "forbidden" && !isKnown; }
  bool isTrustRequired = false;
  std::vector<std::string> untrusted;
  void setFocus(dom::Element* e) override { focus = e; }
  dom::Element* focused() override { return focus; }
  void reportInvalid(dom::Element& e) override { focus = &e; }
  dom::Element* beforeClick(dom::Node& target) override { return dom::asElement(&target); }
  void afterClick(dom::Element& e, bool isCancelled, bool, float, float) override {
    if (!isCancelled && dom::isSubmitButton(e) && dom::formOwner(e)) requestSubmit(*context, *dom::formOwner(e), &e);
  }
  void submit(dom::Element& form, dom::Element*) override { console("submit", form.id().str()); }
  void navigate(const std::string& to, bool replace) override { console(replace ? "replace" : "navigate", to); }
  void reload() override { console("reload", ""); }
  void go(int offset) override { console("go", std::to_string(offset)); }
  uint32_t historyLength() override { return 3; }
  Frame* openWindow(const std::string& to, const std::string&) override { return console("open", to), nullptr; }
  void setUrl(const std::string& to, bool replace) override { console(replace ? "replaced" : "pushed", to); }
  std::string cookies() override { return cookie; }
  void setCookie(const std::string& c) override { cookie = c; }
  void broadcast(const std::string& name, const std::string& message) override { broadcasts.emplace_back(name, message); }
  std::vector<std::pair<std::string, std::string>> broadcasts;
  // Each shared worker that the page has connected to: the request, and the end that goes to the other process.
  bool connectShared(const SharedRequest& request, std::shared_ptr<PortEnd> end, std::function<void()> onFailed) override {
    shared.emplace_back(request, std::move(end));
    failures.push_back(std::move(onFailed));
    return true;
  }
  std::vector<std::pair<SharedRequest, std::shared_ptr<PortEnd>>> shared;
  std::vector<std::function<void()>> failures;
  // Each worker that is started, as it is set up. None runs: the start fails, as it does without a thread.
  std::vector<WorkerSetup> started;
  uint32_t startWorker(WorkerSetup setup, WorkerHandler) override {
    started.push_back(std::move(setup));
    return 0;
  }
  StorageArea* storage(bool isSession) override { return isSession ? &session : &local; }

  Frame* frameOf(const dom::Element& e) override {
    for (Frame* f : context->frame().children()) {
      if (f->element() == &e) return f;
    }
    return nullptr;
  }
  // As a page does it that goes while others of its origin stay.
  void retire() {
    parser.reset();
    Context::retire(std::move(context), std::move(ownDocument));
  }

  std::unique_ptr<dom::Document> ownDocument = std::make_unique<dom::Document>();
  dom::Document& document = *ownDocument;
  std::unique_ptr<Context> context;
  std::unique_ptr<html::Parser> parser;
  std::map<std::string, Answer> answers;
  std::vector<FetchRequest> requests;
  std::multimap<int64_t, std::function<void()>> tasks;
  std::set<uint32_t> active;
  uint32_t lastFetch = 0;
  int64_t time = 0;
  int changes = 0;
  bool pendingSheets = false, isParsed = false;
  std::string out, cookie;
  dom::Element* focus = nullptr;
  std::pair<float, float> scroll;
  Area local, session;
};

// What the script writes to the console and its value, in a page with this body.
std::string result(const std::string& script, const std::string& body = "") {
  Fake page("<!DOCTYPE html><body>" + body);
  return page.eval(script);
}

// `text` as a literal in a script.
std::string inspectable(const std::string& text) {
  std::string out = "'";
  for (const char c : text) out += c == '\t' ? "\\t" : c == '\'' ? "\\'" : std::string(1, c);
  return out + "'";
}

}  // namespace

TEST(nodes) {
  EXPECT_EQ(result("document.body.innerHTML = '<p id=a>x</p>'; document.getElementById('a').textContent"), "x");
  EXPECT_EQ(result("const d = document.createElement('div'); d.append('a', document.createElement('br')); d.className = 'x y'; d.outerHTML"),
            "<div class=\"x y\">a<br></div>");
  EXPECT_EQ(result("[...document.querySelectorAll('p')].map(p => p.textContent).join()", "<p>1<p>2<p>3"), "1,2,3");
  EXPECT_EQ(result("p.firstChild === p.firstChild && p instanceof HTMLParagraphElement && p.nodeType === Node.ELEMENT_NODE", "<p id=p>1"), "true");
  EXPECT_EQ(result("p.dataset.fooBar = 1; p.classList.toggle('a'); p.classList.add('b'); p.outerHTML", "<p id=p>"),
            "<p id=\"p\" data-foo-bar=\"1\" class=\"a b\"></p>");
  EXPECT_EQ(result("const l = document.getElementsByTagName('i'); const n = l.length; document.body.append(document.createElement('i')); n + ',' + l.length", "<i></i>"),
            "1,2");
  EXPECT_EQ(result("try { document.body.appendChild(document.documentElement) } catch (e) { e.name + ' ' + (e instanceof DOMException) + ' ' + e.code }"),
            "HierarchyRequestError true 3");
  EXPECT_EQ(result("try { document.createElement('') } catch (e) { e.name }"), "InvalidCharacterError");
  EXPECT_EQ(result("q.closest('div').id + q.matches('#d > p') + d.querySelector(':scope > p').id", "<div id=d><p id=q>"), "dtrueq");
  EXPECT_EQ(result("const f = document.createDocumentFragment(); f.append('a', 'b'); d.append(f); d.normalize(); d.childNodes.length + d.innerHTML", "<div id=d>"),
            "1ab");
  EXPECT_EQ(result("t.content.firstChild.id + t.innerHTML", "<template id=t><b id=x></b></template>"), "x<b id=\"x\"></b>");
}

TEST(events) {
  EXPECT_EQ(result("const log = []; for (const e of [window, document, document.body, p]) for (const c of [true, false]) "
                   "e.addEventListener('x', ev => log.push((ev.currentTarget.nodeName || 'W') + ev.eventPhase), c);"
                   "p.dispatchEvent(new Event('x', {bubbles: true})); log.join(' ')", "<p id=p>"),
            "W1 #document1 BODY1 P2 P2 BODY3 #document3 W3");
  EXPECT_EQ(result("p.onclick = e => { e.preventDefault(); console.log(e.type, e.isTrusted, e instanceof PointerEvent) }; p.click()", "<p id=p>"),
            "click false true");
  EXPECT_EQ(result("p.click()", "<p id=p onclick='console.log(this.id, event.type)'>"), "p click");
  EXPECT_EQ(result("p.addEventListener('a', () => console.log(1), {once: true}); p.dispatchEvent(new Event('a')); p.dispatchEvent(new Event('a'))", "<p id=p>"), "1\ntrue");
  EXPECT_EQ(result("p.addEventListener('a', () => { throw new Error('no') }); p.dispatchEvent(new CustomEvent('a', {detail: 5})); console.log('on')", "<p id=p>")
                .starts_with("error: Uncaught Error: no"),
            true);
  EXPECT_EQ(result("const t = new EventTarget; t.addEventListener('a', {handleEvent(e) { console.log(e.detail) }}); t.dispatchEvent(new CustomEvent('a', {detail: 5}))"),
            "5\ntrue");
  EXPECT_EQ(result("const c = new AbortController; p.addEventListener('a', () => console.log(1), {signal: c.signal}); c.abort(); p.dispatchEvent(new Event('a')); c.signal.reason.name", "<p id=p>"),
            "AbortError");
}

TEST(dialogs) {
  Fake page("<!DOCTYPE html><body>");
  page.dialogAnswers = {{.isAccepted = true}, {.isAccepted = false}, {.isAccepted = true, .text = "typed"}};
  EXPECT_EQ(page.eval("[alert('a\\r\\nb\\rc'), confirm('c'), prompt('d', 'e'), prompt('f'), alert()].map(String).join()"),
            "undefined,false,typed,null,undefined");
  EXPECT_EQ(page.asked.size(), size_t{5});
  EXPECT_EQ(page.asked[0], "0:a\nb\nc:");
  EXPECT_EQ(page.asked[2], "2:d:e");
  EXPECT_EQ(page.asked[4], "0::");
}

TEST(clipboard) {
  Fake page("<!DOCTYPE html><body>");
  EXPECT_EQ(page.eval("void navigator.clipboard.writeText('hi').then(() => console.log('wrote'))"), "wrote");
  EXPECT_EQ(page.written, "hi");
  page.clipboardMayWrite = false;
  EXPECT_EQ(page.eval("void navigator.clipboard.writeText('no').catch(e => console.log(e.name))"), "NotAllowedError");
  EXPECT_EQ(page.written, "hi");
  // Only the text is written: the other types are ignored, and without text there is nothing to write.
  page.clipboardMayWrite = true;
  EXPECT_EQ(page.eval("void navigator.clipboard.write([new ClipboardItem({'image/png': new Blob(['x'])})]).catch(e => console.log(e.name))"),
            "NotAllowedError");
  EXPECT_EQ(page.eval("void navigator.clipboard.write([new ClipboardItem({'image/png': new Blob(['x']), 'text/plain': new Blob(['blob text'])})])"
                      ".then(() => console.log('ok'))"),
            "ok");
  EXPECT_EQ(page.written, "blob text");
  EXPECT_EQ(page.eval("void navigator.clipboard.write([new ClipboardItem({'text/plain': Promise.resolve('later')})]).then(() => console.log('kept'))"),
            "kept");
  EXPECT_EQ(page.written, "later");
  EXPECT_EQ(page.eval("const i = new ClipboardItem({'text/plain': 'a', 'image/png': new Blob(['x'])});"
                      "[i.types.join(), ClipboardItem.supports('text/plain'), ClipboardItem.supports('image/png')].join()"),
            "text/plain,image/png,true,false");
  EXPECT_EQ(page.eval("void new ClipboardItem({'text/plain': Promise.resolve(new Blob(['kept']))}).getType('text/plain').then(b => b.text()).then(t => console.log(t))"),
            "kept");
  EXPECT_EQ(page.eval("void new ClipboardItem({'text/plain': 'a'}).getType('image/png').catch(e => console.log(e.name))"), "NotFoundError");
  // Reading waits for the answer, and a refusal is NotAllowedError.
  page.eval("navigator.clipboard.readText().then(t => console.log('got', t), e => console.log('refused', e.name))");
  EXPECT_EQ(page.reads.size(), size_t{1});
  page.reads[0](true, "pasted");
  EXPECT_EQ(page.eval("void 0"), "got pasted");
  page.clipboardMayRead = false;
  EXPECT_EQ(page.eval("void navigator.clipboard.read().catch(e => console.log(e.name))"), "NotAllowedError");
  EXPECT_EQ(page.reads.size(), size_t{1});
}

TEST(clipboard_is_undefined_where_insecure) {
  Fake page("<!DOCTYPE html><body>", {}, {}, "http://example.com/");
  EXPECT_EQ(page.eval("typeof navigator.clipboard"), "undefined");
  Fake local("<!DOCTYPE html><body>", {}, {}, "http://127.0.0.1/");
  EXPECT_EQ(local.eval("typeof navigator.clipboard"), "object");
}

TEST(tasks) {
  EXPECT_EQ(result("setTimeout(() => console.log('timer')); Promise.resolve().then(() => console.log('job')); queueMicrotask(() => console.log('micro')); console.log('now')"),
            "now\njob\nmicro\ntimer");
  EXPECT_EQ(result("let n = 0; const i = setInterval((a) => { console.log(a + n); if (++n == 3) clearInterval(i) }, 10, 'x')"), "x0\nx1\nx2");
  EXPECT_EQ(result("requestAnimationFrame(t => console.log(typeof t))").ends_with("number"), true);
  EXPECT_EQ(result("setTimeout('console.log(7)')").ends_with("7"), true);
  EXPECT_EQ(result("new MutationObserver(r => console.log(r.length, r[0].type, r[0].addedNodes.length, r[1].attributeName, r[1].oldValue))"
                   ".observe(p, {childList: true, attributes: true, attributeOldValue: true}); p.append('a'); p.id = 'q'", "<p id=p>"),
            "q\n2 childList 1 id p");
  EXPECT_EQ(result("addEventListener('unhandledrejection', e => { e.preventDefault(); console.log(e.reason) }); Promise.reject(3); undefined"), "3");
  EXPECT_EQ(result("window.onerror = (m, u, l, c, e) => { console.log(m, e.message); return true }; setTimeout(() => { throw new Error('x') }); undefined"),
            "Uncaught Error: x x");
}

TEST(errors_of_a_muted_script_are_hidden_wherever_they_come_from) {
  // Loaded without CORS from another origin, so the page may not see what they throw. The later one is a function of
  // the script, called from a timer; the other one is loaded with CORS and is not muted.
  Fake::Answer top;
  top.body = "throw new Error('top')";
  top.isOpaque = true;
  Fake::Answer muted;
  muted.body = "window.later = () => { throw new Error('secret') }";
  muted.isOpaque = true;
  Fake::Answer loud;
  loud.body = "window.loud = () => { throw new Error('loud') }";
  const std::map<std::string, Fake::Answer> files = {
      {"https://other.example/top.js", top}, {"https://other.example/lib.js", muted}, {"https://other.example/loud.js", loud}};
  EXPECT_EQ(Fake("<script>window.onerror = (m, u, l, c, e) => {"
                 " console.log([m, u.length > 0, l > 0, c > 0, e === null].join('|')); return true }</script>"
                 "<script src='https://other.example/top.js'></script>"
                 "<script src='https://other.example/lib.js'></script>"
                 "<script src='https://other.example/loud.js'></script>"
                 "<script>setTimeout(() => later()); setTimeout(() => loud())</script>",
                 files)
                .out,
            "Script error.|false|false|false|true\nScript error.|false|false|false|true\nUncaught Error: loud|true|true|true|false");
}

TEST(scripts) {
  const std::map<std::string, Fake::Answer> files = {
      {"https://example.com/dir/a.js", {"console.log('a', document.currentScript.id)"}},
      {"https://example.com/dir/d.js", {"console.log('d', document.readyState)"}},
      {"https://example.com/dir/m.js", {"import {x} from './n.js'; import j from './j.json' with {type: 'json'}; console.log('m', x, j.a); import('./l.js').then(l => console.log(l.default))"}},
      {"https://example.com/dir/n.js", {"export const x = import.meta.url"}},
      {"https://example.com/dir/l.js", {"export default 'late'"}},
      {"https://example.com/dir/j.json", {"{\"a\": 5}", "application/json"}}};
  EXPECT_EQ(Fake("<script>document.addEventListener('DOMContentLoaded', () => console.log('loaded', document.readyState))</script>"
                 "<script defer src=d.js></script><script>console.log(1, document.querySelectorAll('p').length)</script><p>"
                 "<script id=s src=a.js></script><script>console.log(2)</script>", files).out,
            "1 0\na s\n2\nd interactive\nloaded interactive");
  EXPECT_EQ(Fake("<script type=module src=m.js></script><script type=module>console.log('inline', this)</script><script nomodule>console.log('old')</script>", files).out,
            "m https://example.com/dir/n.js 5\ninline undefined\nlate");
  EXPECT_EQ(Fake("<script>document.write('<p id=w>1<script>console.log(w.outerHTML)<\\/script>'); console.log('after')</script><i></i>").out,
            "<p id=\"w\">1<script>console.log(w.outerHTML)</script></p>\nafter");
  // Of the ways to insert a script only some make it run.
  EXPECT_EQ(result("document.body.innerHTML = '<script>console.log(1)<\\/script><img src=x onerror=1>'; const s = document.createElement('script'); s.text = 'console.log(2)'; document.body.append(s); console.log(3)"),
            "2\n3");
  EXPECT_EQ(Fake("<script src=no.js onerror='console.log(\"failed\")'></script><script>console.log('on')</script>").out, "failed\non");
  EXPECT_EQ(Fake("<script type=module>import './no.js'</script><script type=text/template>nothing</script>").out,
            "error: TypeError: the module 'https://example.com/dir/no.js' could not be loaded: 'text/plain' is not the type of a module");
}

TEST(forms) {
  const char* const kForm = "<form id=f><input id=n name=n required><input type=checkbox name=c id=c checked value=yes><select id=s name=s><option>1<option value=two selected>2</select>"
                            "<button id=b>Go</button></form>";
  EXPECT_EQ(result("f.elements.length + f.n.name + f.s.value + s.selectedIndex + s.options[0].text + c.checked", kForm), "4ntwo11true");
  EXPECT_EQ(result("n.addEventListener('invalid', () => console.log('invalid')); f.onsubmit = () => console.log('no'); b.click()", kForm), "invalid");
  EXPECT_EQ(result("n.value = 'x'; f.onsubmit = e => console.log(e.submitter.id, new URLSearchParams(new FormData(f)) + ''); b.click()", kForm), "b n=x&c=yes&s=two\nsubmit: f");
  EXPECT_EQ(result("n.value = 'x'; f.onsubmit = e => e.preventDefault(); b.click()", kForm), "");
  EXPECT_EQ(result("n.value = 'x'; f.onsubmit = () => { console.log('once'); f.requestSubmit() }; f.requestSubmit()", kForm), "once\nsubmit: f");
  EXPECT_EQ(result("n.value = 'x'; f.reset(); n.value + '|' + n.validity.valueMissing + n.checkValidity()", kForm), "|truefalse");
  EXPECT_EQ(result("n.pattern = '[a-c]+'; n.value = 'abx'; const x = n.validity.patternMismatch; n.value = 'abc'; x + ',' + n.validity.valid", kForm), "true,true");
  EXPECT_EQ(result("i.stepUp(2); i.value + ' ' + i.valueAsNumber", "<input id=i type=number value=3 step=0.5>"), "4 4");
  EXPECT_EQ(result("i.valueAsDate.toISOString() + i.valueAsNumber", "<input id=i type=date value=2024-02-29>"), "2024-02-29T00:00:00.000Z1709164800000");
  EXPECT_EQ(result("n.value = 'h\xC3\xA9llo'; n.setSelectionRange(1, 3); n.setRangeText('E'); n.value + n.selectionStart + n.selectionEnd", kForm), "hElo12");
}

TEST(named_elements) {
  EXPECT_EQ(result("document.login.user.value + document.forms.login[1].name + login.user.id + ('nothing' in login) + login.action", "<form name=login id=login><input name=user id=u value=x><input name=pass></form>"),
            "xpassufalsehttps://example.com/dir/page?q=1#part");
}

TEST(styles) {
  EXPECT_EQ(result("p.style.color = 'RED'; p.style.marginTop = '0'; p.style.nothing = 1; p.style.width = 'x'; p.getAttribute('style')", "<p id=p>"), "color: red; margin-top: 0px;");
  EXPECT_EQ(result("p.style.marginLeft + p.style.margin + '|' + p.style.length + p.style[0]; ", "<p id=p style='margin: 1px 2px'>"), "2px1px 2px|4margin-top");
  EXPECT_EQ(result("p.style.marginLeft = '5px'; p.style.margin + '|' + p.style.removeProperty('margin-top') + '|' + p.style.cssText", "<p id=p style='margin: 1px'>"),
            "1px 1px 1px 5px|1px|margin-right: 1px; margin-bottom: 1px; margin-left: 5px;");
  EXPECT_EQ(result("p.style.setProperty('--x', ' a b '); p.style.setProperty('color', '#f00', 'important'); p.style.getPropertyValue('--x') + p.style.color + p.style.getPropertyPriority('color')", "<p id=p>"),
            "a brgb(255, 0, 0)important");
  EXPECT_EQ(result("const s = getComputedStyle(p); [s.color, s.fontSize, s.display, s.getPropertyValue('margin-top'), s.fontWeight].join()", "<p id=p style='font: bold 2em x; color: rgba(1,2,3,.5)'>"),
            "rgba(1, 2, 3, 0.5),32px,block,32px,700");
  EXPECT_EQ(result("matchMedia('(min-width: 500px)').matches + ',' + matchMedia('(max-width: 500px)').matches"), "true,false");
  EXPECT_EQ(result("'color' in p.style && !('nothing' in p.style) && 'webkitBoxSizing' in p.style", "<p id=p>"), "true");
}

TEST(window) {
  EXPECT_EQ(result("[location.pathname, location.search, location.hash, location.origin, window === self, window.document === document].join()"),
            "/dir/page,?q=1,#part,https://example.com,true,true");
  EXPECT_EQ(result("location.href = 'x'; location.replace('/y'); location.hash = '#z'"), "navigate: https://example.com/dir/x\nreplace: https://example.com/y\nnavigate: https://example.com/dir/page?q=1#z\n#z");
  EXPECT_EQ(result("history.pushState({a: [1]}, '', '/new'); location.pathname + history.state.a[0] + (history.state === history.state)"), "pushed: https://example.com/new\n/new1true");
  EXPECT_EQ(result("try { history.pushState(1, '', 'https://other.com/') } catch (e) { e.name }"), "SecurityError");
  EXPECT_EQ(result("btoa('Hi\\xff!') + atob('SGk=')"), "SGn/IQ==Hi");
  EXPECT_EQ(result("addEventListener('message', e => console.log(e.data.x, e.origin)); postMessage({x: 1}, '*')"), "1 https://example.com");
  EXPECT_EQ(result("document.cookie = 'a=b'; document.cookie"), "a=b");
  EXPECT_EQ(result("scrollTo(3, 4); scrollBy({top: 1}); scrollX + ',' + scrollY"), "3,5");
  EXPECT_EQ(result("var top1 = 1; window.top1 + typeof window.nothing + ('onload' in window) + Object.prototype.toString.call(window)"), "1undefinedtrue[object Window]");
  EXPECT_EQ(result("crypto.getRandomValues(new Uint8Array(4)).length + crypto.randomUUID().length"), "40");
  EXPECT_EQ(result("performance.mark('a'); performance.measure('b', 'a').duration >= 0 && performance.getEntries().length"), "2");
}

TEST(location_hash) {
  EXPECT_EQ(result("location.hash = ''; undefined"), "navigate: https://example.com/dir/page?q=1#");
  EXPECT_EQ(result("location.hash = '#x'; undefined"), "navigate: https://example.com/dir/page?q=1#x");
  EXPECT_EQ(result("location.hash = 'part'; undefined"), "");
}

TEST(storage) {
  EXPECT_EQ(result("localStorage.a = 1; localStorage.setItem('b', '\\ud800'); localStorage.length + localStorage.a + (localStorage.getItem('b') === '\\ud800') + Object.keys(localStorage) + localStorage.getItem('no')"),
            "21truea,bnull");
  EXPECT_EQ(result("delete localStorage.a; localStorage.a = 'x'; delete localStorage.a; localStorage.a + ',' + sessionStorage.length"), "undefined,0");
  EXPECT_EQ(result("try { localStorage.a = 'x'.repeat(200) } catch (e) { e.name + e.code }"), "QuotaExceededError22");
  Fake page("");
  page.eval("onstorage = e => console.log(e.key, e.oldValue, e.newValue, e.url, e.storageArea === localStorage)");
  page.out.clear();
  page.context->storageChanged(u"k", std::nullopt, u"v", "https://example.com/other");
  EXPECT_EQ(page.out, "k null v https://example.com/other true");
}

TEST(urls) {
  EXPECT_EQ(result("const u = new URL('../b?x=1&y=2#h', 'http://a.com:8080/c/d/'); u.searchParams.append('z', 'a b'); u.port = 80; u.hash = ''; u.href"), "http://a.com/c/b?x=1&y=2&z=a+b");
  EXPECT_EQ(result("const u = new URL('https://u:p@a.com/x'); u.host = 'b.com:99'; u.pathname = 'a?b'; u.username = 'q@'; u.protocol = 'http'; u + ''"), "http://q%40:p@b.com:99/a%3Fb");
  EXPECT_EQ(result("[...new URLSearchParams({a: '1', b: '&'})].join('|') + new URLSearchParams([['x', 'y']]) + new URLSearchParams('?a=%41&a=+').getAll('a')"), "a,1|b,&x=yA, ");
  EXPECT_EQ(result("try { new URL('x') } catch (e) { e.name + URL.canParse('x') + URL.canParse('x', 'http://a') }"), "TypeErrorfalsetrue");
}

TEST(fetching) {
  const std::map<std::string, Fake::Answer> files = {
      {"https://example.com/data", {"{\"a\": [1, 2]}", "application/json", 200, {{"X-Y", "z"}}}}, {"https://example.com/gone", {"", "", 0}}};
  Fake page("", files);
  EXPECT_EQ(page.eval("fetch('/data').then(async r => console.log(r.ok, r.status, r.headers.get('x-y'), (await r.json()).a.length, r.bodyUsed)); undefined"), "true 200 z 2 true");
  EXPECT_EQ(page.eval("fetch('/gone').catch(e => console.log(e.name, e.message)); undefined"), "TypeError Failed to fetch: no connection");
  EXPECT_EQ(page.eval("fetch('/none').then(r => console.log(r.ok, r.status)); undefined"), "false 404");
  page.requests.clear();
  page.eval("fetch('/data', {method: 'post', body: new URLSearchParams({a: 'b'}), headers: {'X-A': ' 1 ', Cookie: 'no'}})");
  EXPECT_EQ(page.requests.size(), 1u);
  EXPECT_EQ(page.requests[0].method, "POST");
  EXPECT_EQ(*page.requests[0].body.all(1000), "a=b");
  EXPECT_EQ(page.requests[0].headers.size(), 2u);
  EXPECT_EQ(page.requests[0].headers[0].value, "1");
  EXPECT_EQ(page.eval("const c = new AbortController; fetch('/data', {signal: c.signal}).catch(e => console.log(e.name)); c.abort()"), "AbortError");
  EXPECT_EQ(page.eval("const x = new XMLHttpRequest; x.responseType = 'json'; x.onreadystatechange = () => console.log(x.readyState); x.onload = () => console.log(x.response.a, x.getResponseHeader('X-Y')); x.open('GET', 'data'); x.open('GET', '/data'); x.send()"),
            "1\n2\n3\n4\n[1, 2] z");
  EXPECT_EQ(page.eval("const y = new XMLHttpRequest; y.onerror = e => console.log(e.type, y.status); y.open('GET', '/gone'); y.send()"), "error 0");
  EXPECT_EQ(page.eval("new Response('x', {headers: {a: 'b'}}).clone().text().then(t => console.log(t)); undefined"), "x");
  EXPECT_EQ(page.eval("const f = new FormData; f.append('a', 'b'); f.append('f', new File(['12', new Uint8Array([51])], 'n.txt', {type: 'text/plain'}));"
                      "new Response(f).formData().then(async g => console.log(g.get('a'), g.get('f').name, await g.get('f').text(), [...g.keys()].join())); undefined"),
            "b n.txt 123 a,f");
  EXPECT_EQ(page.eval("fetch(URL.createObjectURL(new Blob(['blob'], {type: 'a/b'}))).then(async r => console.log(await r.text(), r.headers.get('content-type'))); undefined"), "blob a/b");
  EXPECT_EQ(page.eval("const d = new TextDecoder; d.decode(new Uint8Array([0xe2, 0x82]), {stream: true}) + d.decode(new Uint8Array([0xac])) + new TextEncoder().encode('\xE2\x82\xAC').length"), "\xE2\x82\xAC" "3");
}

TEST(clones) {
  EXPECT_EQ(result("const o = {d: new Date(5), m: new Map([[1, new Set([2])]]), r: /a/g, a: [1,,3], n: null, b: 12n, e: new RangeError('x'), t: new Uint16Array([1, 2])}; o.self = o;"
                   "const c = structuredClone(o); [c.self === c, c.d.getTime(), c.m.get(1).has(2), c.r.flags, c.a.length, 1 in c.a, c.n, c.b, c.e instanceof RangeError, c.e.message, c.t[1], c.t !== o.t].join()"),
            "true,5,true,g,3,false,,12,true,x,2,true");
  EXPECT_EQ(result("try { structuredClone({f() {}}) } catch (e) { e.name }"), "DataCloneError");
  EXPECT_EQ(result("try { structuredClone(document.body) } catch (e) { e.name }"), "DataCloneError");
}

TEST(console) {
  EXPECT_EQ(result("const o = {a: 1, b: ['x', null], get c() { return 1 }}; o.o = o; console.log('%s is %d', 'x', 5.5, o, document.body, new Map([[1, 2]]), () => 1)"),
            "x is 5 {a: 1, b: [\"x\", null], c: [getter], o: [circular]} <body> Map(1) {1 => 2} function (anonymous)");
}

// Cycles between nodes and scripts must go, and nothing else.
TEST(garbage) {
  Fake page("<div id=root></div>");
  EXPECT_EQ(page.eval("for (let i = 0; i < 1000; i++) { const d = document.createElement('div'); d.append(document.createElement('p')); d.onclick = () => d; d.self = d; }"
                      "var kept = document.createElement('div'); kept.append(document.createElement('b')); kept.firstChild.mark = 7; undefined"), "");
  page.context->vm().heap().collect();
  page.context->sweep(page.parser->nodes(), [](dom::Node&) {});
  EXPECT(page.document.nodeCount() < 100);
  EXPECT_EQ(page.eval("kept.firstChild.mark"), "7");
}

TEST(svg_scripts) {
  Fake page("<body><svg><script>console.log(document.currentScript instanceof SVGScriptElement)</script></svg>");
  EXPECT_EQ(page.out, "true");
  EXPECT_EQ(result("d.innerHTML = '<svg><script>console.log(1)<\\/script></svg>'; d.innerHTML.length > 0", "<div id=d></div>"), "true");
  EXPECT_EQ(result("const s = document.createElementNS('http://www.w3.org/2000/svg', 'script'); s.textContent = 'console.log(1)'; document.body.append(s)"), "1");
}

TEST(written_documents) {
  EXPECT_EQ(result("const d = document.implementation.createHTMLDocument('x'); d.write('<p>1<script>console.log(1)<\\/script>'); d.write('<b>2'); const h = d.body.innerHTML;"
                   "d.close(); d.write('3'); h + '|' + d.title + d.body.innerHTML"),
            "<p>1<script>console.log(1)</script><b>2</b></p>|3");
  // The parser of a document must not outlive it, nor lose what it still needs.
  Fake page("");
  page.eval("var d = document.implementation.createHTMLDocument(''); d.write('<table><tr>'); d.querySelector('table').remove(); undefined");
  page.context->vm().heap().collect();
  page.context->sweep(page.parser->nodes(), [](dom::Node&) {});
  EXPECT_EQ(page.eval("d.write('<td>x</table>y'); d.body.textContent"), "y");
  page.eval("d.write('<p>'); d = null");
  page.context->vm().heap().collect();
  page.context->sweep(page.parser->nodes(), [](dom::Node&) {});
  page.context->sweep(page.parser->nodes(), [](dom::Node&) {});
  EXPECT_EQ(page.eval("1"), "1");
}

TEST(trusted_types) {
  const std::string body = "<div id=d></div><a id=a></a>";
  // Without the policy, anything goes and the types are only wrappers.
  EXPECT_EQ(result("const p = trustedTypes.createPolicy('p', {createHTML: s => s.toUpperCase()}); const h = p.createHTML('<b>x</b>'); d.innerHTML = h;"
                   "d.innerHTML + (h instanceof TrustedHTML) + trustedTypes.isHTML(h) + trustedTypes.isHTML({}) + p.name", body), "<b>X</b>truetruefalsep");
  EXPECT_EQ(result("try { trustedTypes.createPolicy('forbidden', {}) } catch (e) { e.name }"), "TypeError");
  EXPECT_EQ(result("try { new TrustedHTML } catch (e) { e.name }"), "TypeError");

  Fake page("<body>" + body);
  page.isTrustRequired = true;
  const auto refused = [&](const std::string& script) {
    page.untrusted.clear();
    const std::string error = page.eval("try { " + script + "; 'done' } catch (e) { e.name }");
    return error + (page.untrusted.empty() ? "" : " " + page.untrusted.front());
  };
  EXPECT_EQ(refused("d.innerHTML = '<b>'"), "TypeError Element innerHTML|<b>");
  EXPECT_EQ(refused("d.outerHTML = 'x'"), "TypeError Element outerHTML|x");
  EXPECT_EQ(refused("d.insertAdjacentHTML('beforeend', 'x')"), "TypeError Element insertAdjacentHTML|x");
  EXPECT_EQ(refused("document.write('x', 'y')"), "TypeError Document write|xy");
  EXPECT_EQ(refused("new DOMParser().parseFromString('x', 'text/html')"), "TypeError DOMParser parseFromString|x");
  EXPECT_EQ(refused("document.createElement('script').src = 'x'"), "TypeError HTMLScriptElement src|x");
  EXPECT_EQ(refused("document.createElement('script').text = 'x'"), "TypeError HTMLScriptElement text|x");
  EXPECT_EQ(refused("document.createElement('script').setAttribute('SRC', 'x')"), "TypeError HTMLScriptElement src|x");
  EXPECT_EQ(refused("d.setAttribute('onclick', 'x')"), "TypeError Element onclick|x");
  EXPECT_EQ(refused("setTimeout('x')"), "TypeError Window setTimeout|x");
  EXPECT_EQ(refused("d.textContent = '<b>'; d.setAttribute('title', 'x'); d.setHTML('<i>'); setTimeout(() => 1)"), "done");
  // The attribute counts only where it is one of the element itself.
  EXPECT_EQ(refused("const s = document.createElement('script'); s.setAttributeNS('urn:x', 'src', 'y.js'); document.body.append(s)"), "done");
  EXPECT(page.requests.empty());
  // Text that comes to a script in some other way is found when it would run.
  EXPECT_EQ(refused("const s = document.createElement('script'); s.append('console.log(1)'); document.body.append(s)"), "done HTMLScriptElement text|console.log(1)");
  EXPECT_EQ(page.untrusted.size(), 1u);
  // The default policy has the last word.
  EXPECT_EQ(page.eval("trustedTypes.createPolicy('default', {createHTML: (s, type, sink) => s == 'no' ? null : type + sink}); d.innerHTML = 'x'; d.innerHTML"),
            "TrustedHTMLElement innerHTML");
  EXPECT_EQ(refused("d.innerHTML = 'no'"), "TypeError Element innerHTML|no");
}

TEST(sanitizer) {
  const auto clean = [](const std::string& html, const std::string& options = "") {
    return result("d.setHTML(" + inspectable(html) + (options.empty() ? "" : ", " + options) + "); d.innerHTML", "<div id=d></div>");
  };
  EXPECT_EQ(clean("a<script>x</script>b<p onclick=x title=t>c</p>"), "ab<p title=\"t\">c</p>");
  EXPECT_EQ(clean("<a href=' java\tscript:x'>a</a><a href=/b>b</a>"), "<a>a</a><a href=\"/b\">b</a>");
  EXPECT_EQ(clean("<svg><script>x</script></svg><iframe src=x></iframe><object></object>c"), "<svg></svg>c");
  // No configuration makes this unsafe.
  EXPECT_EQ(clean("<script>x</script><p onclick=x id=i>", "{sanitizer: {elements: ['script', 'p'], attributes: ['onclick', 'id']}}"), "<p id=\"i\"></p>");
  EXPECT_EQ(clean("<img src=x onerror=y><template><script>x</script><b onfocus=x>b</b></template>", "{sanitizer: {}}"), "<img src=\"x\"><template><b>b</b></template>");
  EXPECT_EQ(clean("<b>1<i>2</i></b><!--c-->3", "{sanitizer: {replaceWithChildrenElements: ['b']}}"), "1<i>2</i>3");
  EXPECT_EQ(result("d.setHTML('a<i>x</i><!--c-->b', {sanitizer: {removeElements: ['i']}}); d.childNodes.length", "<div id=d></div>"), "1");
  EXPECT_EQ(result("d.setHTMLUnsafe('<p onclick=x>'); d.innerHTML", "<div id=d></div>"), "<p onclick=\"x\"></p>");
  EXPECT_EQ(result("Document.parseHTML('<title>t</title><script>x<\\/script>y').documentElement.outerHTML"), "<html><head><title>t</title></head><body>y</body></html>");
}

namespace {

// A page with an <iframe>, and the page in there.
struct Framed {
  explicit Framed(const std::string& address, const std::string& origin = "", uint32_t sandbox = 0, const std::string& html = "<!DOCTYPE html><body><p id=inner>in</p>")
      : outer("<!DOCTYPE html><body><iframe id=f></iframe>") {
    frame = std::make_shared<Frame>(&outer.context->frame(), outer.document.elementById("f"));
    frame->name = "kid";
    const bool isSame = origin.empty() && url::Url::parse(address)->origin() == outer.context->origin();
    Context::Settings s{.world = isSame ? outer.context->world().shared_from_this() : nullptr, .frame = frame, .origin = origin, .sandbox = sandbox};
    inner = std::make_unique<Fake>(html, std::map<std::string, Fake::Answer>(), std::move(s), address);
  }
  ~Framed() {
    if (inner) inner->retire();
  }
  std::string both(const std::string& script) {
    const std::string first = outer.eval(script);
    inner->out.clear();
    inner->run();
    return first + (first.empty() || inner->out.empty() ? "" : " ") + inner->out;
  }
  Fake outer;
  std::shared_ptr<Frame> frame;
  std::unique_ptr<Fake> inner;
};

}  // namespace

TEST(frames_of_the_same_origin) {
  Framed p("https://example.com/inner");
  EXPECT_EQ(p.outer.eval("f.contentWindow === window[0] && f.contentWindow === kid && length === 1 && frames.kid === f.contentWindow.window"), "true");
  EXPECT_EQ(p.outer.eval("f.contentDocument.getElementById('inner').textContent"), "in");
  EXPECT_EQ(p.outer.eval("f.contentWindow.inner.textContent"), "in");
  EXPECT_EQ(p.outer.eval("f.contentWindow.parent === window && f.contentWindow.top === self && parent === window && f.contentWindow !== window"), "true");
  EXPECT_EQ(p.outer.eval("f.contentWindow.frameElement === f"), "true");
  EXPECT_EQ(p.outer.eval("f.contentWindow.x = 7; kid.eval('x + 1')"), "8");
  EXPECT_EQ(p.outer.eval("[kid.Array === Array, new kid.Array() instanceof Array, Array.isArray(new kid.Array()), kid.document.body instanceof kid.HTMLElement].join()"),
            "false,false,true,true");
  // A node goes to the other document and works as before.
  EXPECT_EQ(p.outer.eval("const d = document.createElement('div'); d.textContent = 'moved'; const own = d; kid.document.body.append(d);"
                         "kid.document.body.lastChild === own && d.ownerDocument === kid.document && kid.document.body.textContent"),
            "inmoved");
  EXPECT_EQ(p.outer.eval("let seen = []; kid.addEventListener('ping', e => seen.push(e.target === kid, e.view === undefined)); kid.dispatchEvent(new kid.Event('ping')); seen.join()"),
            "true,true");
  EXPECT_EQ(p.outer.eval("seen = ''; new MutationObserver(l => console.log('seen ' + l.length)).observe(kid.document.body, {childList: true}); kid.document.body.append('x'); ''"),
            "seen 1");
  EXPECT_EQ(p.outer.eval("new Set([window, kid, kid.window, kid.parent]).size"), "2");
  EXPECT_EQ(p.inner->eval("parent.document.body.children[0].id + ' ' + (parent[0] === window) + ' ' + (window === self)"), "f true true");
  EXPECT_EQ(p.inner->eval("parent.location.href = 'other'; ''"), "");
}

TEST(frames_of_another_origin) {
  Framed p("https://other.example.com/inner");
  for (const char* refused : {"kid.document", "kid.x", "kid.x = 1", "kid.eval", "'x' in kid", "delete kid.x", "kid.localStorage",
                              "Object.defineProperty(kid, 'x', {value: 1})", "Object.getOwnPropertyDescriptor(kid, 'x')", "kid.location.href",
                              "kid.parent.frames[0].document"}) {
    const std::string answer = p.outer.eval(std::string("try { const v = ") + refused + "; v === undefined ? 'nothing' : 'got it' } catch (e) { e.name }");
    EXPECT_EQ(answer, "SecurityError");
  }
  EXPECT_EQ(p.outer.eval("f.contentDocument"), "null");
  EXPECT_EQ(p.outer.eval("[kid.parent === window, kid.top === window, kid.closed, kid.length, kid.window === kid, kid === f.contentWindow, Object.getPrototypeOf(kid), kid.then].join()"),
            "true,true,false,0,true,true,,");
  EXPECT_EQ(p.outer.eval("Object.prototype.toString.call(kid) + kid.postMessage.constructor.constructor('return typeof inner')()"), "[object Object]undefined");
  EXPECT_EQ(p.inner->eval("try { parent.document } catch (e) { e.name + (e instanceof DOMException) }"), "SecurityErrortrue");
  EXPECT_EQ(p.inner->eval("frameElement"), "null");
}

TEST(messages_between_frames) {
  for (const char* address : {"https://example.com/inner", "https://other.example.com/inner"}) {
    Framed p(address);
    p.inner->eval("onmessage = e => { console.log(e.origin, JSON.stringify(e.data), e.source === parent); e.source.postMessage('back', e.origin) }");
    p.outer.eval("onmessage = e => console.log(e.data, e.source === kid, e.origin)");
    EXPECT_EQ(p.both("kid.postMessage({a: [1, 2]}, '*')"), "https://example.com {\"a\":[1,2]} true");
    p.outer.out.clear();
    p.outer.run();
    EXPECT_EQ(p.outer.out, "back true " + url::Url::parse(address)->origin());
    EXPECT_EQ(p.both(std::string("kid.postMessage('x', '") + address + "')"), "https://example.com \"x\" true");
    EXPECT_EQ(p.both("kid.postMessage('x', 'https://wrong.example')").find("\"x\""), std::string::npos);
    EXPECT_EQ(p.both("try { kid.postMessage('x', 'not a url') } catch (e) { e.name }"), "SyntaxError");
  }
}

TEST(sandboxed_frames) {
  {
    Framed p("https://example.com/inner", "null", csp::kEverything & ~uint32_t{csp::kNoScripts});
    EXPECT_EQ(p.inner->eval("origin + ' ' + location.origin"), "null https://example.com");
    EXPECT_EQ(p.inner->eval("try { parent.document } catch (e) { e.name }"), "SecurityError");
    EXPECT_EQ(p.inner->eval("try { document.cookie } catch (e) { e.name }"), "SecurityError");
    EXPECT_EQ(p.inner->eval("try { top.location = 'https://evil.example/' } catch (e) { e.name }"), "SecurityError");
    EXPECT_EQ(p.outer.eval("try { kid.document } catch (e) { e.name }"), "SecurityError");
  }
  {
    // Of the same origin, but without scripts of its own.
    Framed p("https://example.com/inner", "", csp::kEverything & ~uint32_t{csp::kNoOrigin},
             "<!DOCTYPE html><body onclick='parent.hit = 1'><script>parent.hit = 1</script><p id=inner>in</p>");
    EXPECT_EQ(p.outer.eval("kid.document.body.click(); kid.document.body.append(kid.document.createElement('script')); typeof hit"), "undefined");
    EXPECT_EQ(p.outer.eval("try { kid.eval('1') } catch (e) { e.name }"), "EvalError");
    EXPECT_EQ(p.outer.eval("kid.document.body.addEventListener('click', () => console.log('mine')); kid.document.body.click()"), "mine");
  }
}

TEST(frames_that_are_gone) {
  Framed p("https://example.com/inner");
  p.outer.eval("var old = kid.document, node = old.getElementById('inner'), w = kid, f2 = kid.eval('(() => document.title + 1)'); kid.setTimeout(() => console.log('late'), 0); f.remove()");
  p.frame->close();
  p.inner->retire();
  p.inner.reset();
  p.outer.context->vm().heap().collect();
  EXPECT_EQ(p.outer.eval("node.textContent + f2() + w.closed + length + (old.defaultView === null)"), "in1true0false");
  EXPECT_EQ(p.outer.eval("document.body.append(node); node.parentNode === document.body && node.textContent"), "in");
  p.outer.eval("old = node = w = f2 = null; document.body.lastChild.remove()");
  for (int i = 0; i < 3; ++i) {
    p.outer.context->vm().heap().collect();
    p.outer.eval("''");
  }
  EXPECT_EQ(p.outer.eval("typeof kid"), "undefined");
}

TEST(svg_attributes_as_objects) {
  Fake p("<svg id=s viewBox='0 0 10 20' preserveAspectRatio='xMinYMax slice'><rect id=r width=10 x='2cm' class='a b'/>"
         "<text id=t x='1 2 3'></text><polygon id=o points='1,2 3,4'/><g id=g transform='translate(1 2) scale(3)'/><use id=u xlink:href='#r'/></svg>");
  p.eval("for (const e of document.querySelectorAll('[id]')) globalThis[e.id] = e");
  EXPECT_EQ(p.eval("[r, t, o, g, u, s].map((e) => e.constructor.name).join()"),
            "SVGRectElement,SVGTextElement,SVGPolygonElement,SVGGElement,SVGUseElement,SVGSVGElement");
  // They follow the attribute, and change it.
  EXPECT_EQ(p.eval("const w = r.width; r.setAttribute('width', 25); [w === r.width, w.baseVal === r.width.baseVal, w.baseVal.value, r.height.baseVal.value].join()"),
            "true,true,25,0");
  EXPECT_EQ(p.eval("w.baseVal.value = 7; r.getAttribute('width')"), "7");
  EXPECT_EQ(p.eval("w.baseVal.valueAsString = '3mm'; r.getAttribute('width') + w.baseVal.unitType"), "3mm7");
  EXPECT_EQ(p.eval("try { w.baseVal.valueAsString = '3 mm' } catch (e) { e.name + r.getAttribute('width') }"), "SyntaxError3mm");
  EXPECT_EQ(p.eval("try { w.animVal.value = 1 } catch (e) { e.name }"), "NoModificationAllowedError");
  EXPECT_EQ(p.eval("[s.viewBox.baseVal.height, s.preserveAspectRatio.baseVal.align, s.preserveAspectRatio.baseVal.meetOrSlice].join()"), "20,8,2");
  EXPECT_EQ(p.eval("s.viewBox.baseVal.x = 5; s.getAttribute('viewBox')"), "5 0 10 20");
  EXPECT_EQ(p.eval("[u.href.baseVal, r.className.baseVal, r.classList.length].join()"), "#r,a b,2");
  EXPECT_EQ(p.eval("u.href.baseVal = '#t'; u.getAttribute('xlink:href') + u.hasAttribute('href')"), "#tfalse");
}

TEST(svg_lists) {
  Fake p("<svg id=s><text id=t x='1 2 3'></text><polygon id=o points='1,2 3,4'/><g id=g transform='translate(1 2) scale(3)'/></svg>");
  p.eval("for (const e of document.querySelectorAll('[id]')) globalThis[e.id] = e");
  EXPECT_EQ(p.eval("const l = t.x.baseVal; [l.numberOfItems, l.length, l[1].value, l.getItem(2).value, l[3]].join()"), "3,3,2,3,");
  EXPECT_EQ(p.eval("l[0].value = 9; l.removeItem(1); t.getAttribute('x')"), "9 3");
  EXPECT_EQ(p.eval("try { l.getItem(2) } catch (e) { e.name }"), "IndexSizeError");
  // An item that was taken out belongs to nobody.
  EXPECT_EQ(p.eval("const old = l.removeItem(0); old.value = 1; t.getAttribute('x') + old.value"), "31");
  EXPECT_EQ(p.eval("const q = s.createSVGPoint(); q.x = 5; const added = o.points.appendItem(q); added.y = 6; o.getAttribute('points')"), "1 2 3 4 5 6");
  EXPECT_EQ(p.eval("const m = g.transform.baseVal.consolidate().matrix; [m.a, m.e, m.f, g.transform.baseVal.length].join()"), "3,1,2,1");
  EXPECT_EQ(p.eval("g.transform.baseVal[0].setRotate(90, 1, 2); g.getAttribute('transform')"), "rotate(90, 1, 2)");
  EXPECT_EQ(p.eval("g.transform.baseVal.clear(); g.getAttribute('transform') + g.transform.baseVal.length"), "0");
  p.context->vm().heap().collect();
  EXPECT_EQ(p.eval("l[0].value + o.points[2].y"), "9");
}

TEST(svg_links_and_paths) {
  Fake p("<svg><a id=a href='/x?y#z'></a><a id=b xlink:href='http://u:v@h:81/'></a><a id=n></a><path id=d d='M1 2h3v4z'/></svg>");
  p.eval("for (const e of document.querySelectorAll('[id]')) globalThis[e.id] = e");
  EXPECT_EQ(p.eval("[a.host, a.pathname, a.search, a.hash, a.href.baseVal, a.tabIndex, n.tabIndex].join()"), "example.com,/x,?y,#z,/x?y#z,0,-1");
  EXPECT_EQ(p.eval("b.port = 82; b.hash = 'q'; b.getAttribute('xlink:href') + b.hasAttribute('href') + n.protocol"), "http://u:v@h:82/#qfalse:");
  EXPECT_EQ(p.eval("d.getPathData().map((s) => s.type + s.values).join(' ')"), "M1,2 h3 v4 Z");
  EXPECT_EQ(p.eval("d.getPathData({normalize: true}).map((s) => s.type + s.values).join(' ')"), "M1,2 L4,2 L4,6 Z");
  EXPECT_EQ(p.eval("d.setPathData([{type: 'M', values: [0, 1]}, {type: 'L', values: [2, 3]}]); d.getAttribute('d')"), "M 0 1 L 2 3");
}

TEST(custom_elements) {
  Fake p("<x-a id=a k=1></x-a><p is=x-p id=p></p>");
  p.eval("const said = []; const tell = (...a) => said.push(a.join(' ')); const told = () => said.splice(0).join('|');"
         "class A extends HTMLElement {"
         "  static observedAttributes = ['k'];"
         "  constructor() { super(); tell('new', this.id) }"
         "  connectedCallback() { tell('in') } disconnectedCallback() { tell('out') }"
         "  attributeChangedCallback(...a) { tell(a.slice(0, 3)) } }");
  EXPECT_EQ(p.eval("a.constructor.name + a.matches(':defined')"), "HTMLElementfalse");
  EXPECT_EQ(p.eval("customElements.whenDefined('x-a').then((f) => tell(f === A)); customElements.define('x-a', A); told()"), "new a|k,,1|in");
  EXPECT_EQ(p.eval("told() + (a instanceof A) + a.matches(':defined') + customElements.getName(A)"), "truetruetruex-a");
  // They are told before the function that did it returns.
  EXPECT_EQ(p.eval("a.setAttribute('k', 2); tell('after'); a.remove(); tell('gone'); told()"), "k,1,2|after|out|gone");
  EXPECT_EQ(p.eval("const n = new A; n.localName + told() + document.createElement('x-a').isConnected + told()"), "x-anew falsenew ");
  EXPECT_EQ(p.eval("document.body.innerHTML = '<x-a k=3></x-a>'; told()"), "new |k,,3|in");
  for (const char* wrong : {"customElements.define('x', class extends HTMLElement {})", "customElements.define('x-a', class extends HTMLElement {})", "customElements.define('x-b', A)"}) {
    EXPECT(p.eval(std::string("try { ") + wrong + " } catch (e) { e.name }").ends_with("Error"));
  }
  EXPECT_EQ(p.eval("try { new HTMLElement } catch (e) { e.name }"), "TypeError");
  // One that extends another.
  EXPECT_EQ(p.eval("class P extends HTMLParagraphElement {} customElements.define('x-p', P, {extends: 'p'}); const q = document.createElement('p', {is: 'x-p'}); q.className = 'c'; (q instanceof P) + q.outerHTML"),
            "true<p is=\"x-p\" class=\"c\"></p>");
  // What goes wrong in a constructor makes an unknown element.
  EXPECT_EQ(p.eval("customElements.define('x-e', class extends HTMLElement { constructor() { super(); throw 1 } }); document.createElement('x-e').constructor.name").substr(0, 5), "error");
  p.context->vm().heap().collect();
  EXPECT_EQ(p.eval("document.body.firstChild.setAttribute('k', 4); told()"), "k,3,4");
}

TEST(custom_elements_in_parsed_text) {
  const char* const kDefine = "<script>customElements.define('x-a', class extends HTMLElement { constructor() { super(); console.log('new', this.attributes.length) } connectedCallback() { console.log('in', this.id, this.childNodes.length) } })</script>";
  EXPECT_EQ(Fake(std::string(kDefine) + "<x-a id=b>text</x-a>").out, "new 0\nin b 0");
  EXPECT_EQ(Fake("<x-a id=b>text</x-a>" + std::string(kDefine)).out, "new 1\nin b 1");
}

TEST(controls_of_the_page_itself) {
  Fake p("<form id=f><x-c name=n id=x></x-c><fieldset id=s><x-c id=y></x-c></fieldset></form>");
  p.eval("const said = [];"
         "customElements.define('x-c', class extends HTMLElement { static formAssociated = true; constructor() { super(); this.i = this.attachInternals() }"
         "  formAssociatedCallback(f) { said.push(f?.id) } formDisabledCallback(d) { said.push(d) } formResetCallback() { said.push('reset') } })");
  EXPECT_EQ(p.eval("x.i.setFormValue('v'); said.splice(0).join() + [...new FormData(f)].join('|') + (x.i.form === f) + f.elements.length"), "f,fn,vtrue3");
  EXPECT_EQ(p.eval("s.disabled = true; f.reset(); said.splice(0).join()"), "true,reset,reset");
  EXPECT_EQ(p.eval("x.i.setValidity({customError: true}, 'no'); f.checkValidity() + x.i.validationMessage + x.i.validity.customError"), "falsenotrue");
  EXPECT_EQ(p.eval("x.i.states.add('on'); x.matches(':state(on)') + '' + y.matches(':state(on)')"), "truefalse");
  EXPECT_EQ(p.eval("try { x.attachInternals() } catch (e) { e.name }"), "NotSupportedError");
}

TEST(shadow_roots) {
  Fake p("<div id=h><b id=b>1</b><i id=i slot=s>2</i></div>");
  p.eval("const r = h.attachShadow({mode: 'open'}); r.innerHTML = '<p id=p><slot id=one></slot></p><slot id=two name=s>3</slot>'; const $ = (id) => r.getElementById(id)");
  EXPECT_EQ(p.eval("(h.shadowRoot === r) + r.mode + (r.host === h) + h.childNodes.length + (document.getElementById('p') === null) + (b.assignedSlot === $('one'))"), "trueopentrue2truetrue");
  EXPECT_EQ(p.eval("$('two').assignedNodes()[0].id + $('one').assignedElements().length + ($('p').getRootNode() === r) + ($('p').getRootNode({composed: true}) === document)"), "i1truetrue");
  EXPECT_EQ(p.eval("i.slot = ''; $('two').assignedNodes().length + $('two').assignedNodes({flatten: true})[0].data"), "03");
  EXPECT_EQ(p.eval("try { h.attachShadow({mode: 'open'}) } catch (e) { e.name }"), "NotSupportedError");
  EXPECT_EQ(p.eval("const c = document.createElement('div'); c.attachShadow({mode: 'closed'}); c.shadowRoot"), "null");
  EXPECT_EQ(p.eval("let n = 0; $('one').addEventListener('slotchange', () => ++n); b.remove(); i.remove(); Promise.resolve().then(() => console.log(n)); undefined"), "1");
  EXPECT_EQ(p.eval("h.getHTML({shadowRoots: [r]}).startsWith('<template shadowrootmode=\"open\">')"), "true");
}

TEST(events_leave_shadow_trees) {
  Fake p("<div id=h></div>");
  p.eval("const r = h.attachShadow({mode: 'closed'}); r.innerHTML = '<p><b></b></p>'; const b = r.querySelector('b'); const said = [];"
         "for (const [n, t] of [['b', b], ['r', r], ['h', h], ['d', document]]) t.addEventListener('x', (e) => said.push(n + (e.target.id || e.target.localName) + e.composedPath().length + e.eventPhase))");
  // b, p, r, h, body, html, document and the window. From outside a closed one can't be looked into.
  EXPECT_EQ(p.eval("b.dispatchEvent(new Event('x', {bubbles: true, composed: true})); said.splice(0).join()"), "bb82,rb83,hh52,dh53");
  EXPECT_EQ(p.eval("b.dispatchEvent(new Event('x', {bubbles: true})); said.splice(0).join()"), "bb32,rb33");
}

TEST(options_of_a_select) {
  EXPECT_EQ(result("const o = new Option('c'); s[1] = o; s[3] = new Option('d'); s[0].text + s[1].text + s.length + s[3].text + s[4]", "<select id=s><option>a<option>b</select>"), "ac4dundefined");
}

TEST(import_maps) {
  const std::map<std::string, Fake::Answer> files = {{"https://example.com/m/a.js", {"import 'c'; export default 'a'"}},
                                                     {"https://example.com/m/b.js", {"export default 'b'"}}};
  EXPECT_EQ(Fake("<script type=importmap>{\"imports\": {\"a\": \"/m/a.js\", \"c\": \"/no.js\", \"d/\": \"/m/\", \"n\": null}, \"scopes\": {\"/m/\": {\"c\": \"/m/b.js\"}}}</script>"
                 "<script type=module>import x from 'a'; import y from 'd/b.js'; console.log(x, y, import.meta.resolve('d/q'));"
                 "for (const n of ['n', 'other', 'd/../x']) try { import.meta.resolve(n) } catch (e) { console.log(e.message) }</script>", files).out,
            "warn: In an import map, 'n' does not stand for a text.\na b https://example.com/m/q\nthe import map does not allow 'n'\n'other' is no valid name of a module\n'd/../x' leads out of what the import map has for 'd/'");
  // A second one adds to the first.
  EXPECT_EQ(Fake("<script type=importmap>{\"imports\": {\"a\": \"/1\"}}</script><script type=importmap>{\"imports\": {\"a\": \"/2\", \"b\": \"/3\"}}</script>"
                 "<script type=module>console.log(import.meta.resolve('a'), import.meta.resolve('b'))</script>").out,
            "https://example.com/1 https://example.com/3");
  EXPECT(Fake("<script type=importmap>{\"imports\": []}</script>").out.starts_with("error: "));
}

TEST(custom_properties_are_registered) {
  Fake p("");
  const auto error = [&](const std::string& what) { return p.eval("try { CSS.registerProperty(" + what + "); 'fine' } catch (e) { e.name }"); };
  EXPECT_EQ(error("{name: '--a', syntax: '<length>', inherits: true, initialValue: '1px'}"), "fine");
  EXPECT_EQ(error("{name: '--b', inherits: true}"), "fine");
  EXPECT_EQ(error("{name: '--c'}"), "TypeError");
  EXPECT_EQ(error("{inherits: true}"), "TypeError");
  EXPECT_EQ(error("{name: 'a', inherits: true}"), "SyntaxError");
  EXPECT_EQ(error("{name: '--d', syntax: '<length>', inherits: true}"), "SyntaxError");
  EXPECT_EQ(error("{name: '--d', syntax: '<length>', inherits: true, initialValue: 'red'}"), "SyntaxError");
  EXPECT_EQ(error("{name: '--d', syntax: '<nope>', inherits: true, initialValue: 'red'}"), "SyntaxError");
  EXPECT_EQ(error("{name: '--e', syntax: '<image>', inherits: false, initialValue: 'none'}"), "SyntaxError");
  EXPECT_EQ(error("{name: '--e', syntax: '<image>', inherits: false, initialValue: 'url(a.png)'}"), "fine");
  EXPECT_EQ(error("{name: '--f', syntax: '<image>', inherits: false, initialValue: 'light-dark(none, none)'}"), "fine");
}

TEST(message_channels) {
  Fake p("");
  p.eval("const said = [], {port1: a, port2: b} = new MessageChannel(); b.addEventListener('message', (e) => said.push(e.data, e.ports.length));"
         "a.postMessage('one'); a.postMessage({n: [2]})");
  EXPECT_EQ(p.eval("said.length"), "0");  // it has not been started
  p.eval("b.start()");
  EXPECT_EQ(p.eval("JSON.stringify(said.splice(0))"), "[\"one\",0,{\"n\":[2]},0]");
  // A port goes on with what is waiting, wherever it is.
  p.eval("const c = new MessageChannel(); c.port1.postMessage('late'); a.postMessage('take', [c.port2]);"
         "b.addEventListener('message', (e) => { e.ports[0].onmessage = (x) => said.push(x.data) })");
  EXPECT_EQ(p.eval("JSON.stringify(said.splice(0))"), "[\"take\",1,\"late\"]");
  const auto fails = [&](const std::string& code) { return p.eval("try { " + code + "; 'fine' } catch (e) { e.name }"); };
  EXPECT_EQ(fails("a.postMessage(0, [c.port2])"), "DataCloneError");  // it is gone
  EXPECT_EQ(fails("a.postMessage(0, [a])"), "DataCloneError");
  EXPECT_EQ(fails("a.postMessage(b)"), "DataCloneError");
  EXPECT_EQ(fails("a.postMessage(0, {transfer: [{}]})"), "DataCloneError");
  EXPECT_EQ(fails("new MessageEvent('x', {ports: [1]})"), "TypeError");
  // Nobody holds the first port, but it can still hear something.
  p.eval("let far; { const m = new MessageChannel(); m.port1.onmessage = (e) => said.push(e.data); far = m.port2 }");
  p.context->vm().heap().collect();
  p.eval("far.postMessage('heard'); far.close(); far.postMessage('lost')");
  EXPECT_EQ(p.eval("said.join()"), "heard");
}

TEST(copies_that_take_the_original) {
  EXPECT_EQ(result("const b = new ArrayBuffer(4, {maxByteLength: 8}); new Uint8Array(b)[1] = 7; const v = new DataView(b, 1);"
                   "const c = structuredClone({v, t: new Uint8Array(b)}, {transfer: [b]});"
                   "c.v.buffer.resize(6); [b.detached, c.v.getUint8(0), c.v.byteLength, c.t.length, c.t.buffer === c.v.buffer].join()"),
            "true,7,5,6,true");
}

TEST(ranges_follow_the_tree) {
  Fake p("<p id=a>one two</p><p id=b>three<b>four</b></p>");
  p.eval("var a = document.getElementById('a'), b = document.getElementById('b'), r = document.createRange();"
         "var at = (x) => [x.startContainer.nodeName, x.startOffset, x.endContainer.nodeName, x.endOffset].join();");
  EXPECT_EQ(p.eval("at(r)"), "#document,0,#document,0");
  p.eval("r.setStart(a.firstChild, 4); r.setEnd(b.lastChild.firstChild, 2)");
  EXPECT_EQ(p.eval("r.toString()"), "twothreefo");
  EXPECT_EQ(p.eval("r.commonAncestorContainer.nodeName"), "BODY");
  // Text before it moves it, and so does what goes away.
  p.eval("a.firstChild.insertData(0, '\\u{1F600}')");
  EXPECT_EQ(p.eval("at(r)"), "#text,6,#text,2");
  p.eval("a.firstChild.splitText(2)");
  EXPECT_EQ(p.eval("at(r)"), "#text,4,#text,2");
  p.eval("a.normalize()");
  EXPECT_EQ(p.eval("at(r) + a.childNodes.length"), "#text,6,#text,21");
  p.eval("b.lastChild.remove()");
  EXPECT_EQ(p.eval("at(r)"), "#text,6,P,1");
  p.eval("b.prepend('x', 'y')");
  EXPECT_EQ(p.eval("at(r)"), "#text,6,P,3");
  p.eval("a.textContent = 'z'");
  EXPECT_EQ(p.eval("at(r)"), "P,0,P,3");
  EXPECT_EQ(p.eval("try { r.setStart(a, 9) } catch (e) { e.name }"), "IndexSizeError");
  // Into a document of its own, and with nobody else to keep what it is in.
  p.eval("var far = new Range(); { const d = document.implementation.createHTMLDocument(''); d.body.textContent = 'far'; far.selectNodeContents(d.body); }");
  p.context->vm().heap().collect();
  EXPECT_EQ(p.eval("far.toString() + at(far)"), "farBODY,0,BODY,1");
  p.eval("var e = far.startContainer; e.remove(); far.selectNodeContents(e); document.body.append(e)");
  EXPECT_EQ(p.eval("at(far) + (far.startContainer.ownerDocument === document)"), "BODY,0,BODY,1true");
}

TEST(ranges_change_the_tree) {
  Fake p("<div id=d><p>one <b>two</b></p><hr><p>three <i>four</i> five</p></div>");
  p.eval("var d = document.getElementById('d'), r = new Range(), out = document.createElement('div');"
         "var set = () => { d.innerHTML = '<p>one <b>two</b></p><hr><p>three <i>four</i> five</p>';"
         "r.setStart(d.querySelector('b').firstChild, 1); r.setEnd(d.querySelector('i').firstChild, 2) }; set()");
  EXPECT_EQ(p.eval("out.replaceChildren(r.cloneContents()); out.innerHTML"), "<p><b>wo</b></p><hr><p>three <i>fo</i></p>");
  EXPECT_EQ(p.eval("out.replaceChildren(r.extractContents()); out.innerHTML + d.innerHTML"),
            "<p><b>wo</b></p><hr><p>three <i>fo</i></p><p>one <b>t</b></p><p><i>ur</i> five</p>");
  EXPECT_EQ(p.eval("r.startContainer.id + r.startOffset + r.collapsed"), "d1true");
  EXPECT_EQ(p.eval("set(); r.deleteContents(); d.innerHTML"), "<p>one <b>t</b></p><p><i>ur</i> five</p>");
  EXPECT_EQ(p.eval("r.insertNode(document.createElement('br')); d.innerHTML"), "<p>one <b>t</b></p><br><p><i>ur</i> five</p>");
  EXPECT_EQ(p.eval("try { set(); r.surroundContents(out) } catch (e) { e.name }"), "InvalidStateError");
  EXPECT_EQ(p.eval("r.selectNodeContents(d.querySelector('i')); r.surroundContents(document.createElement('u')); d.lastChild.innerHTML"), "three <i><u>four</u></i> five");
  // Scripts from here run, those of innerHTML do not.
  EXPECT_EQ(p.eval("var n = 0; d.append(r.createContextualFragment('<script>++n</script>')); n"), "1");
}

TEST(selections) {
  Fake p("<p id=a>one two</p><p id=b>three</p>");
  p.eval("var a = document.getElementById('a').firstChild, b = document.getElementById('b').firstChild, s = getSelection(), n = 0;"
         "document.onselectionchange = () => ++n");
  EXPECT_EQ(p.eval("[s.type, s.rangeCount, s === document.getSelection(), s.anchorNode].join()"), "None,0,true,");
  p.eval("s.setBaseAndExtent(b, 2, a, 4)");
  EXPECT_EQ(p.eval("[n, s.type, s.direction, s.anchorOffset, s.focusOffset, s.getRangeAt(0).toString()].join()"), "1,Range,backward,2,4,twoth");
  EXPECT_EQ(p.eval("s.getRangeAt(0) === s.getRangeAt(0)"), "true");
  p.eval("a.data = 'x'");
  EXPECT_EQ(p.eval("[n, s.focusOffset].join()"), "2,0");
  p.eval("s.deleteFromDocument()");
  EXPECT_EQ(p.eval("[s.isCollapsed, a.data, b.data].join()"), "true,,ree");
  // Out of the document, it is not selected any more.
  p.eval("s.getRangeAt(0).selectNode(document.createElement('p').appendChild(document.createElement('b')))");
  EXPECT_EQ(p.eval("s.rangeCount"), "0");
  // In a shadow tree, others only see the host.
  p.eval("var host = document.body.appendChild(document.createElement('div')), root = host.attachShadow({mode: 'open'}); root.innerHTML = '<p>secret</p>';"
         "s.setBaseAndExtent(root.firstChild.firstChild, 1, root.firstChild.firstChild, 3)");
  EXPECT_EQ(p.eval("[s.anchorNode.nodeName, s.anchorOffset, s.isCollapsed].join()"), "BODY,2,false");
  EXPECT_EQ(p.eval("var c = s.getComposedRanges({shadowRoots: [root]})[0]; [c.startContainer.nodeName, c.startOffset, c.endOffset].join()"), "#text,1,3");
  EXPECT_EQ(p.eval("c = s.getComposedRanges()[0]; [c.startContainer.nodeName, c.startOffset, c.endOffset].join()"), "BODY,2,3");
}

TEST(commands) {
  Fake p("<div id=a contenteditable>one two</div><p id=b>three</p>");
  p.eval("var a = document.getElementById('a'), s = getSelection(), log = [];"
         "a.addEventListener('input', e => log.push(e.inputType)); a.addEventListener('beforeinput', e => log.push('before'));"
         "s.setBaseAndExtent(a.firstChild, 0, a.firstChild, 3)");
  EXPECT_EQ(p.eval("[a.isContentEditable, document.queryCommandEnabled('bold'), document.queryCommandState('bold')].join()"), "true,true,false");
  EXPECT_EQ(p.eval("document.execCommand('bold') + a.innerHTML + document.queryCommandState('Bold')"), "true<b>one</b> twotrue");
  EXPECT_EQ(p.eval("document.execCommand('undo') + a.innerHTML"), "trueone two");
  EXPECT_EQ(p.eval("document.execCommand('redo') + a.innerHTML"), "true<b>one</b> two");
  EXPECT_EQ(p.eval("log.join()"), "formatBold,historyUndo,historyRedo");
  EXPECT_EQ(p.eval("document.execCommand('insertHTML', false, '<i>x</i><img src=y>') + a.innerHTML"), "true<i>x</i><img src=\"y\">&nbsp;two");
  // What cannot be edited goes as a whole.
  EXPECT_EQ(p.eval("a.innerHTML = 'to <span contenteditable=false>@you</span>!'; s.collapse(a.lastChild, 0); document.execCommand('delete') + a.innerHTML"), "trueto !");
  EXPECT_EQ(p.eval("a.innerHTML = 'to <span contenteditable=false>@you</span>!'; s.collapse(a.firstChild, 3); document.execCommand('forwardDelete') + a.innerHTML"), "trueto !");
  // Not what cannot be edited, nor what nobody knows.
  EXPECT_EQ(p.eval("s.selectAllChildren(document.getElementById('b')); [document.execCommand('delete'), document.execCommand('nothing'),"
                   "document.queryCommandSupported('nothing'), document.queryCommandSupported('delete')].join()"), "false,false,false,true");
  EXPECT_EQ(p.eval("document.execCommand('copy')"), "false");  // the user has not done anything
  EXPECT_EQ(p.eval("document.designMode = 'on'; document.execCommand('delete') + document.getElementById('b').innerHTML"), "true<br>");
}

TEST(data_transfers) {
  Fake p("");
  p.eval("var d = new DataTransfer(); d.setData('Text', 'one'); d.setData('text/html', '<b>'); d.setData('URL', '# no\\r\\nhttp://a/\\r\\nhttp://b/');");
  EXPECT_EQ(p.eval("[d.getData('text/plain'), d.getData('url'), d.types.join('+'), Object.isFrozen(d.types), d.items.length, d.items[1].type, d.items[1].kind].join()"),
            "one,http://a/,text/plain+text/html+text/uri-list,true,3,text/html,string");
  p.eval("d.items.add(new File(['x'], 'name', {type: 'a/b'})); d.clearData('text/html')");
  EXPECT_EQ(p.eval("[d.files.length, d.files[0].name, d.types.join('+'), d.items[2].getAsFile().name, d.items === d.items].join()"),
            "1,name,text/plain+text/uri-list+Files,name,true");
  EXPECT_EQ(p.eval("var e = new ClipboardEvent('copy', {clipboardData: d}); e.clipboardData === d"), "true");
  EXPECT_EQ(p.eval("new InputEvent('input').getTargetRanges().length"), "0");
}

TEST(node_iterators_stay_in_the_tree) {
  Fake p("<div id=d><p>a</p><p>b<b>c</b></p><p>d</p></div>");
  p.eval("var d = document.getElementById('d'), i = document.createNodeIterator(d, 1); i.nextNode(); i.nextNode(); i.nextNode(); i.nextNode()");
  EXPECT_EQ(p.eval("i.referenceNode.nodeName"), "B");
  p.eval("d.children[1].remove()");
  EXPECT_EQ(p.eval("i.referenceNode.nodeValue + i.nextNode().textContent"), "ad");
}

TEST(streams) {
  Fake p("");
  p.eval("const said = [], all = async (s) => { for await (const x of s) said.push(x); said.push('end') };"
         "all(new ReadableStream({start(c) { c.enqueue(1); c.enqueue({n: 2}); c.close() }}))");
  EXPECT_EQ(p.eval("JSON.stringify(said.splice(0))"), "[1,{\"n\":2},\"end\"]");
  // Through a transformation, with one chunk for each pull.
  p.eval("let n = 0; all(new ReadableStream({pull(c) { ++n < 4 ? c.enqueue(n) : c.close() }}).pipeThrough("
         "new TransformStream({transform(x, c) { c.enqueue(x * 2) }, flush(c) { c.enqueue('last') }})))");
  EXPECT_EQ(p.eval("JSON.stringify(said.splice(0))"), "[2,4,6,\"last\",\"end\"]");
  // Into a buffer of the reader.
  p.eval("new ReadableStream({type: 'bytes', pull(c) { c.byobRequest.view[0] = 7; c.byobRequest.respond(1) }})"
         ".getReader({mode: 'byob'}).read(new Uint8Array(4)).then((r) => said.push(r.value.length, r.value[0]))");
  EXPECT_EQ(p.eval("JSON.stringify(said.splice(0))"), "[1,7]");
  // Both copies get everything, and the body of a response is a stream too.
  p.eval("const r = new Response(new Blob(['h\\u00e9']).stream()), copy = r.clone(); r.text().then((t) => said.push(t));"
         "all(copy.body.pipeThrough(new TextDecoderStream()))");
  EXPECT_EQ(p.eval("said.sort().join()"), "end,h\u00e9,h\u00e9");
  p.eval("said.length = 0; const zip = new Response('text '.repeat(999)).body.pipeThrough(new CompressionStream('gzip'));"
         "new Response(zip.pipeThrough(new DecompressionStream('gzip'))).text().then((t) => said.push(t.length))");
  EXPECT_EQ(p.eval("said.join()"), "4995");
  const auto fails = [&](const std::string& code) { return p.eval("try { " + code + "; 'fine' } catch (e) { e.name }"); };
  EXPECT_EQ(fails("new ReadableStream({type: 'other'})"), "TypeError");
  EXPECT_EQ(fails("new ReadableStream({}, {highWaterMark: -1})"), "RangeError");
  EXPECT_EQ(fails("const s = new ReadableStream(); s.getReader(); s.getReader()"), "TypeError");
  // A reader is what it is, whatever its prototype says.
  EXPECT_EQ(fails("const i = new ReadableStream().values(); Object.setPrototypeOf(document, Object.getPrototypeOf(i)); document.next().catch(() => 0)"), "fine");
}

TEST(streams_that_are_handed_over) {
  Fake p("");
  p.eval("const said = [], s = new ReadableStream({start(c) { c.enqueue('a'); c.enqueue('b'); c.close() }}), t = structuredClone(s, {transfer: [s]}), wasLocked = s.locked;"
         "(async () => { for await (const x of t) said.push(x) })()");
  EXPECT_EQ(p.eval("wasLocked + ' ' + said.join()"), "true a,b");
  EXPECT_EQ(p.eval("s.getReader(); try { structuredClone(s, {transfer: [s]}) } catch (e) { e.name }"), "DataCloneError");
}

TEST(broadcast_channels) {
  Fake p("");
  p.eval("const said = [], make = (n) => { const c = new BroadcastChannel(n); c.onmessage = (e) => said.push(e.data + e.origin); return c };"
         "const a = make('x'), b = make('x'); make('y'); a.postMessage('hi'); const late = make('x')");
  EXPECT_EQ(p.broadcasts.size(), size_t{1});
  EXPECT_EQ(p.eval("said.splice(0).join()"), "hihttps://example.com");
  // From another tab.
  p.context->world().broadcast("x", p.broadcasts[0].second, "https://example.com");
  p.eval("b.close()");
  EXPECT_EQ(p.eval("said.length"), "2");
  EXPECT_EQ(p.eval("try { b.postMessage(1) } catch (e) { e.name }"), "InvalidStateError");
}

TEST(files_are_read) {
  Fake p("");
  p.eval("const said = [], r = new FileReader(); for (const t of ['loadstart', 'load', 'loadend', 'abort']) r['on' + t] = () => said.push(t + r.readyState);"
         "r.readAsDataURL(new Blob(['abc'], {type: 'text/x'}))");
  EXPECT_EQ(p.eval("said.splice(0).join() + r.result"), "loadstart1,load2,loadend2data:text/x;base64,YWJj");
  p.eval("r.readAsText(new Blob([new Uint8Array([0xe9])]), 'latin1'); try { r.readAsText(new Blob) } catch (e) { said.push(e.name) }");
  EXPECT_EQ(p.eval("said.splice(0)[0] + r.result"), "InvalidStateError\u00e9");
  p.eval("r.readAsArrayBuffer(new Blob(['x'])); r.abort()");
  EXPECT_EQ(p.eval("said.join() + r.result"), "abort2,loadend2null");
}

TEST(promises_are_kept_between_listeners) {
  Fake p("");
  p.eval("const said = [], x = new XMLHttpRequest(); for (const n of [1, 2]) x.addEventListener('load', () => { said.push(n); Promise.resolve().then(() => said.push('p' + n)) });"
         "x.open('GET', '/none'); x.send()");
  EXPECT_EQ(p.eval("said.splice(0).join()"), "1,p1,2,p2");
  p.eval("for (const n of [1, 2]) addEventListener('y', () => { said.push(n); Promise.resolve().then(() => said.push('p' + n)) }); dispatchEvent(new Event('y'))");
  EXPECT_EQ(p.eval("said.join()"), "1,2,p1,p2");
}

TEST(web_sockets) {
  Fake p("");
  p.eval("var log = [], w = new WebSocket('https://a.example/x', ['b', 'c']); w.binaryType = 'arraybuffer'; w.binaryType = 'bogus';"
         "for (const t of ['open', 'message', 'error', 'close']) w.addEventListener(t, e => log.push(t + (e.data?.byteLength ?? e.data ?? e.code ?? '') + (e.reason ?? '')))");
  EXPECT_EQ(p.socket.url, "wss://a.example/x");
  EXPECT_EQ(p.socket.protocols.size(), 2u);
  EXPECT_EQ(p.eval("try { w.send('x') } catch (e) { e.name + w.readyState }"), "InvalidStateError0");
  p.sockets.onOpen("c");
  EXPECT_EQ(p.eval("w.send('h\\u00e9'); w.send(new Uint8Array(3).subarray(1)); w.send(null); [w.protocol, w.readyState, w.bufferedAmount].join()"), "c,1,9");
  EXPECT_EQ(p.toSocket, std::string("texth\xC3\xA9|bytes\0\0|textnull|", 25));
  p.sockets.onSent(5);
  const auto say = [&](bool isText, bool isLast, std::string_view s) { p.sockets.onMessage(isText, isLast, {reinterpret_cast<const uint8_t*>(s.data()), s.size()}); };
  say(true, false, "o");
  say(true, true, "ne");
  say(false, true, "four");
  EXPECT_EQ(p.eval("w.bufferedAmount + log.join()"), "4open,messageone,message4");
  EXPECT_EQ(p.eval("[1, 2999, 5000, 1001].map(c => { try { w.close(c) } catch (e) { return e.name } }).join() + w.readyState"),
            "InvalidAccessError,InvalidAccessError,InvalidAccessError,InvalidAccessError1");
  EXPECT_EQ(p.eval("w.close(3000, 'bye'); w.close(); w.send('lost'); w.readyState + ' ' + w.bufferedAmount"), "2 8");
  EXPECT_EQ(p.toSocket.substr(25), "close3000bye|");
  say(true, true, "too late");
  p.sockets.onClosed(3000, "bye", true);
  EXPECT_EQ(p.eval("log.slice(3).join() + w.readyState"), "close3000bye3");
  EXPECT_EQ(p.eval("['ftp://a', 'ws://a#b', 'ws://['].map(u => { try { new WebSocket(u) } catch (e) { return e.name } }).join()"), "SyntaxError,SyntaxError,SyntaxError");
  EXPECT_EQ(p.eval("[['a', 'A'], 'a b', ''].map(q => { try { new WebSocket('ws://a', q) } catch (e) { return e.name } }).join()"), "SyntaxError,SyntaxError,SyntaxError");
}

TEST(shared_worker_connects_its_port_to_the_page_process) {
  Fake p("");
  p.eval("const w = new SharedWorker('https://example.com/w.js', { name: 'n', type: 'module', credentials: 'include' });"
         "w.port.postMessage('ping')");
  EXPECT_EQ(p.shared.size(), size_t{1});
  if (p.shared.size() != 1) return;
  EXPECT_EQ(p.shared[0].first.url, "https://example.com/w.js");
  EXPECT_EQ(p.shared[0].first.name, "n");
  EXPECT(p.shared[0].first.isModule);
  EXPECT(p.shared[0].first.credentials == FetchRequest::Credentials::Include);
  // What the page's port sends goes to the end that the other process has.
  EXPECT_EQ(p.shared[0].second->waiting.size(), size_t{1});
  EXPECT_EQ(p.eval("w.port instanceof MessagePort"), "true");
  EXPECT_EQ(p.eval("typeof SharedWorker"), "function");
}

TEST(shared_worker_name_alone_and_no_options) {
  Fake p("");
  p.eval("new SharedWorker('https://example.com/a.js', 'only-name'); new SharedWorker('https://example.com/b.js')");
  EXPECT_EQ(p.shared.size(), size_t{2});
  if (p.shared.size() != 2) return;
  EXPECT_EQ(p.shared[0].first.name, "only-name");
  EXPECT_EQ(p.shared[1].first.name, "");
  EXPECT(!p.shared[1].first.isModule);
}

TEST(shared_worker_of_another_origin_fires_an_error) {
  Fake p("");
  p.eval("globalThis.errors = 0; globalThis.w = new SharedWorker('https://other.example.org/w.js'); w.onerror = () => errors++");
  p.run();
  EXPECT_EQ(p.eval("errors"), "1");
  EXPECT_EQ(p.shared.size(), size_t{0});
}

TEST(shared_worker_from_data_connects_and_its_host_decodes_it) {
  Fake p("");
  p.eval("globalThis.w = new SharedWorker('data:text/javascript,1')");
  EXPECT_EQ(p.shared.size(), size_t{1});
  if (p.shared.size() != 1) return;
  EXPECT_EQ(p.shared[0].first.url, "data:text/javascript,1");
  // The address holds the script, so nothing else comes along.
  EXPECT(!p.shared[0].first.source.has_value());
}

TEST(shared_worker_from_blob_takes_its_bytes_when_it_is_made) {
  Fake p("");
  p.eval("globalThis.u = URL.createObjectURL(new Blob(['onconnect = 1'], {type: 'text/javascript'})); globalThis.w = new SharedWorker(u)");
  EXPECT_EQ(p.shared.size(), size_t{1});
  if (p.shared.size() != 1) return;
  EXPECT(p.shared[0].first.source.value_or("") == "onconnect = 1");
  EXPECT_EQ(p.shared[0].first.mimeType, "text/javascript");
}

TEST(shared_worker_from_blob_starts_with_the_referrer_policy_it_was_given) {
  Fake p("");
  SharedRequest request{.url = "blob:https://example.com/id",
                        .source = std::string("onconnect = () => {}"),
                        .mimeType = "text/javascript",
                        .referrerPolicy = url::ReferrerPolicy::NoReferrer};
  startSharedWorker(*p.context, request, WorkerHandler{.onFailed = [] {}, .onError = [](const ScriptError&) {}, .onEnd = [] {}}, [](uint32_t) {});
  EXPECT_EQ(p.started.size(), size_t{1});
  if (p.started.size() != 1) return;
  EXPECT(p.started[0].policies.referrerPolicy == url::ReferrerPolicy::NoReferrer);
}

TEST(shared_worker_from_a_revoked_blob_connects_without_a_source) {
  Fake p("");
  p.eval("globalThis.u = URL.createObjectURL(new Blob(['x'])); URL.revokeObjectURL(u); globalThis.w = new SharedWorker(u)");
  EXPECT_EQ(p.shared.size(), size_t{1});
  if (p.shared.size() != 1) return;
  EXPECT(!p.shared[0].first.source.has_value());
}

TEST(shared_worker_failure_fires_error_at_it) {
  Fake p("");
  p.eval("globalThis.errors = 0; globalThis.w = new SharedWorker('https://example.com/w.js'); w.onerror = () => errors++");
  EXPECT_EQ(p.failures.size(), size_t{1});
  if (p.failures.size() != 1) return;
  p.failures[0]();
  p.run();
  EXPECT_EQ(p.eval("errors"), "1");
}

TEST(shared_worker_failure_after_the_page_is_gone_does_nothing) {
  // What the other process keeps: it may call back after the page has been removed.
  std::function<void()> late;
  {
    Fake p("");
    p.eval("globalThis.w = new SharedWorker('https://example.com/w.js')");
    EXPECT_EQ(p.failures.size(), size_t{1});
    if (p.failures.size() != 1) return;
    late = std::move(p.failures[0]);
  }
  late();  // must not touch the freed page or its heap
  EXPECT(true);
}

TEST(shared_worker_global_scope_gets_connections) {
  Context::Settings settings;
  settings.isWorker = true;
  settings.isShared = true;
  Fake p("", {}, std::move(settings));
  EXPECT_EQ(p.eval("typeof SharedWorkerGlobalScope + ' ' + (self.name === '') + ' ' + typeof self.close"), "function true function");
  p.eval("globalThis.got = []; self.onconnect = (e) => got.push(e.data + ':' + e.ports.length + ':' + (e.source instanceof MessagePort))");
  // Before the script has run, the connection waits.
  auto [mine, theirs] = makeChannel();
  acceptConnection(*p.context, mine);
  EXPECT_EQ(p.context->worker.connections.size(), size_t{1});
  EXPECT_EQ(p.eval("got.length"), "0");
  p.context->worker.isRunning = true;
  p.context->worker.connections.clear();
  acceptConnection(*p.context, theirs);
  EXPECT_EQ(p.eval("got.join()"), ":1:true");
}


namespace {

ipc::Bytes encodedBytes(const auto& value) {
  const auto encoded = ipc::encode(value);
  return ipc::Bytes::of(std::string(encoded.begin(), encoded.end()));
}

ipc::ServiceWorkerInfo versionOf(ipc::ServiceWorkerId id, ipc::RegistrationId registration, ipc::ServiceWorkerStage stage) {
  return {.id = id, .registration = registration, .stage = stage, .url = "https://example.com/app/sw.js"};
}

}  // namespace

TEST(service_workers_are_missing_where_the_page_may_not_have_them) {
  Fake page("<!DOCTYPE html><body>", {}, {}, "https://example.com/", true);
  EXPECT_EQ(page.eval("[typeof navigator.serviceWorker, 'serviceWorker' in navigator, typeof ServiceWorkerContainer].join()"), "object,true,function");
  Fake plain("<!DOCTYPE html><body>");
  EXPECT_EQ(plain.eval("[typeof navigator.serviceWorker, 'serviceWorker' in navigator, typeof ServiceWorkerContainer].join()"), "undefined,false,undefined");
  // Only where the address is secure: here the browser would have them, but the page is not secure.
  Fake insecure("<!DOCTYPE html><body>", {}, {}, "http://example.com/", true);
  EXPECT_EQ(insecure.eval("'serviceWorker' in navigator"), "false");
}

TEST(service_worker_register_asks_the_browser) {
  Fake page("<!DOCTYPE html><body>", {}, {}, "https://example.com/app/page", true);
  page.eval("void navigator.serviceWorker.register('sw.js', {scope: './', type: 'module', updateViaCache: 'none'})");
  EXPECT_EQ(page.browser.sent.size(), size_t{1});
  const auto* m = std::get_if<ipc::RegisterServiceWorker>(&page.browser.sent[0]);
  EXPECT(m != nullptr);
  if (!m) return;
  EXPECT_EQ(m->document, uint32_t{7});
  EXPECT_EQ(m->url, std::string("https://example.com/app/sw.js"));
  EXPECT_EQ(m->scope.size(), size_t{1});
  EXPECT_EQ(m->scope.empty() ? std::string() : m->scope[0], std::string("https://example.com/app/"));
  EXPECT(m->isModule);
  EXPECT(m->updateViaCache == ipc::ServiceWorkerCache::None);
  // Options that WebIDL does not allow are a TypeError, and nothing is sent.
  EXPECT_EQ(page.eval("void navigator.serviceWorker.register('sw.js', {type: 'worker'}).catch(e => console.log(e.name))"), "TypeError");
  EXPECT_EQ(page.eval("void navigator.serviceWorker.register('sw.js', {updateViaCache: 'maybe'}).catch(e => console.log(e.name))"), "TypeError");
  EXPECT_EQ(page.browser.sent.size(), size_t{1});
  // An address of more than 16 KiB is refused before anything is sent.
  EXPECT_EQ(page.eval("void navigator.serviceWorker.register('/' + 'a'.repeat(17000)).catch(e => console.log(e.name))"), "TypeError");
  EXPECT_EQ(page.browser.sent.size(), size_t{1});
}

TEST(service_worker_registration_changes_and_events) {
  Fake page("<!DOCTYPE html><body>", {}, {}, "https://example.com/app/page", true);
  page.eval("navigator.serviceWorker.getRegistration().then(r => { globalThis.reg = r; })");
  const auto* ask = std::get_if<ipc::GetRegistrations>(&page.browser.sent.back());
  EXPECT(ask != nullptr);
  if (!ask) return;
  const ipc::RegistrationInfo first{.id = 1, .scope = "https://example.com/app/", .installing = {versionOf(10, 1, ipc::ServiceWorkerStage::Installing)}};
  page.context->serviceWorkers().registrationChanged({.registration = 1, .info = encodedBytes(first)});
  page.context->serviceWorkers().answered({.request = ask->request, .registrations = encodedBytes(std::vector{first})});
  page.run();
  EXPECT_EQ(page.eval("[reg.scope, reg.installing.state, reg.active, reg.updateViaCache].join('|')"), "https://example.com/app/|installing||imports");
  EXPECT_EQ(page.eval("globalThis.log = []; globalThis.first = reg.installing; reg.onupdatefound = () => log.push('updatefound');"
                      "reg.installing.onstatechange = function () { log.push('statechange ' + this.state) }; 'ok'"),
            "ok");
  // The first version is installed, and a new one comes after it.
  const ipc::RegistrationInfo installed{.id = 1, .scope = "https://example.com/app/", .installing = {versionOf(10, 1, ipc::ServiceWorkerStage::Installed)}};
  page.context->serviceWorkers().registrationChanged({.registration = 1, .info = encodedBytes(installed)});
  page.run();
  const ipc::RegistrationInfo updated{.id = 1, .scope = "https://example.com/app/", .installing = {versionOf(11, 1, ipc::ServiceWorkerStage::Installing)},
                                      .waiting = {versionOf(10, 1, ipc::ServiceWorkerStage::Installed)}};
  page.context->serviceWorkers().registrationChanged({.registration = 1, .info = encodedBytes(updated)});
  page.run();
  EXPECT_EQ(page.eval("[log.join('|'), reg.waiting === first, reg.installing.state, reg.waiting.state].join(' ')"),
            "statechange installed|updatefound true installing installed");
  // The waiting one becomes active, and then the old one is redundant. Objects with listeners see that.
  const ipc::RegistrationInfo activated{.id = 1, .scope = "https://example.com/app/", .installing = {versionOf(11, 1, ipc::ServiceWorkerStage::Installed)},
                                        .active = {versionOf(10, 1, ipc::ServiceWorkerStage::Activated)}};
  page.context->serviceWorkers().registrationChanged({.registration = 1, .info = encodedBytes(activated)});
  page.run();
  const ipc::RegistrationInfo replaced{.id = 1, .scope = "https://example.com/app/", .active = {versionOf(11, 1, ipc::ServiceWorkerStage::Activating)}};
  page.context->serviceWorkers().registrationChanged({.registration = 1, .info = encodedBytes(replaced)});
  page.run();
  EXPECT_EQ(page.eval("[log.join('|'), first.state, reg.active.state, reg.active === reg.active].join(' ')"),
            "statechange installed|updatefound|statechange activated|statechange redundant redundant activating true");
  // Unregistered: the registration keeps what it had, and it has no worker any more.
  page.context->serviceWorkers().registrationChanged({.registration = 1, .info = {}});
  page.run();
  EXPECT_EQ(page.eval("[reg.active, reg.scope].join('|')"), "|https://example.com/app/");
}

TEST(service_worker_same_id_gives_same_object) {
  Fake page("<!DOCTYPE html><body>", {}, {}, "https://example.com/app/page", true);
  const ipc::RegistrationInfo info{.id = 3, .scope = "https://example.com/app/", .active = {versionOf(30, 3, ipc::ServiceWorkerStage::Activated)}};
  page.context->serviceWorkers().registrationChanged({.registration = 3, .info = encodedBytes(info)});
  page.context->serviceWorkers().answered({.request = 0, .registrations = {}});  // an unknown answer is ignored
  page.eval("navigator.serviceWorker.getRegistrations().then(list => { globalThis.list = list; })");
  page.context->serviceWorkers().answered({.request = page.browser.sent.size() ? std::get<ipc::GetRegistrations>(page.browser.sent.back()).request : 0,
                                           .registrations = encodedBytes(std::vector{info})});
  page.run();
  EXPECT_EQ(page.eval("[list.length, list[0] === list[0], list[0].active === list[0].active, list[0].active.scriptURL].join()"),
            "1,true,true,https://example.com/app/sw.js");
}

TEST(service_worker_answers_settle_promises) {
  Fake page("<!DOCTYPE html><body>", {}, {}, "https://example.com/app/page", true);
  page.eval("navigator.serviceWorker.register('sw.js').catch(e => console.log('refused', e.name))");
  const uint32_t request = std::get<ipc::RegisterServiceWorker>(page.browser.sent.back()).request;
  page.context->serviceWorkers().answered({.request = request, .error = ipc::ServiceWorkerError::Security, .message = "no"});
  EXPECT_EQ(page.eval("void 0"), "refused SecurityError");
  page.eval("navigator.serviceWorker.getRegistration('/nothing').then(r => console.log('found', r))");
  const uint32_t later = std::get<ipc::GetRegistrations>(page.browser.sent.back()).request;
  page.context->serviceWorkers().answered({.request = later, .registrations = {}});
  EXPECT_EQ(page.eval("void 0"), "found undefined");
  page.eval("navigator.serviceWorker.ready.then(r => console.log('ready', r.scope))");
  const ipc::RegistrationInfo info{.id = 4, .scope = "https://example.com/app/"};
  page.context->serviceWorkers().registrationChanged({.registration = 4, .info = encodedBytes(info)});
  page.context->serviceWorkers().answered({.request = std::get<ipc::WaitForReady>(page.browser.sent.back()).request,
                                           .registrations = encodedBytes(std::vector{info})});
  EXPECT_EQ(page.eval("void 0"), "ready https://example.com/app/");
}

TEST(service_worker_controller_and_change_events) {
  Fake page("<!DOCTYPE html><body>", {}, {}, "https://example.com/app/page", true);
  page.eval("globalThis.log = []; navigator.serviceWorker.oncontrollerchange = () => log.push('controllerchange ' + String(navigator.serviceWorker.controller));");
  EXPECT_EQ(page.eval("String(navigator.serviceWorker.controller)"), "null");
  const auto active = versionOf(50, 5, ipc::ServiceWorkerStage::Activating);
  page.context->serviceWorkers().clientAdded({.document = 7, .id = "client-1", .controller = {active}});
  page.run();
  EXPECT_EQ(page.eval("navigator.serviceWorker.controller.state"), "activating");
  page.context->serviceWorkers().controllerChanged({.document = 7, .controller = {}});
  page.run();
  EXPECT_EQ(page.eval("[log.join(), String(navigator.serviceWorker.controller)].join(' ')"), "controllerchange null null");
}

TEST(service_worker_messages_wait_until_started) {
  Fake page("<!DOCTYPE html><body>", {}, {}, "https://example.com/app/page", true);
  page.eval("globalThis.got = []; navigator.serviceWorker.onmessage = e => got.push(e.data)");
  Message m;
  {
    const Context::Entry entry(*page.context);
    js::ValueList transfer(page.context->vm());
    pack(*page.context, page.context->vm().string(std::string("hello")), transfer, m, true);
  }
  const auto version = versionOf(60, 6, ipc::ServiceWorkerStage::Activated);
  ipc::MessageFromServiceWorker from{.document = 7, .source = {version}, .message = ipc::Bytes::of(std::string(m.bytes))};
  page.context->serviceWorkers().messageFrom(std::move(from));
  page.run();
  EXPECT_EQ(page.eval("got.join()"), "hello");
}

TEST(service_worker_postmessage_and_redundant) {
  Fake page("<!DOCTYPE html><body>", {}, {}, "https://example.com/app/page", true);
  const ipc::RegistrationInfo info{.id = 8, .scope = "https://example.com/app/", .active = {versionOf(80, 8, ipc::ServiceWorkerStage::Activated)}};
  page.context->serviceWorkers().registrationChanged({.registration = 8, .info = encodedBytes(info)});
  page.eval("globalThis.worker = null; navigator.serviceWorker.getRegistrations().then(l => { worker = l[0].active; });");
  page.context->serviceWorkers().answered({.request = std::get<ipc::GetRegistrations>(page.browser.sent.back()).request,
                                           .registrations = encodedBytes(std::vector{info})});
  page.run();
  EXPECT_EQ(page.eval("worker.postMessage({a: 1}); 'sent'"), "sent");
  const auto* post = std::get_if<ipc::PostToServiceWorker>(&page.browser.sent.back());
  EXPECT(post != nullptr);
  if (post) {
    EXPECT_EQ(post->worker, ipc::ServiceWorkerId{80});
    EXPECT_EQ(post->document, uint32_t{7});
  }
  // A worker that is gone is redundant, and its messages are refused.
  page.context->serviceWorkers().registrationChanged({.registration = 8, .info = {}});
  page.run();
  EXPECT_EQ(page.eval("try { worker.postMessage(1); 'no' } catch (e) { e.name }"), "InvalidStateError");
  EXPECT_EQ(page.eval("worker.state"), "redundant");
}

namespace {

// A service worker page; what it sends goes to the fake browser.
std::unique_ptr<Fake> serviceWorkerPage() {
  Context::Settings settings;
  settings.isWorker = true;
  settings.isServiceWorker = true;
  return std::make_unique<Fake>("", std::map<std::string, Fake::Answer>{}, std::move(settings), "https://example.com/app/sw.js", true);
}

// The last request sent, which has to be of this kind.
template <typename T>
const T* lastSent(const Fake& p) {
  return p.browser.sent.empty() ? nullptr : std::get_if<T>(&p.browser.sent.back());
}

std::vector<ipc::ClientInfo> sampleClients() {
  return {
      {.id = "a", .url = "https://example.com/app/", .kind = ipc::ClientKind::Window, .isNested = false, .isVisible = true, .isFocused = true},
      {.id = "b", .url = "https://example.com/app/frame", .kind = ipc::ClientKind::Window, .isNested = true},
      {.id = "w", .url = "https://example.com/app/w.js", .kind = ipc::ClientKind::SharedWorker},
  };
}

}  // namespace

// A service worker has none of what only dedicated workers and windows have.
TEST(service_worker_scope_has_no_worker_xhr_or_local_storage) {
  auto p = serviceWorkerPage();
  EXPECT_EQ(p->eval("[typeof Worker, typeof XMLHttpRequest, typeof XMLHttpRequestUpload, typeof localStorage].join()"), "undefined,undefined,undefined,undefined");
  EXPECT_EQ(p->eval("['Worker' in self, 'XMLHttpRequest' in self, 'localStorage' in self].join()"), "false,false,false");
}

// Where they are meant to be, Worker and XMLHttpRequest are still there.
TEST(worker_and_xhr_are_in_dedicated_workers_and_windows) {
  Context::Settings settings;
  settings.isWorker = true;
  Fake dedicated("", {}, std::move(settings));
  EXPECT_EQ(dedicated.eval("[typeof Worker, typeof XMLHttpRequest, typeof XMLHttpRequestUpload].join()"), "function,function,function");
  Fake window("<!DOCTYPE html><body>");
  EXPECT_EQ(window.eval("[typeof Worker, typeof XMLHttpRequest, typeof localStorage].join()"), "function,function,object");
}

// import() in a service worker always rejects with a TypeError, even where the module is there.
TEST(import_in_a_service_worker_rejects_with_a_type_error) {
  const std::map<std::string, Fake::Answer> files = {{"https://example.com/app/x.js", {"export default 1"}}};
  Context::Settings settings;
  settings.isWorker = true;
  settings.isServiceWorker = true;
  Fake p("", files, std::move(settings), "https://example.com/app/sw.js", true);
  p.eval("globalThis.report = 'none'; globalThis.pending = import('x.js'); pending.catch(e => { globalThis.report = e.name + ' ' + (e instanceof TypeError) })");
  p.run();
  EXPECT_EQ(p.eval("report"), "TypeError true");
}

// The same import in a dedicated worker still loads the module.
TEST(import_in_a_dedicated_worker_still_loads) {
  const std::map<std::string, Fake::Answer> files = {{"https://example.com/dir/x.js", {"export default 1"}}};
  Context::Settings settings;
  settings.isWorker = true;
  Fake p("", files, std::move(settings));
  p.eval("globalThis.report = 'none'; globalThis.pending = import('https://example.com/dir/x.js'); pending.then(m => { globalThis.report = 'loaded ' + m.default }, e => { globalThis.report = 'failed ' + e.name })");
  p.run();
  EXPECT_EQ(p.eval("report"), "loaded 1");
}

// A service worker whose script throws at its top level, or does not parse, does not start.
TEST(service_worker_script_that_throws_does_not_start) {
  auto p = serviceWorkerPage();
  bool called = false, started = true;
  p->context->scripts().runWorker("throw new Error('boom')", "https://example.com/app/sw.js", false, FetchRequest::Credentials::SameOrigin,
                                  [&](bool ok) { called = true; started = ok; });
  p->run();
  EXPECT_EQ(called, true);
  EXPECT_EQ(started, false);
}

TEST(service_worker_script_that_does_not_parse_does_not_start) {
  auto p = serviceWorkerPage();
  bool called = false, started = true;
  p->context->scripts().runWorker("var = ;", "https://example.com/app/sw.js", false, FetchRequest::Credentials::SameOrigin,
                                  [&](bool ok) { called = true; started = ok; });
  p->run();
  EXPECT_EQ(called, true);
  EXPECT_EQ(started, false);
}

TEST(service_worker_module_that_throws_does_not_start) {
  auto p = serviceWorkerPage();
  bool called = false, started = true;
  p->context->scripts().runWorker("export default 1; throw new Error('boom')", "https://example.com/app/sw.js", true, FetchRequest::Credentials::SameOrigin,
                                  [&](bool ok) { called = true; started = ok; });
  p->run();
  EXPECT_EQ(called, true);
  EXPECT_EQ(started, false);
}

// A dedicated worker whose script throws still starts: the error is only reported.
TEST(dedicated_worker_script_that_throws_still_starts) {
  Context::Settings settings;
  settings.isWorker = true;
  Fake p("", {}, std::move(settings));
  bool called = false, started = false;
  p.context->scripts().runWorker("throw new Error('boom')", "https://example.com/dir/w.js", false, FetchRequest::Credentials::SameOrigin,
                                 [&](bool ok) { called = true; started = ok; });
  p.run();
  EXPECT_EQ(called, true);
  EXPECT_EQ(started, true);
}

// A service worker module with top-level await does not start: the spec forbids it, and it would wait for ever.
TEST(service_worker_module_with_top_level_await_does_not_start) {
  auto p = serviceWorkerPage();
  bool called = false, started = true;
  p->context->scripts().runWorker("await 1;", "https://example.com/app/sw.js", true, FetchRequest::Credentials::SameOrigin,
                                  [&](bool ok) { called = true; started = ok; });
  p->run();
  EXPECT_EQ(called, true);
  EXPECT_EQ(started, false);
}

// A dedicated worker module with top-level await still starts.
TEST(dedicated_worker_module_with_top_level_await_still_starts) {
  Context::Settings settings;
  settings.isWorker = true;
  Fake p("", {}, std::move(settings));
  bool called = false, started = false;
  p.context->scripts().runWorker("await 1;", "https://example.com/dir/w.js", true, FetchRequest::Credentials::SameOrigin,
                                 [&](bool ok) { called = true; started = ok; });
  p.run();
  EXPECT_EQ(called, true);
  EXPECT_EQ(started, true);
}

// The install event of a service worker is an InstallEvent, which is an ExtendableEvent.
TEST(install_event_is_an_extendable_event) {
  auto p = serviceWorkerPage();
  EXPECT_EQ(p->eval("var e = new InstallEvent('install'); [e instanceof InstallEvent, e instanceof ExtendableEvent, e.type].join()"), "true,true,install");
}

// A thrown value that is no Error has the line where it was thrown, in the error event of a page and of a worker.
TEST(thrown_string_has_its_line_in_the_error_event) {
  Fake p("");
  p.eval("globalThis.line = -1; addEventListener('error', e => { globalThis.line = e.lineno; });");
  p.eval("var x = 1;\n\n  throw 'testError';");
  EXPECT_EQ(p.eval("line"), "3");
}

TEST(thrown_string_in_a_worker_has_its_line_in_the_error_event) {
  Context::Settings settings;
  settings.isWorker = true;
  Fake p("", {}, std::move(settings));
  p.eval("globalThis.line = -1; addEventListener('error', e => { globalThis.line = e.lineno; });");
  p.eval("var x = 1;\n\n  throw 'testError';");
  EXPECT_EQ(p.eval("line"), "3");
}

// A value that was caught earlier does not give its line to the next one that is not caught.
TEST(caught_thrown_string_leaves_no_line_behind) {
  Fake p("");
  p.eval("globalThis.line = -1; addEventListener('error', e => { globalThis.line = e.lineno; });");
  p.eval("try { throw 'caught'; } catch (e) {}\n\n\nthrow 'later';");
  EXPECT_EQ(p.eval("line"), "4");
}

TEST(service_worker_clients_are_there) {
  auto p = serviceWorkerPage();
  EXPECT_EQ(p->eval("[typeof self.clients.get, typeof self.clients.matchAll, typeof self.clients.claim, typeof self.clients.openWindow,"
                    " self.clients === self.clients].join()"),
            "function,function,function,function,true");
}

TEST(service_worker_match_all_asks_the_browser_and_filters_by_type) {
  auto p = serviceWorkerPage();
  p->eval("globalThis.got = ''; self.clients.matchAll({includeUncontrolled: true, type: 'all'})"
          ".then(l => { globalThis.got = l.map(c => c.id + ':' + c.type + ':' + c.frameType).join(); })");
  const auto* ask = lastSent<ipc::FindClients>(*p);
  EXPECT(ask != nullptr);
  if (!ask) return;
  EXPECT(ask->id.empty());
  EXPECT(ask->withUncontrolled);
  p->context->serviceWorkerGlobal().clientsFound({.request = ask->request, .clients = encodedBytes(sampleClients())});
  p->run();
  EXPECT_EQ(p->eval("got"), "a:window:top-level,b:window:nested,w:sharedworker:none");

  // The default is windows, and without includeUncontrolled the browser is told so.
  p->eval("globalThis.got = ''; self.clients.matchAll().then(l => { globalThis.got = l.length; })");
  const auto* windows = lastSent<ipc::FindClients>(*p);
  EXPECT(windows != nullptr);
  if (!windows) return;
  EXPECT(!windows->withUncontrolled);
  p->context->serviceWorkerGlobal().clientsFound({.request = windows->request, .clients = encodedBytes(sampleClients())});
  p->run();
  EXPECT_EQ(p->eval("got"), "2");

  // The type filter works for worker clients on their own, and an unknown type is a TypeError with nothing sent.
  p->eval("globalThis.got = ''; self.clients.matchAll({type: 'sharedworker'}).then(l => { globalThis.got = l.map(c => c.id).join(); })");
  const auto* workers = lastSent<ipc::FindClients>(*p);
  EXPECT(workers != nullptr);
  if (!workers) return;
  p->context->serviceWorkerGlobal().clientsFound({.request = workers->request, .clients = encodedBytes(sampleClients())});
  p->run();
  EXPECT_EQ(p->eval("got"), "w");
  const size_t sent = p->browser.sent.size();
  EXPECT_EQ(p->eval("self.clients.matchAll({type: 'tab'}).catch(e => { globalThis.bad = e.name; }); 'ok'"), "ok");
  p->run();
  EXPECT_EQ(p->eval("bad"), "TypeError");
  EXPECT_EQ(p->browser.sent.size(), sent);
}

TEST(service_worker_get_asks_for_one_client) {
  auto p = serviceWorkerPage();
  p->eval("globalThis.got = 'none'; self.clients.get('b').then(c => { globalThis.got = c ? c.id : 'none'; })");
  const auto* ask = lastSent<ipc::FindClients>(*p);
  EXPECT(ask != nullptr);
  if (!ask) return;
  EXPECT(ask->id == std::vector<std::string>{"b"});
  EXPECT(ask->withUncontrolled);
  p->context->serviceWorkerGlobal().clientsFound({.request = ask->request, .clients = encodedBytes(std::vector{sampleClients()[1]})});
  p->run();
  EXPECT_EQ(p->eval("got"), "b");

  // Nothing found resolves with undefined.
  p->eval("globalThis.got = 'none'; self.clients.get('zz').then(c => { globalThis.got = String(c); })");
  const auto* none = lastSent<ipc::FindClients>(*p);
  EXPECT(none != nullptr);
  if (!none) return;
  p->context->serviceWorkerGlobal().clientsFound({.request = none->request, .clients = encodedBytes(std::vector<ipc::ClientInfo>{})});
  p->run();
  EXPECT_EQ(p->eval("got"), "undefined");

  // An id of more than 16 KiB resolves undefined, and nothing is sent for it.
  const size_t sent = p->browser.sent.size();
  p->eval("globalThis.got = 'none'; self.clients.get('a'.repeat(17000)).then(c => { globalThis.got = String(c); })");
  p->run();
  EXPECT_EQ(p->eval("got"), "undefined");
  EXPECT_EQ(p->browser.sent.size(), sent);
}

TEST(service_worker_claim_resolves_when_answered) {
  auto p = serviceWorkerPage();
  p->eval("globalThis.claimed = 'no'; self.clients.claim().then(() => { globalThis.claimed = 'yes'; })");
  const auto* ask = lastSent<ipc::ClaimClients>(*p);
  EXPECT(ask != nullptr);
  if (!ask) return;
  p->run();
  EXPECT_EQ(p->eval("claimed"), "no");
  p->context->serviceWorkerGlobal().answered({.request = ask->request});
  p->run();
  EXPECT_EQ(p->eval("claimed"), "yes");
}

TEST(service_worker_open_window_is_refused) {
  auto p = serviceWorkerPage();
  const size_t sent = p->browser.sent.size();
  p->eval("globalThis.refused = 'no'; self.clients.openWindow('https://example.com/').catch(e => { globalThis.refused = e.name; })");
  p->run();
  EXPECT_EQ(p->eval("refused"), "InvalidAccessError");
  EXPECT_EQ(p->browser.sent.size(), sent);
}

TEST(service_worker_client_properties_and_messages) {
  auto p = serviceWorkerPage();
  p->eval("globalThis.cl = null; self.clients.get('b').then(c => { globalThis.cl = c; })");
  const auto* ask = lastSent<ipc::FindClients>(*p);
  EXPECT(ask != nullptr);
  if (!ask) return;
  p->context->serviceWorkerGlobal().clientsFound({.request = ask->request, .clients = encodedBytes(std::vector{sampleClients()[1]})});
  p->run();
  EXPECT_EQ(p->eval("[cl.id, cl.url, cl.type, cl.frameType, cl.visibilityState, cl.focused].join('|')"),
            "b|https://example.com/app/frame|window|nested|hidden|false");

  // A window that cannot be focused or navigated from here is refused; a bad address is a TypeError.
  const size_t sent = p->browser.sent.size();
  p->eval("globalThis.focus = ''; globalThis.nav = ''; cl.focus().catch(e => { globalThis.focus = e.name; });"
          "cl.navigate('https://[').catch(e => { globalThis.nav = e.name; });");
  p->run();
  EXPECT_EQ(p->eval("focus + ' ' + nav"), "InvalidAccessError TypeError");
  EXPECT_EQ(p->browser.sent.size(), sent);

  // A message goes to the client, and a transfer is refused.
  EXPECT_EQ(p->eval("cl.postMessage({a: 1}); 'sent'"), "sent");
  const auto* post = lastSent<ipc::PostToClient>(*p);
  EXPECT(post != nullptr);
  if (post) EXPECT_EQ(post->client, std::string("b"));
  // An ArrayBuffer is copied into the message, and its own buffer is detached.
  EXPECT_EQ(p->eval("globalThis.buf = new ArrayBuffer(4); cl.postMessage(1, [buf]); buf.byteLength"), "0");
  const auto* buffered = lastSent<ipc::PostToClient>(*p);
  EXPECT(buffered != nullptr);
  // What cannot be sent is still a DataCloneError.
  EXPECT_EQ(p->eval("try { cl.postMessage(1, [new ReadableStream()]); 'no' } catch (e) { e.name }"), "DataCloneError");

  // A shared worker is a client too, with no frame.
  p->eval("globalThis.w = null; self.clients.get('w').then(c => { globalThis.w = c; })");
  const auto* find = lastSent<ipc::FindClients>(*p);
  EXPECT(find != nullptr);
  if (!find) return;
  p->context->serviceWorkerGlobal().clientsFound({.request = find->request, .clients = encodedBytes(std::vector{sampleClients()[2]})});
  p->run();
  EXPECT_EQ(p->eval("[w.type, w.frameType, w.id].join('|')"), "sharedworker|none|w");
}

namespace {

// A service worker's own context, with a fake browser behind it.
Fake serviceWorkerContext() {
  Context::Settings settings;
  settings.isWorker = true;
  settings.isServiceWorker = true;
  return Fake("", {}, std::move(settings), "https://example.com/app/sw.js", true);
}

// The last request of the page, of the kind the test asks for.
uint32_t requestOf(const FakeBrowser& browser, size_t back = 1) {
  const auto& m = browser.sent[browser.sent.size() - back];
  if (const auto* r = std::get_if<ipc::RegisterServiceWorker>(&m)) return r->request;
  if (const auto* g = std::get_if<ipc::GetRegistrations>(&m)) return g->request;
  return std::get<ipc::WaitForReady>(m).request;
}

}  // namespace

TEST(register_update_event_comes_after_the_reactions_of_register) {
  Fake page("<!DOCTYPE html><body>", {}, {}, "https://example.com/app/page", true);
  page.eval("globalThis.log = []; navigator.serviceWorker.register('sw.js').then(r => {"
            " log.push('first ' + r.installing.state); r.onupdatefound = () => log.push('updatefound ' + r.installing.state); })");
  const uint32_t request = requestOf(page.browser);
  const ipc::RegistrationInfo info{.id = 2, .scope = "https://example.com/app/", .installing = {versionOf(20, 2, ipc::ServiceWorkerStage::Installing)}};
  // The answer comes before the change of the registration, which then brings nothing new.
  page.context->serviceWorkers().answered({.request = request, .registrations = encodedBytes(std::vector{info})});
  page.context->serviceWorkers().registrationChanged({.registration = 2, .info = encodedBytes(info)});
  page.run();
  EXPECT_EQ(page.eval("log.join('|')"), "first installing|updatefound installing");
}

TEST(service_worker_messages_arrive_once_the_document_has_loaded) {
  Fake page("<!DOCTYPE html><body>", {}, {}, "https://example.com/app/page", true);
  page.eval("globalThis.got = []; navigator.serviceWorker.addEventListener('message', e => got.push(e.data))");
  Message m;
  {
    const Context::Entry entry(*page.context);
    js::ValueList transfer(page.context->vm());
    pack(*page.context, page.context->vm().string(std::string("loaded")), transfer, m, true);
  }
  const auto version = versionOf(61, 6, ipc::ServiceWorkerStage::Activated);
  page.context->serviceWorkers().messageFrom({.document = 7, .source = {version}, .message = ipc::Bytes::of(std::string(m.bytes))});
  page.run();
  EXPECT_EQ(page.eval("got.join()"), "loaded");
}

TEST(extendable_events_and_wait_until_in_a_service_worker) {
  Fake p = serviceWorkerContext();
  EXPECT_EQ(p.eval("[typeof ExtendableEvent, typeof ExtendableMessageEvent, typeof self.clients, typeof self.skipWaiting].join()"),
            "function,function,object,function");
  // Events that the script made are not running, so they cannot wait.
  EXPECT_EQ(p.eval("try { new ExtendableEvent('x').waitUntil(Promise.resolve()); 'no' } catch (e) { e.name }"), "InvalidStateError");
  EXPECT_EQ(p.eval("new ExtendableMessageEvent('message', {data: 5}).data"), "5");
  // The install event waits for what its handler gives, and reports it when that is settled.
  p.eval("globalThis.resolveIt = null; self.oninstall = e => { e.waitUntil(new Promise(r => { resolveIt = r; })); globalThis.ev = e; }");
  p.context->serviceWorkerGlobal().run({.event = 1, .kind = ipc::ServiceWorkerEventKind::Install});
  p.run();
  EXPECT(p.browser.sent.empty());
  p.eval("resolveIt(1); 'ok'");
  const auto* done = std::get_if<ipc::ServiceWorkerEventDone>(&p.browser.sent.back());
  EXPECT(done != nullptr);
  if (done) {
    EXPECT_EQ(done->event, uint32_t{1});
    EXPECT(done->isOk);
  }
  // Once it is over, waitUntil() is an InvalidStateError.
  EXPECT_EQ(p.eval("try { ev.waitUntil(Promise.resolve()); 'no' } catch (e) { e.name }"), "InvalidStateError");
  // A rejected promise makes the event fail; a handler that throws does not.
  p.eval("self.oninstall = e => { e.waitUntil(Promise.reject(1)); }; 'ok'");
  p.context->serviceWorkerGlobal().run({.event = 2, .kind = ipc::ServiceWorkerEventKind::Install});
  p.run();
  const auto* failed = std::get_if<ipc::ServiceWorkerEventDone>(&p.browser.sent.back());
  EXPECT(failed != nullptr);
  if (failed) {
    EXPECT(!failed->isOk);
  }
}

TEST(service_worker_global_scope_has_its_registration_and_worker) {
  Fake p = serviceWorkerContext();
  const ipc::RegistrationInfo info{.id = 9, .scope = "https://example.com/app/", .active = {versionOf(70, 9, ipc::ServiceWorkerStage::Activating)}};
  p.context->serviceWorkerGlobal().start(70, info);
  EXPECT_EQ(p.eval("[registration.scope, serviceWorker.state, serviceWorker.scriptURL, registration.active === serviceWorker].join()"),
            "https://example.com/app/,activating,https://example.com/app/sw.js,true");
}

TEST(service_worker_register_is_refused_by_the_policy_of_the_page) {
  Fake page("<!DOCTYPE html><body>", {}, {}, "https://example.com/app/page", true);
  page.browser.mayLoad = false;
  const size_t before = page.browser.sent.size();
  page.eval("globalThis.refused = ''; navigator.serviceWorker.register('sw.js').catch(e => { refused = e.name })");
  EXPECT_EQ(page.eval("refused"), "SecurityError");
  EXPECT_EQ(page.browser.sent.size(), before);
  // A blob: address is a TypeError for a service worker.
  page.browser.mayLoad = true;
  page.eval("globalThis.blobName = ''; navigator.serviceWorker.register('blob:https://example.com/x').catch(e => { blobName = e.name })");
  EXPECT_EQ(page.eval("blobName"), "TypeError");
}

namespace {

// The bytes of a text message, as a page packs them, for a message from the browser.
ipc::Bytes packedText(Context& c, const std::string& text) {
  Message m;
  {
    const Context::Entry entry(c);
    js::ValueList transfer(c.vm());
    pack(c, c.vm().string(text), transfer, m, true);
  }
  return ipc::Bytes::of(std::string(m.bytes));
}

// A service worker of the page, active, from its registration: the worker is kept in `worker`.
void activeWorker(Fake& page, ipc::ServiceWorkerId id) {
  const ipc::RegistrationInfo info{.id = 8, .scope = "https://example.com/app/", .active = {versionOf(id, 8, ipc::ServiceWorkerStage::Activated)}};
  page.eval("globalThis.worker = null; navigator.serviceWorker.getRegistrations().then(l => { worker = l[0].active; });");
  page.context->serviceWorkers().answered({.request = requestOf(page.browser), .registrations = encodedBytes(std::vector{info})});
  page.run();
}

}  // namespace

TEST(service_worker_onmessage_starts_the_messages_that_wait) {
  Fake page("<!DOCTYPE html><body>", {}, {}, "https://example.com/app/page", true, true);
  page.eval("globalThis.got = []; navigator.serviceWorker.addEventListener('message', e => got.push(e.data))");
  page.context->serviceWorkers().messageFrom({.document = 7, .source = {versionOf(61, 6, ipc::ServiceWorkerStage::Activated)},
                                              .message = packedText(*page.context, "hello")});
  page.run();
  // A listener does not start the messages; the document has not loaded yet.
  EXPECT_EQ(page.eval("got.length"), "0");
  // Setting onmessage starts them, and the message that waited goes to both.
  page.eval("globalThis.got2 = []; navigator.serviceWorker.onmessage = e => got2.push(e.data)");
  EXPECT_EQ(page.eval("got.join() + '|' + got2.join()"), "hello|hello");
}

TEST(service_worker_document_that_goes_inactive_gets_no_more_events) {
  Fake page("<!DOCTYPE html><body>", {}, {}, "https://example.com/app/page", true);
  Context& c = *page.context;
  // A native function that closes the frame of the document, as a navigation would. It reaches the context through `closing`.
  static Context* closing = nullptr;
  closing = &c;
  c.global()->setDirect(c.vm(), c.vm().key("closeIt"),
                        js::Value(js::makeClosure(c.vm(), [](js::VM&, js::Args&) -> js::Value {
                          closing->frame().close();
                          return {};
                        }, 0, {})),
                        js::kHidden);
  const ipc::RegistrationInfo first{.id = 1, .scope = "https://example.com/app/", .installing = {versionOf(10, 1, ipc::ServiceWorkerStage::Installing)}};
  page.eval("globalThis.log = []; navigator.serviceWorker.getRegistration().then(r => {"
            " r.onupdatefound = () => { log.push('updatefound'); closeIt(); };"
            " r.installing.onstatechange = () => log.push('statechange'); })");
  page.context->serviceWorkers().answered({.request = requestOf(page.browser), .registrations = encodedBytes(std::vector{first})});
  page.run();
  // The change makes two events: updatefound closes the document, so the statechange after it does not come.
  const ipc::RegistrationInfo changed{.id = 1, .scope = "https://example.com/app/", .installing = {versionOf(11, 1, ipc::ServiceWorkerStage::Installing)},
                                      .waiting = {versionOf(10, 1, ipc::ServiceWorkerStage::Installed)}};
  page.context->serviceWorkers().registrationChanged({.registration = 1, .info = encodedBytes(changed)});
  page.run();
  EXPECT(!c.isFullyActive());
  closing = nullptr;
  EXPECT_EQ(page.eval("log.join('|')"), "updatefound");
}

TEST(wait_until_counts_a_thenable_that_waits_again) {
  auto p = serviceWorkerPage();
  p->eval("globalThis.reads = 0; self.oninstall = e => { const t = { get then() { reads++; e.waitUntil(Promise.resolve()); return (res) => res(1); } };"
          " e.waitUntil(t); }");
  p->context->serviceWorkerGlobal().run({.event = 5, .kind = ipc::ServiceWorkerEventKind::Install});
  p->run();
  size_t dones = 0;
  bool ok = false;
  for (const auto& m : p->browser.sent) {
    if (const auto* d = std::get_if<ipc::ServiceWorkerEventDone>(&m); d && d->event == 5) {
      ++dones;
      ok = d->isOk;
    }
  }
  EXPECT_EQ(dones, size_t{1});
  EXPECT(ok);
  EXPECT_EQ(p->eval("reads > 0"), "true");
}

TEST(service_worker_ports_go_out_with_the_message_and_come_in_with_it) {
  Fake page("<!DOCTYPE html><body>", {}, {}, "https://example.com/app/page", true);
  activeWorker(page, 80);
  // Out: a MessagePort in the transfer list is a number on the wire, and the browser gets it with the message.
  EXPECT_EQ(page.eval("globalThis.ch = new MessageChannel(); worker.postMessage('x', [ch.port1]); 'sent'"), "sent");
  const auto* post = lastSent<ipc::PostToServiceWorker>(page);
  EXPECT(post != nullptr);
  if (post) {
    EXPECT_EQ(post->ports.size(), size_t{1});
    EXPECT_EQ(post->ports.empty() ? uint32_t{0} : post->ports[0], uint32_t{100});
  }
  EXPECT_EQ(page.browser.numbersCalls, size_t{1});
  // In: numbers from the browser become ports of the event.
  page.eval("globalThis.gotPorts = ''; navigator.serviceWorker.onmessage = e => { gotPorts = e.ports.length + ':' + (e.ports[0] instanceof MessagePort) }");
  page.context->serviceWorkers().messageFrom({.document = 7, .source = {versionOf(80, 8, ipc::ServiceWorkerStage::Activated)},
                                              .message = packedText(*page.context, "with port"), .ports = {55}});
  page.run();
  EXPECT_EQ(page.eval("gotPorts"), "1:true");
  EXPECT_EQ(page.browser.lastInbound.size(), size_t{1});
}

TEST(client_and_worker_messages_carry_ports) {
  auto p = serviceWorkerPage();
  p->eval("globalThis.cl = null; self.clients.get('a').then(c => { cl = c; })");
  const auto* find = lastSent<ipc::FindClients>(*p);
  EXPECT(find != nullptr);
  if (!find) return;
  const std::vector<ipc::ClientInfo> one{sampleClients()[0]};
  p->context->serviceWorkerGlobal().clientsFound({.request = find->request, .clients = encodedBytes(one)});
  p->run();
  EXPECT_EQ(p->eval("globalThis.ch2 = new MessageChannel(); cl.postMessage('y', [ch2.port2]); 'sent'"), "sent");
  const auto* post = lastSent<ipc::PostToClient>(*p);
  EXPECT(post != nullptr);
  if (post) EXPECT_EQ(post->ports.size(), size_t{1});
  // In the worker, a message with a port gets it in its event.
  p->eval("globalThis.gotPorts = ''; self.onmessage = e => { gotPorts = e.ports.length + ':' + (e.ports[0] instanceof MessagePort) }");
  p->context->serviceWorkerGlobal().run({.event = 7, .kind = ipc::ServiceWorkerEventKind::Message,
                                         .message = packedText(*p->context, "in worker"), .ports = {56}});
  p->run();
  EXPECT_EQ(p->eval("gotPorts"), "1:true");
}

TEST(extendable_message_event_checks_its_ports_and_source) {
  auto p = serviceWorkerPage();
  EXPECT_EQ(p->eval("(() => { try { new ExtendableMessageEvent('message', { ports: [1, 2, 3] }); return 'no'; } catch (e) { return e.name; } })()"),
            "TypeError");
  EXPECT_EQ(p->eval("(() => { try { new ExtendableMessageEvent('message', { source: self }); return 'no'; } catch (e) { return e.name; } })()"),
            "TypeError");
  EXPECT_EQ(p->eval("new ExtendableMessageEvent('message', { source: null, ports: [] }).type"), "message");
}

TEST(cache_details_round_trip) {
  CacheDetails d;
  d.type = "opaque";
  d.url = "https://example.test/a?b";
  d.statusText = "Fine";
  d.status = 203;
  d.redirected = true;
  d.headers = {{"content-type", "text/plain"}, {"x-a", "1"}};
  d.mode = "no-cors";
  d.keepalive = true;
  d.destination = "style";
  d.isReload = true;
  d.isHistory = true;
  const std::string bytes = encodeCacheDetails(d);
  EXPECT(!bytes.empty());
  const auto back = decodeCacheDetails(bytes);
  EXPECT(back.has_value());
  if (!back) return;
  EXPECT_EQ(back->type, std::string("opaque"));
  EXPECT_EQ(back->url, std::string("https://example.test/a?b"));
  EXPECT_EQ(back->status, uint32_t{203});
  EXPECT_EQ(back->redirected, true);
  EXPECT_EQ(back->headers.size(), size_t{2});
  EXPECT_EQ(back->headers[1].value, std::string("1"));
  EXPECT_EQ(back->mode, std::string("no-cors"));
  EXPECT_EQ(back->keepalive, true);
  EXPECT_EQ(back->destination, std::string("style"));
  EXPECT_EQ(back->isReload, true);
  EXPECT_EQ(back->isHistory, true);
}

TEST(cache_details_of_version_1_have_no_request_flags) {
  // A record of version 1 is the fields of CacheDetails alone, as they were written before the request flags.
  CacheDetails d;
  d.status = 404;
  d.url = "https://example.test/old";
  ipc::Writer w;
  uint8_t version = 1;
  w(version, d);
  const std::string bytes(w.bytes.begin(), w.bytes.end());
  const auto back = decodeCacheDetails(bytes);
  EXPECT(back.has_value());
  if (!back) return;
  EXPECT_EQ(back->status, uint32_t{404});
  EXPECT_EQ(back->url, std::string("https://example.test/old"));
  EXPECT_EQ(back->destination, std::string(""));
  EXPECT_EQ(back->isReload, false);
  EXPECT_EQ(back->isHistory, false);
  EXPECT_EQ(back->hidden.isHeld, false);
  // A version 1 record with bytes of version 2 after it is damaged.
  EXPECT_EQ(decodeCacheDetails(bytes + std::string(1, '\0')).has_value(), false);
}

TEST(cache_details_rejects_damage) {
  const std::string good = encodeCacheDetails(CacheDetails{});
  EXPECT(decodeCacheDetails(good).has_value());
  EXPECT_EQ(decodeCacheDetails("").has_value(), false);
  // Another version, and every cut short, is nothing.
  std::string other = good;
  other[0] = 3;
  EXPECT_EQ(decodeCacheDetails(other).has_value(), false);
  for (size_t n = 0; n < good.size(); ++n) EXPECT_EQ(decodeCacheDetails(good.substr(0, n)).has_value(), false);
  // Bytes after the record are not allowed.
  EXPECT_EQ(decodeCacheDetails(good + "x").has_value(), false);
  // A status above 999 is refused.
  CacheDetails big;
  big.status = 1000;
  EXPECT_EQ(decodeCacheDetails(encodeCacheDetails(big)).has_value(), false);
  // Too large a record is nothing, both ways.
  CacheDetails huge;
  huge.url.assign(ipc::kMaxCacheHead + 1, 'a');
  EXPECT_EQ(encodeCacheDetails(huge).empty(), true);
  EXPECT_EQ(decodeCacheDetails(std::string(ipc::kMaxCacheHead + 1, '\0')).has_value(), false);
}

TEST(cache_query_round_trip) {
  ipc::CacheQuery q{.url = "https://example.test/", .method = "GET", .headers = {{"accept", "*/*"}}, .ignoresSearch = true};
  const auto back = decodeCacheQuery(encodeCacheQuery(q));
  EXPECT(back.has_value());
  if (!back) return;
  EXPECT_EQ(back->url, std::string("https://example.test/"));
  EXPECT_EQ(back->ignoresSearch, true);
  EXPECT_EQ(back->ignoresVary, false);
  EXPECT_EQ(back->headers.size(), size_t{1});
}

namespace {

// The bytes of a name as the messages carry it.
std::string utf16Name(const std::u16string& s) { return std::string(reinterpret_cast<const char*>(s.data()), s.size() * sizeof(char16_t)); }

// A list of one value, which is moved in (an initializer list would copy it).
template <typename T>
std::vector<T> oneOf(T v) {
  std::vector<T> out;
  out.push_back(std::move(v));
  return out;
}

// A value as the messages encode it, as bytes.
template <typename T>
std::string bytesOfEncoded(const T& v) {
  const auto bytes = ipc::encode(v);
  return std::string(bytes.begin(), bytes.end());
}

}  // namespace

TEST(caches_exist_only_where_the_page_is_secure) {
  Fake secure("", {}, {}, "https://example.com/", false, false, true);
  EXPECT_EQ(secure.eval("typeof caches + ' ' + typeof CacheStorage + ' ' + typeof Cache"), "object function function");
  Fake plain("", {}, {}, "http://example.com/", false, false, true);
  EXPECT_EQ(plain.eval("typeof caches + ' ' + typeof CacheStorage + ' ' + typeof Cache"), "undefined undefined undefined");
  Fake off("", {}, {}, "https://example.com/", false, false, false);
  EXPECT_EQ(off.eval("typeof caches"), "undefined");
}

TEST(cache_open_names_go_to_the_browser_as_utf16) {
  Fake p("", {}, {}, "https://example.com/", false, false, true);
  p.eval("globalThis.out = []; caches.open('a\\uD800').then(c => out.push(c instanceof Cache ? 'cache' : 'other'))");
  EXPECT_EQ(p.cacheBrowser.waiting.size(), size_t{1});
  if (p.cacheBrowser.waiting.empty()) return;
  EXPECT(p.cacheBrowser.waiting[0].call.op == ipc::CacheOp::Open);
  EXPECT_EQ(p.cacheBrowser.waiting[0].call.name.size(), size_t{1});
  EXPECT_EQ(p.cacheBrowser.waiting[0].call.name[0].small, utf16Name(std::u16string{u'a', 0xD800}));
  p.answerCache({.error = ipc::CacheError::None, .cache = 5});
  EXPECT_EQ(p.eval("out.join()"), "cache");
  // The object gives its cache back once, when the context ends.
  p.context->caches().end();
  p.context->caches().end();
  EXPECT_EQ(p.cacheBrowser.released.size(), size_t{1});
  if (!p.cacheBrowser.released.empty()) EXPECT_EQ(p.cacheBrowser.released[0], ipc::CacheId{5});
}

TEST(cache_storage_has_delete_and_keys_settle_from_the_answer) {
  Fake p("", {}, {}, "https://example.com/", false, false, true);
  p.eval("globalThis.out = []; caches.has('x').then(v => out.push('has ' + v)); caches.delete('x').then(v => out.push('del ' + v));"
         " caches.keys().then(k => out.push('keys ' + k.length + ' ' + k[0] + ' ' + k[0].length))");
  EXPECT_EQ(p.cacheBrowser.waiting.size(), size_t{3});
  if (p.cacheBrowser.waiting.size() != 3) return;
  EXPECT(p.cacheBrowser.waiting[0].call.op == ipc::CacheOp::Has);
  EXPECT(p.cacheBrowser.waiting[1].call.op == ipc::CacheOp::Delete);
  EXPECT(p.cacheBrowser.waiting[2].call.op == ipc::CacheOp::Names);
  p.answerCache({.error = ipc::CacheError::None, .value = true});
  p.answerCache({.error = ipc::CacheError::None, .value = false});
  // Names come as a list of UTF-16 strings, each as the messages carry it.
  const std::vector<std::string> names{utf16Name(u"ab")};
  p.answerCache({.error = ipc::CacheError::None, .names = ipc::Bytes::of(bytesOfEncoded(names))});
  EXPECT_EQ(p.eval("out.join('|')"), "has true|del false|keys 1 ab 2");
}

TEST(cache_errors_become_dom_exceptions) {
  Fake p("", {}, {}, "https://example.com/", false, false, true);
  p.eval("globalThis.out = []; caches.open('a').catch(e => out.push(e.name)); caches.open('b').catch(e => out.push(e.name));"
         " caches.open('c').catch(e => out.push(e.name)); caches.open('d').catch(e => out.push(e.name))");
  p.answerCache({.error = ipc::CacheError::Quota});
  p.answerCache({.error = ipc::CacheError::Gone});
  p.answerCache({.error = ipc::CacheError::Invalid});
  p.answerCache({.error = ipc::CacheError::Failed});
  EXPECT_EQ(p.eval("out.join('|')"), "QuotaExceededError|UnknownError|InvalidStateError|UnknownError");
}

TEST(cache_match_gives_the_response_as_it_was_put) {
  Fake p("", {}, {}, "https://example.com/", false, false, true);
  CacheDetails d;
  d.type = "basic";
  d.url = "https://example.com/x";
  d.status = 201;
  d.statusText = "Made";
  d.headers = {{"content-type", "text/plain"}};
  ipc::CachedHead head;
  head.url = "https://example.com/x";
  head.method = "GET";
  head.details = encodeCacheDetails(d);
  // Each answer takes its own results, as they are moved.
  const auto makeFound = [&head] {
    ipc::CacheFound found;
    found.head = ipc::Bytes::of(bytesOfEncoded(head));
    found.body.push_back(ipc::Bytes::of("hello"));
    return found;
  };
  p.eval("globalThis.out = []; caches.match('https://example.com/x').then(r => out.push(r.status + ' ' + r.statusText + ' '"
         " + r.headers.get('content-type') + ' ' + r.type + ' ' + (r.body !== null) + ' ' + r.headers.get('x') + ' ' + r.url))");
  p.answerCache({.error = ipc::CacheError::None}, oneOf(makeFound()));
  EXPECT_EQ(p.eval("out.join()"), "201 Made text/plain basic true null https://example.com/x");
  p.eval("globalThis.text = ''; caches.match('https://example.com/x').then(r => r.text()).then(t => text = t)");
  p.answerCache({.error = ipc::CacheError::None}, oneOf(makeFound()));
  p.run();
  EXPECT_EQ(p.eval("text"), "hello");
}

TEST(cache_put_sends_the_entry_and_refuses_what_it_must) {
  Fake p("", {}, {}, "https://example.com/", false, false, true);
  p.eval("globalThis.c = null; caches.open('a').then(x => c = x)");
  p.answerCache({.error = ipc::CacheError::None, .cache = 9});
  p.eval("globalThis.out = []; c.put('https://example.com/x', new Response('hi', {status: 200, headers: {'x-a': '1'}}))"
         ".then(() => out.push('ok'), e => out.push(e.name))");
  EXPECT_EQ(p.cacheBrowser.waiting.size(), size_t{1});
  if (p.cacheBrowser.waiting.empty()) return;
  EXPECT(p.cacheBrowser.waiting[0].isPut);
  EXPECT_EQ(p.cacheBrowser.waiting[0].put.size(), size_t{1});
  if (p.cacheBrowser.waiting[0].put.empty()) return;
  const ipc::CachePut& e = p.cacheBrowser.waiting[0].put[0];
  EXPECT_EQ(e.cache, ipc::CacheId{9});
  EXPECT_EQ(e.count, uint32_t{1});
  EXPECT_EQ(e.body.size(), size_t{1});
  if (!e.body.empty()) EXPECT_EQ(e.body[0].small, std::string("hi"));
  p.answerCache({.error = ipc::CacheError::None});
  EXPECT_EQ(p.eval("out.join()"), "ok");
  // Refusals are TypeErrors, and nothing is sent for them.
  const size_t before = p.cacheBrowser.waiting.size();
  p.eval("out = []; c.put('https://example.com/x', new Response('a', {status: 206})).catch(e => out.push(e.name));"
         " c.put('https://example.com/x', new Response('a', {headers: {vary: '*'}})).catch(e => out.push(e.name));"
         " c.put(new Request('https://example.com/x', {method: 'POST', body: 'a'}), new Response('a')).catch(e => out.push(e.name));"
         " c.put('ftp://example.com/x', new Response('a')).catch(e => out.push(e.name));"
         " c.put('https://example.com/x', new Response('a', {headers: {vary: 'accept, *'}})).catch(e => out.push(e.name))");
  EXPECT_EQ(p.cacheBrowser.waiting.size(), before);
  EXPECT_EQ(p.eval("out.join('|')"), "TypeError|TypeError|TypeError|TypeError|TypeError");
}

TEST(cache_put_marks_a_body_used_at_once) {
  Fake p("", {}, {}, "https://example.com/", false, false, true);
  p.eval("globalThis.c = null; caches.open('a').then(x => c = x)");
  p.answerCache({.error = ipc::CacheError::None, .cache = 9});
  p.eval("globalThis.r = new Response('abc'); globalThis.out = []; c.put('https://example.com/x', r).then(() => out.push('ok'));"
         " c.put('https://example.com/x', r).catch(e => out.push(e.name))");
  EXPECT_EQ(p.eval("r.bodyUsed"), "true");
  p.answerCache({.error = ipc::CacheError::None});
  EXPECT_EQ(p.eval("out.join('|')"), "TypeError|ok");
}

TEST(cache_add_fetches_and_puts_one_entry) {
  Fake p("", {{"https://example.com/a", Fake::Answer{"body-a"}}}, {}, "https://example.com/", false, false, true);
  p.eval("globalThis.c = null; globalThis.out = []; caches.open('a').then(x => c = x)");
  p.answerCache({.error = ipc::CacheError::None, .cache = 9});
  p.eval("c.add('https://example.com/a').then(() => out.push('ok'), e => out.push(e.name))");
  // Nothing is sent to the browser before the response is read; the evals run what the fetches have settled.
  for (int k = 0; k < 3; ++k) p.eval("0");
  EXPECT_EQ(p.cacheBrowser.waiting.size(), size_t{1});
  if (p.cacheBrowser.waiting.size() != 1) return;
  EXPECT(p.cacheBrowser.waiting[0].isPut);
  EXPECT_EQ(p.cacheBrowser.waiting[0].put.size(), size_t{1});
  if (p.cacheBrowser.waiting[0].put.empty()) return;
  EXPECT_EQ(p.cacheBrowser.waiting[0].put[0].cache, ipc::CacheId{9});
  EXPECT_EQ(p.cacheBrowser.waiting[0].put[0].body.size(), size_t{1});
  if (!p.cacheBrowser.waiting[0].put[0].body.empty()) EXPECT_EQ(p.cacheBrowser.waiting[0].put[0].body[0].small, std::string("body-a"));
  p.answerCache({.error = ipc::CacheError::None});
  EXPECT_EQ(p.eval("out.join('|')"), "ok");
}

TEST(cache_addall_puts_all_together_or_nothing) {
  Fake p("", {{"https://example.com/a", Fake::Answer{"a"}}, {"https://example.com/b", Fake::Answer{"b"}}}, {}, "https://example.com/",
         false, false, true);
  p.eval("globalThis.c = null; globalThis.out = []; caches.open('a').then(x => c = x)");
  p.answerCache({.error = ipc::CacheError::None, .cache = 9});
  p.eval("c.addAll(['https://example.com/a', 'https://example.com/b']).then(() => out.push('ok'), e => out.push(e.name))");
  for (int k = 0; k < 3; ++k) p.eval("0");  // each eval ends the entry, which runs what the fetches have settled
  // Both requests are put as one call with two entries.
  EXPECT_EQ(p.cacheBrowser.waiting.size(), size_t{1});
  if (p.cacheBrowser.waiting.size() != 1) return;
  EXPECT_EQ(p.cacheBrowser.waiting[0].put.size(), size_t{2});
  p.answerCache({.error = ipc::CacheError::None});
  EXPECT_EQ(p.eval("out.join('|')"), "ok");
}

TEST(cache_addall_puts_nothing_when_one_request_fails) {
  Fake p("", {{"https://example.com/a", Fake::Answer{"a"}}}, {}, "https://example.com/", false, false, true);
  p.eval("globalThis.c = null; globalThis.out = []; caches.open('a').then(x => c = x)");
  p.answerCache({.error = ipc::CacheError::None, .cache = 9});
  // The second one is a 404, so the whole addAll is a TypeError, and nothing is put.
  p.eval("c.addAll(['https://example.com/a', 'https://example.com/missing']).then(() => out.push('ok'), e => out.push(e.name))");
  for (int k = 0; k < 3; ++k) p.eval("0");  // each eval ends the entry, which runs what the fetches have settled
  EXPECT_EQ(p.cacheBrowser.waiting.size(), size_t{0});
  EXPECT_EQ(p.eval("out.join('|')"), "TypeError");
}

TEST(cache_addall_of_nothing_resolves_without_a_call) {
  Fake p("", {}, {}, "https://example.com/", false, false, true);
  p.eval("globalThis.c = null; globalThis.out = []; caches.open('a').then(x => c = x)");
  p.answerCache({.error = ipc::CacheError::None, .cache = 9});
  const size_t before = p.cacheBrowser.waiting.size();
  p.eval("c.addAll([]).then(v => out.push('ok ' + v))");
  EXPECT_EQ(p.cacheBrowser.waiting.size(), before);
  EXPECT_EQ(p.eval("out.join('|')"), "ok undefined");
}

TEST(cache_answer_runs_its_reactions_without_another_event) {
  Fake p("", {}, {}, "https://example.com/", false, false, true);
  p.eval("globalThis.out = []; caches.has('x').then(v => out.push('has ' + v))");
  EXPECT_EQ(p.cacheBrowser.waiting.size(), size_t{1});
  if (p.cacheBrowser.waiting.empty()) return;
  // The answer alone runs the reaction: nothing else happens after it.
  CacheHandler h = std::move(p.cacheBrowser.waiting.front().handler);
  p.cacheBrowser.waiting.pop_front();
  ipc::CacheAnswer a;
  a.value = true;
  h.onAnswer(a);
  EXPECT_EQ(p.eval("out.join('|')"), "has true");
}

TEST(cache_put_reads_a_stream_body_and_refuses_a_locked_one) {
  Fake p("", {}, {}, "https://example.com/", false, false, true);
  p.eval("globalThis.c = null; globalThis.out = []; caches.open('a').then(x => c = x)");
  p.answerCache({.error = ipc::CacheError::None, .cache = 9});
  p.eval("globalThis.s = new ReadableStream({start(k) { k.enqueue(new TextEncoder().encode('st')); k.close(); }});"
         " c.put('https://example.com/s', new Response(s)).then(() => out.push('ok'), e => out.push(e.name))");
  for (int k = 0; k < 3; ++k) p.eval("0");
  EXPECT_EQ(p.cacheBrowser.waiting.size(), size_t{1});
  if (p.cacheBrowser.waiting.empty()) return;
  EXPECT(p.cacheBrowser.waiting[0].isPut);
  if (!p.cacheBrowser.waiting[0].put.empty() && !p.cacheBrowser.waiting[0].put[0].body.empty()) {
    EXPECT_EQ(p.cacheBrowser.waiting[0].put[0].body[0].small, std::string("st"));
  }
  p.answerCache({.error = ipc::CacheError::None});
  EXPECT_EQ(p.eval("out.join('|')"), "ok");
  // A locked stream is a TypeError, and nothing is sent.
  const size_t before = p.cacheBrowser.waiting.size();
  p.eval("globalThis.s2 = new ReadableStream({}); globalThis.r2 = new Response(s2); r2.body.getReader();"
         " c.put('https://example.com/s', r2).catch(e => out.push(e.name))");
  for (int k = 0; k < 3; ++k) p.eval("0");
  EXPECT_EQ(p.cacheBrowser.waiting.size(), before);
  EXPECT_EQ(p.eval("out.join('|')"), "ok|TypeError");
}

TEST(cache_put_of_a_clone_works) {
  Fake p("", {}, {}, "https://example.com/", false, false, true);
  p.eval("globalThis.c = null; globalThis.out = []; caches.open('a').then(x => c = x)");
  p.answerCache({.error = ipc::CacheError::None, .cache = 9});
  p.eval("globalThis.r = new Response('abc'); c.put('https://example.com/x', r.clone()).then(() => out.push('ok'))");
  for (int k = 0; k < 3; ++k) p.eval("0");
  EXPECT_EQ(p.cacheBrowser.waiting.size(), size_t{1});
  if (p.cacheBrowser.waiting.empty()) return;
  p.answerCache({.error = ipc::CacheError::None});
  EXPECT_EQ(p.eval("out.join('|')"), "ok");
}

TEST(cache_add_keeps_its_cache_until_the_put_is_sent) {
  Fake p("", {{"https://example.com/a", Fake::Answer{"a"}}}, {}, "https://example.com/", false, false, true);
  p.eval("globalThis.c = null; caches.open('a').then(x => c = x)");
  p.answerCache({.error = ipc::CacheError::None, .cache = 9});
  {
    // The add is made without running the fetch: the page is only asked to run the script.
    const Context::Entry entry(*p.context);
    p.context->vm().runScriptUtf8("c.add('https://example.com/a'); c = null", "test");
  }
  // The cache object is collected while its add waits for the fetch. Only the add keeps it now.
  p.context->vm().heap().collect();
  EXPECT_EQ(p.cacheBrowser.released.size(), size_t{0});
  for (int k = 0; k < 3; ++k) p.eval("0");
  // The put is sent with the cache, and only then is the collected object's cache released.
  EXPECT_EQ(p.cacheBrowser.waiting.size(), size_t{1});
  if (!p.cacheBrowser.waiting.empty()) {
    EXPECT(p.cacheBrowser.waiting[0].isPut);
    if (!p.cacheBrowser.waiting[0].put.empty()) EXPECT_EQ(p.cacheBrowser.waiting[0].put[0].cache, ipc::CacheId{9});
  }
  p.answerCache({.error = ipc::CacheError::None});
  p.context->vm().heap().collect();
  p.eval("0");
  EXPECT_EQ(p.cacheBrowser.released.size(), size_t{1});
  if (p.cacheBrowser.log.size() == 2) {
    EXPECT_EQ(p.cacheBrowser.log[0], std::string("put"));
    EXPECT_EQ(p.cacheBrowser.log[1], std::string("release"));
  }
}

TEST(cache_put_keeps_the_fragment_of_the_url) {
  Fake p("", {}, {}, "https://example.com/", false, false, true);
  p.eval("globalThis.c = null; caches.open('a').then(x => c = x)");
  p.answerCache({.error = ipc::CacheError::None, .cache = 9});
  p.eval("c.put('https://example.com/x#frag', new Response('a'))");
  for (int k = 0; k < 3; ++k) p.eval("0");
  EXPECT_EQ(p.cacheBrowser.waiting.size(), size_t{1});
  if (p.cacheBrowser.waiting.empty() || p.cacheBrowser.waiting[0].put.empty()) return;
  const auto head = ipc::decode<ipc::CachedHead>(std::span<const uint8_t>(
      reinterpret_cast<const uint8_t*>(p.cacheBrowser.waiting[0].put[0].head.small.data()), p.cacheBrowser.waiting[0].put[0].head.small.size()));
  EXPECT(head.has_value());
  if (head) EXPECT_EQ(head->url, std::string("https://example.com/x#frag"));
}

TEST(cache_storage_match_sends_cache_name_option) {
  Fake p("", {}, {}, "https://example.com/", false, false, true);
  p.eval("caches.match('https://example.com/x', {cacheName: 'a'})");
  EXPECT_EQ(p.cacheBrowser.waiting.size(), size_t{1});
  if (p.cacheBrowser.waiting.empty()) return;
  const auto& call = p.cacheBrowser.waiting[0].call;
  EXPECT(call.op == ipc::CacheOp::Match);
  EXPECT_EQ(call.cache, ipc::CacheId{0});
  EXPECT_EQ(call.name.size(), size_t{1});
  if (!call.name.empty()) EXPECT_EQ(call.name[0].small, utf16Name(u"a"));
  // An empty name is still a name.
  p.eval("caches.match('https://example.com/x', {cacheName: ''})");
  EXPECT_EQ(p.cacheBrowser.waiting.size(), size_t{2});
  if (p.cacheBrowser.waiting.size() == 2) {
    EXPECT_EQ(p.cacheBrowser.waiting[1].call.name.size(), size_t{1});
    if (!p.cacheBrowser.waiting[1].call.name.empty()) EXPECT_EQ(p.cacheBrowser.waiting[1].call.name[0].small, std::string());
  }
  // Without the option, every cache is looked in: no name.
  p.eval("caches.match('https://example.com/x')");
  EXPECT_EQ(p.cacheBrowser.waiting.size(), size_t{3});
  if (p.cacheBrowser.waiting.size() == 3) EXPECT_EQ(p.cacheBrowser.waiting[2].call.name.size(), size_t{0});
}

TEST(cache_aborted_requests_reject_with_the_reason) {
  Fake p("", {{"https://example.com/a", Fake::Answer{"a"}}}, {}, "https://example.com/", false, false, true);
  p.eval("globalThis.c = null; globalThis.out = []; caches.open('a').then(x => c = x)");
  p.answerCache({.error = ipc::CacheError::None, .cache = 9});
  // Aborted before the call: put and add reject with AbortError, and nothing is sent.
  p.eval("const ac = new AbortController(); ac.abort(); const r = new Request('https://example.com/x', {signal: ac.signal});"
         " c.put(r, new Response('a')).catch(e => out.push('put ' + e.name)); c.add(r).catch(e => out.push('add ' + e.name));");
  for (int k = 0; k < 3; ++k) p.eval("0");
  EXPECT_EQ(p.cacheBrowser.waiting.size(), size_t{0});
  EXPECT_EQ(p.eval("out.join('|')"), "put AbortError|add AbortError");
  // Aborted right after the call: addAll rejects with the reason, and puts nothing.
  p.eval("globalThis.ac2 = new AbortController(); const r2 = new Request('https://example.com/a', {signal: ac2.signal});"
         " c.addAll([r2]).catch(e => out.push('all ' + e.name)); ac2.abort();");
  for (int k = 0; k < 3; ++k) p.eval("0");
  EXPECT_EQ(p.cacheBrowser.waiting.size(), size_t{0});
  EXPECT_EQ(p.eval("out.join('|')"), "put AbortError|add AbortError|all AbortError");
}

namespace {

// A fetch of a service worker, as the browser sends it: a GET of `url` with `head`, numbered `event`.
ipc::ServiceWorkerFetch fetchOf(uint32_t event, const std::string& url, const ipc::ServiceFetchHead& head = {}) {
  return {.event = event, .url = url, .head = encodedBytes(head), .client = "client-1", .resultingClient = "client-2", .replacedClient = "client-0"};
}

// The kinds of the messages that answer fetches, in the order they went: answer, data, end and done.
std::string answerKinds(const FakeBrowser& browser) {
  std::string out;
  for (const auto& m : browser.sent) {
    const char* kind = std::holds_alternative<ipc::ServiceFetchAnswer>(m)  ? "answer"
                       : std::holds_alternative<ipc::ServiceFetchData>(m) ? "data"
                       : std::holds_alternative<ipc::ServiceFetchEnd>(m)  ? "end"
                       : std::holds_alternative<ipc::ServiceWorkerEventDone>(m) ? "done"
                                                                              : nullptr;
    if (!kind) continue;
    if (!out.empty()) out += ',';
    out += kind;
  }
  return out;
}

template <typename T>
std::vector<const T*> sentOf(const FakeBrowser& browser) {
  std::vector<const T*> out;
  for (const auto& m : browser.sent) {
    if (const auto* one = std::get_if<T>(&m)) out.push_back(one);
  }
  return out;
}

// The bytes of a piece, as text.
std::string piecesText(const ipc::ServiceFetchData& d) {
  const auto text = d.data.take(ipc::kMaxServiceFetchPiece);
  return text ? *text : std::string("<too large>");
}

// The head that the answer carries, if it decodes.
std::optional<ipc::ServiceResponseHead> answerHead(const ipc::ServiceFetchAnswer& a) {
  const auto text = a.head.take(ipc::kMaxServiceFetchHead);
  if (!text) return std::nullopt;
  return ipc::decode<ipc::ServiceResponseHead>({reinterpret_cast<const uint8_t*>(text->data()), text->size()});
}

}  // namespace

TEST(fetch_event_is_made_with_a_request_and_only_in_a_service_worker) {
  Fake p = serviceWorkerContext();
  EXPECT_EQ(p.eval("[typeof FetchEvent, typeof FetchEvent.prototype.respondWith, 'onfetch' in self].join()"), "function,function,true");
  EXPECT_EQ(p.eval("new FetchEvent('fetch', {request: new Request('https://example.com/a')}).request.url"), "https://example.com/a");
  EXPECT_EQ(p.eval("try { new FetchEvent('fetch', {}); 'no' } catch (e) { e.name }"), "TypeError");
  EXPECT_EQ(p.eval("try { new FetchEvent('fetch'); 'no' } catch (e) { e.name }"), "TypeError");
  EXPECT_EQ(p.eval("const f = new FetchEvent('fetch', {request: new Request('https://example.com/a'), clientId: 'c-3'});"
                   " [f.clientId, f.resultingClientId, f.replacesClientId === '', f instanceof ExtendableEvent, f.cancelable].join()"),
            "c-3,,true,true,false");
  // Made by a script, it is not running, so it cannot respond.
  EXPECT_EQ(p.eval("try { new FetchEvent('fetch', {request: new Request('https://example.com/a')}).respondWith(new Response('x')); 'no' }"
                   " catch (e) { e.name }"),
            "InvalidStateError");
  Fake plain("<!DOCTYPE html><body>");
  EXPECT_EQ(plain.eval("typeof FetchEvent"), "undefined");
}

TEST(fetch_event_answer_goes_head_data_end_then_done) {
  Fake p = serviceWorkerContext();
  p.eval(
      "globalThis.seen = ''; self.onfetch = e => { seen = [e.request.url, e.request.mode, e.request.method, e.request.destination,"
      " e.request.referrer, e.clientId, e.resultingClientId, e.replacesClientId].join('|');"
      " e.respondWith(new Response('hi', {status: 201, statusText: 'Made', headers: {'x-a': '1'}})); }");
  ipc::ServiceFetchHead head;
  head.destination = "image";
  head.referrer = "https://example.com/app/";
  head.headers = {{"accept", "image/png"}};
  p.context->serviceWorkerGlobal().fetch(fetchOf(1, "https://example.com/app/x.png", head));
  p.run();
  EXPECT_EQ(p.eval("seen"), "https://example.com/app/x.png|no-cors|GET|image|https://example.com/app/|client-1|client-2|client-0");
  EXPECT_EQ(answerKinds(p.browser), "answer,data,end,done");
  const auto answers = sentOf<ipc::ServiceFetchAnswer>(p.browser);
  EXPECT_EQ(answers.size(), size_t{1});
  if (answers.size() != 1) return;
  EXPECT(answers[0]->result == ipc::ServiceFetchResult::Response);
  const auto answered = answerHead(*answers[0]);
  EXPECT(answered.has_value());
  if (answered) {
    EXPECT(answered->type == ipc::ServiceResponseType::Default);
    EXPECT_EQ(answered->status, uint16_t{201});
    EXPECT_EQ(answered->statusText, std::string("Made"));
    EXPECT(std::any_of(answered->headers.begin(), answered->headers.end(), [](const ipc::HttpHeader& h) { return h.name == "x-a" && h.value == "1"; }));
  }
  const auto data = sentOf<ipc::ServiceFetchData>(p.browser);
  EXPECT_EQ(data.size(), size_t{1});
  if (!data.empty()) EXPECT_EQ(piecesText(*data[0]), std::string("hi"));
  const auto ends = sentOf<ipc::ServiceFetchEnd>(p.browser);
  EXPECT_EQ(ends.size(), size_t{1});
  if (!ends.empty()) { EXPECT(ends[0]->isOk); }
  const auto done = sentOf<ipc::ServiceWorkerEventDone>(p.browser);
  EXPECT_EQ(done.size(), size_t{1});
  if (!done.empty()) { EXPECT(done[0]->isOk && done[0]->event == 1); }
}

TEST(fetch_event_without_a_response_goes_to_the_network_or_fails_when_cancelled) {
  Fake p = serviceWorkerContext();
  p.eval(
      "globalThis.log = []; self.onfetch = e => { e.handled.then(() => log.push('ok'), () => log.push('rejected'));"
      " if (e.request.url.endsWith('/cancel')) e.preventDefault(); }");
  p.context->serviceWorkerGlobal().fetch(fetchOf(1, "https://example.com/app/a"));
  p.context->serviceWorkerGlobal().fetch(fetchOf(2, "https://example.com/app/cancel"));
  p.run();
  EXPECT_EQ(p.eval("log.join()"), "ok,rejected");
  // The first goes to the network; the cancelled one fails, and its event is over with a failure.
  const auto answers = sentOf<ipc::ServiceFetchAnswer>(p.browser);
  EXPECT_EQ(answers.size(), size_t{2});
  if (answers.size() == 2) {
    EXPECT(answers[0]->result == ipc::ServiceFetchResult::Network);
    EXPECT(answers[1]->result == ipc::ServiceFetchResult::Error);
  }
  EXPECT_EQ(answerKinds(p.browser), "answer,done,answer,done");
  const auto done = sentOf<ipc::ServiceWorkerEventDone>(p.browser);
  EXPECT_EQ(done.size(), size_t{2});
  if (done.size() == 2) { EXPECT(done[0]->isOk && !done[1]->isOk); }
}

TEST(fetch_event_respond_with_runs_once_and_stops_the_other_listeners) {
  Fake p = serviceWorkerContext();
  p.eval(
      "globalThis.log = []; self.addEventListener('fetch', e => { log.push('first');"
      " try { e.respondWith(new Response('a')); e.respondWith(new Response('b')); } catch (x) { log.push(x.name); } });"
      " self.addEventListener('fetch', e => { log.push('second'); e.respondWith(new Response('c')); });");
  p.context->serviceWorkerGlobal().fetch(fetchOf(1, "https://example.com/app/a"));
  p.run();
  EXPECT_EQ(p.eval("log.join()"), "first,InvalidStateError");
  EXPECT_EQ(answerKinds(p.browser), "answer,data,end,done");
  const auto data = sentOf<ipc::ServiceFetchData>(p.browser);
  if (data.size() == 1) EXPECT_EQ(piecesText(*data[0]), std::string("a"));
}

TEST(fetch_event_responses_that_cannot_be_given_are_errors) {
  Fake p = serviceWorkerContext();
  p.eval(
      "globalThis.kept = null; globalThis.log = []; self.onfetch = e => {"
      " const what = new URL(e.request.url).pathname; const name = what.slice(what.lastIndexOf('/') + 1);"
      " e.handled.then(() => log.push(name + ' ok'), () => log.push(name + ' rejected'));"
      " if (name === 'first') { kept = new Response('k'); e.respondWith(kept); }"
      " else if (name === 'used') e.respondWith(kept);"
      " else if (name === 'number') e.respondWith(5);"
      " else if (name === 'error') e.respondWith(Response.error());"
      " else if (name === 'rejected') e.respondWith(Promise.reject(1));"
      " else if (name === 'locked') { const s = new Response(new ReadableStream({})); s.body.getReader(); e.respondWith(s); } }");
  uint32_t event = 0;
  for (const char* name : {"first", "used", "number", "error", "rejected", "locked"}) {
    p.context->serviceWorkerGlobal().fetch(fetchOf(++event, std::string("https://example.com/app/") + name));
  }
  p.run();
  EXPECT_EQ(p.eval("log.join()"), "first ok,used rejected,number rejected,error rejected,rejected rejected,locked rejected");
  const auto answers = sentOf<ipc::ServiceFetchAnswer>(p.browser);
  EXPECT_EQ(answers.size(), size_t{6});
  if (answers.size() == 6) {
    EXPECT(answers[0]->result == ipc::ServiceFetchResult::Response);
    for (size_t i = 1; i < 6; ++i) EXPECT(answers[i]->result == ipc::ServiceFetchResult::Error);
  }
}

TEST(fetch_event_body_streams_in_pieces_within_the_window) {
  Fake p = serviceWorkerContext();
  p.eval(
      "self.onfetch = e => { e.respondWith(new Response(new ReadableStream({ start(c) {"
      " for (let i = 0; i < 20; i++) c.enqueue(new Uint8Array(65536).fill(i)); c.close(); } }))); }");
  p.context->serviceWorkerGlobal().fetch(fetchOf(1, "https://example.com/app/big"));
  p.run();
  // Without a piece used, the browser gets as many as the window allows.
  EXPECT_EQ(sentOf<ipc::ServiceFetchData>(p.browser).size(), size_t{ipc::kServiceFetchWindow});
  for (int i = 0; i < 20; ++i) {
    p.context->serviceWorkerGlobal().pieceUsed(1);
    p.run();
  }
  const auto data = sentOf<ipc::ServiceFetchData>(p.browser);
  EXPECT_EQ(data.size(), size_t{20});
  size_t total = 0;
  bool sizesAreFine = true;
  for (const auto* d : data) {
    const auto text = d->data.take(ipc::kMaxServiceFetchPiece);
    sizesAreFine = sizesAreFine && text && text->size() == 65536;
    total += text ? text->size() : 0;
  }
  EXPECT(sizesAreFine);
  EXPECT_EQ(total, size_t{20 * 65536});
  std::string expected = "answer";
  for (int i = 0; i < 20; ++i) expected += ",data";
  EXPECT_EQ(answerKinds(p.browser), expected + ",end,done");
  EXPECT(sentOf<ipc::ServiceFetchEnd>(p.browser).size() == 1 && sentOf<ipc::ServiceFetchEnd>(p.browser)[0]->isOk);
}

TEST(fetch_event_small_chunks_that_are_queued_together_go_out_as_one_piece) {
  Fake p = serviceWorkerContext();
  p.eval(
      "self.onfetch = e => { e.respondWith(new Response(new ReadableStream({ start(c) {"
      " c.enqueue(new Uint8Array([1, 2, 3])); c.enqueue(new Uint8Array([4, 5])); c.close(); } }))); }");
  p.context->serviceWorkerGlobal().fetch(fetchOf(1, "https://example.com/app/small"));
  p.run();
  EXPECT_EQ(answerKinds(p.browser), "answer,data,end,done");
  const auto data = sentOf<ipc::ServiceFetchData>(p.browser);
  if (data.size() == 1) {
    const auto text = data[0]->data.take(ipc::kMaxServiceFetchPiece);
    EXPECT(text.has_value());
    if (text) EXPECT_EQ(*text, std::string("\x01\x02\x03\x04\x05", 5));
  }
}

TEST(fetch_event_body_with_a_chunk_that_is_no_bytes_ends_with_an_error) {
  Fake p = serviceWorkerContext();
  p.eval("self.onfetch = e => { e.respondWith(new Response(new ReadableStream({ start(c) { c.enqueue('text'); } }))); }");
  p.context->serviceWorkerGlobal().fetch(fetchOf(1, "https://example.com/app/text"));
  p.run();
  EXPECT_EQ(answerKinds(p.browser), "answer,end,done");
  const auto ends = sentOf<ipc::ServiceFetchEnd>(p.browser);
  if (ends.size() == 1) { EXPECT(!ends[0]->isOk); }
  const auto done = sentOf<ipc::ServiceWorkerEventDone>(p.browser);
  if (done.size() == 1) { EXPECT(!done[0]->isOk); }
}

TEST(fetch_event_body_that_breaks_off_in_the_middle_ends_with_an_error) {
  Fake p = serviceWorkerContext();
  p.eval(
      "self.onfetch = e => { e.respondWith(new Response(new ReadableStream({ start(c) {"
      " c.enqueue(new Uint8Array(3)); c.error(new Error('broken')); } }))); }");
  p.context->serviceWorkerGlobal().fetch(fetchOf(1, "https://example.com/app/broken"));
  p.run();
  // What was read but not yet sent is dropped, and the body ends as a failure.
  EXPECT_EQ(answerKinds(p.browser), "answer,end,done");
  const auto ends = sentOf<ipc::ServiceFetchEnd>(p.browser);
  if (ends.size() == 1) { EXPECT(!ends[0]->isOk); }
  const auto done = sentOf<ipc::ServiceWorkerEventDone>(p.browser);
  if (done.size() == 1) { EXPECT(!done[0]->isOk); }
}

TEST(fetch_event_stop_ends_the_event_and_a_late_answer_is_dropped) {
  Fake p = serviceWorkerContext();
  p.eval(
      "globalThis.resolveIt = null; globalThis.aborted = 'no'; self.onfetch = e => {"
      " e.request.signal.addEventListener('abort', () => { aborted = 'yes'; });"
      " e.respondWith(new Promise(r => { resolveIt = r; })); }");
  p.context->serviceWorkerGlobal().fetch(fetchOf(1, "https://example.com/app/slow"));
  p.run();
  // Nothing is over while the promise of respondWith() is pending.
  EXPECT_EQ(answerKinds(p.browser), "");
  p.context->serviceWorkerGlobal().stopFetch(1);
  p.run();
  EXPECT_EQ(answerKinds(p.browser), "done");
  EXPECT(sentOf<ipc::ServiceWorkerEventDone>(p.browser).size() == 1 && sentOf<ipc::ServiceWorkerEventDone>(p.browser)[0]->isOk);
  EXPECT_EQ(p.eval("aborted"), "yes");
  // What comes late is not sent, and nothing that the browser says about the stopped fetch matters.
  p.eval("resolveIt(new Response('late'))");
  p.run();
  p.context->serviceWorkerGlobal().pieceUsed(1);
  p.context->serviceWorkerGlobal().stopFetch(1);
  p.run();
  EXPECT_EQ(answerKinds(p.browser), "done");
}

TEST(fetch_event_stop_during_a_stream_cancels_the_body) {
  Fake p = serviceWorkerContext();
  p.eval(
      "globalThis.cancelled = 'no'; self.onfetch = e => { e.respondWith(new Response(new ReadableStream({"
      " start(c) { c.enqueue(new Uint8Array(10)); }, cancel() { cancelled = 'yes'; } }))); }");
  p.context->serviceWorkerGlobal().fetch(fetchOf(1, "https://example.com/app/endless"));
  p.run();
  // The body never ends, so there is no end and no done yet.
  EXPECT_EQ(answerKinds(p.browser), "answer,data");
  p.context->serviceWorkerGlobal().stopFetch(1);
  p.run();
  EXPECT_EQ(answerKinds(p.browser), "answer,data,done");
  EXPECT_EQ(p.eval("cancelled"), "yes");
  p.context->serviceWorkerGlobal().pieceUsed(1);
  p.run();
  EXPECT_EQ(answerKinds(p.browser), "answer,data,done");
}

TEST(fetch_event_request_has_its_body_and_what_the_browser_says_of_it) {
  ipc::ServiceFetchHead head;
  head.method = "POST";
  head.mode = ipc::ServiceFetchMode::Navigate;
  head.redirect = ipc::RedirectMode::Manual;
  head.credentials = ipc::Credentials::Include;
  head.cacheMode = ipc::CacheMode::Bypass;
  head.referrerPolicy = url::ReferrerPolicy::NoReferrer;
  head.isReload = true;
  head.headers = {{"content-type", "text/plain"}, {"x-a", "1"}};
  Fake p = serviceWorkerContext();
  p.eval(
      "globalThis.info = ''; globalThis.body = ''; globalThis.immutable = ''; self.onfetch = e => { const r = e.request;"
      " info = [r.method, r.mode, r.redirect, r.credentials, r.cache, r.referrerPolicy, r.isReloadNavigation, r.isHistoryNavigation,"
      " r.keepalive, r.headers.get('x-a'), r.headers.get('content-type')].join('|');"
      " try { r.headers.set('a', 'b'); } catch (x) { immutable = x.name; }"
      " r.text().then(t => { body = t; }); e.respondWith(new Response(null)); };");
  ipc::ServiceWorkerFetch event = fetchOf(1, "https://example.com/app/form", head);
  event.body.push_back(*ipc::RequestBody::of(Content(std::string("hello body"))));
  p.context->serviceWorkerGlobal().fetch(std::move(event));
  p.run();
  EXPECT_EQ(p.eval("info"), "POST|navigate|manual|include|reload|no-referrer|true|false|false|1|text/plain");
  EXPECT_EQ(p.eval("body"), "hello body");
  EXPECT_EQ(p.eval("immutable"), "TypeError");
}

TEST(wait_until_counts_the_pending_promise_until_a_job_after_its_reactions) {
  // The handler waits for a promise, and the script calls waitUntil() again in a reaction of that promise: in the same
  // reaction it is still counted, but in a microtask queued by the reaction it is over.
  const auto outcome = [](const std::string& body) {
    Fake p = serviceWorkerContext();
    p.eval("globalThis.out = []; globalThis.resolveLater = null; self.onfetch = e => {"
           "  const w = new Promise(r => { resolveLater = r; }); e.waitUntil(w);"
           "  w.then(() => { " + body + " }); e.respondWith(new Response(null)); };");
    p.context->serviceWorkerGlobal().fetch(fetchOf(1, "https://example.com/app/x"));
    p.run();
    p.eval("resolveLater()");
    p.run();
    return p.eval("out.join()");
  };
  const std::string attempt = "try { e.waitUntil(Promise.resolve()); out.push('ok'); } catch (x) { out.push(x.name); }";
  EXPECT_EQ(outcome(attempt), "ok");
  EXPECT_EQ(outcome("Promise.resolve().then(() => { " + attempt + " })"), "InvalidStateError");
}

TEST(fetch_event_request_names_the_policy_in_force_when_the_page_set_none) {
  ipc::ServiceFetchHead head;  // the default policy
  Fake p = serviceWorkerContext();
  p.eval("globalThis.policy = '-'; self.onfetch = e => { policy = e.request.referrerPolicy; e.respondWith(new Response(null)); };");
  p.context->serviceWorkerGlobal().fetch(fetchOf(1, "https://example.com/app/x", head));
  p.run();
  EXPECT_EQ(p.eval("policy"), "strict-origin-when-cross-origin");
}

TEST(fetch_event_navigation_requests_turn_into_same_origin_with_options_and_fetch_as_one) {
  ipc::ServiceFetchHead head;
  head.mode = ipc::ServiceFetchMode::Navigate;
  head.redirect = ipc::RedirectMode::Manual;
  head.credentials = ipc::Credentials::Include;
  Fake p = serviceWorkerContext();
  p.eval(
      "globalThis.modes = ''; self.onfetch = e => { const r = e.request;"
      " modes = [r.mode, new Request(r).mode, new Request(r, {}).mode, new Request(r, {headers: {}}).mode, new Request(r).destination,"
      " (() => { try { new Request('https://example.com/x', {mode: 'navigate'}); return 'no'; } catch (x) { return x.name; } })()].join('|');"
      " e.respondWith(fetch(r)); };");
  p.context->serviceWorkerGlobal().fetch(fetchOf(1, "https://example.com/app/page", head));
  p.run();
  EXPECT_EQ(p.eval("modes"), "navigate|navigate|navigate|same-origin||TypeError");
  // The request that the worker makes for it goes out as its own kind of request.
  EXPECT(!p.requests.empty());
  if (!p.requests.empty()) {
    EXPECT(p.requests.back().mode == FetchRequest::Mode::SameOrigin);
    EXPECT(p.requests.back().redirect == FetchRequest::Redirect::Manual);
    EXPECT(p.requests.back().credentials == FetchRequest::Credentials::Include);
  }
  EXPECT_EQ(answerKinds(p.browser), "answer,end,done");
}

TEST(fetch_event_misbehaviour_of_the_browser_is_answered_with_an_error) {
  Fake p = serviceWorkerContext();
  p.eval("globalThis.ran = 0; self.onfetch = () => { ran++; };");
  ipc::ServiceWorkerFetch broken{.event = 3, .url = "https://example.com/app/x", .head = ipc::Bytes::of("x")};
  p.context->serviceWorkerGlobal().fetch(std::move(broken));
  p.run();
  EXPECT_EQ(p.eval("ran"), "0");
  EXPECT_EQ(answerKinds(p.browser), "answer,done");
  const auto answers = sentOf<ipc::ServiceFetchAnswer>(p.browser);
  if (answers.size() == 1) { EXPECT(answers[0]->result == ipc::ServiceFetchResult::Error); }
  // An event that is numbered twice is started once.
  p.browser.sent.clear();
  p.eval("globalThis.ran = 0; self.onfetch = e => { ran++; e.respondWith(new Promise(() => {})); };");
  p.context->serviceWorkerGlobal().fetch(fetchOf(4, "https://example.com/app/y"));
  p.context->serviceWorkerGlobal().fetch(fetchOf(4, "https://example.com/app/y"));
  p.run();
  EXPECT_EQ(p.eval("ran"), "1");
  EXPECT_EQ(answerKinds(p.browser), "");
  // A respondWith() after the event has been over throws.
  EXPECT_EQ(p.eval("(() => { try { new FetchEvent('fetch', {request: new Request('https://example.com/')}).respondWith(1); return 'no'; }"
                   " catch (e) { return e.name; } })()"),
            "InvalidStateError");
}

TEST(fetch_event_with_a_handler_that_throws_still_goes_to_the_network) {
  Fake p = serviceWorkerContext();
  p.eval("self.onfetch = () => { throw new Error('handler failed'); };");
  p.context->serviceWorkerGlobal().fetch(fetchOf(1, "https://example.com/app/x"));
  p.run();
  EXPECT_EQ(answerKinds(p.browser), "answer,done");
  const auto answers = sentOf<ipc::ServiceFetchAnswer>(p.browser);
  if (answers.size() == 1) { EXPECT(answers[0]->result == ipc::ServiceFetchResult::Network); }
}

TEST(service_worker_says_whether_it_listens_for_fetch) {
  Fake p = serviceWorkerContext();
  WorkerSetup setup;
  setup.source = "self.onfetch = () => {};";
  setup.url = *url::Url::parse("https://example.com/app/sw.js");
  runWorker(*p.context, setup);
  p.run();
  const auto ready = sentOf<ipc::ServiceWorkerReady>(p.browser);
  EXPECT_EQ(ready.size(), size_t{1});
  if (ready.size() == 1) { EXPECT(ready[0]->hasFetch); }

  Fake quiet = serviceWorkerContext();
  WorkerSetup other;
  other.source = "self.addEventListener('install', () => {});";
  other.url = *url::Url::parse("https://example.com/app/sw.js");
  runWorker(*quiet.context, other);
  quiet.run();
  const auto quietReady = sentOf<ipc::ServiceWorkerReady>(quiet.browser);
  EXPECT_EQ(quietReady.size(), size_t{1});
  if (quietReady.size() == 1) { EXPECT(!quietReady[0]->hasFetch); }
}

TEST(fetch_event_opaque_responses_hide_what_scripts_see_and_keep_it_for_the_browser) {
  Fake p = serviceWorkerContext();
  p.eval("");
  Fake::Answer image;
  image.body = "secret";
  image.mimeType = "image/png";
  image.headers = {{"x-secret", "1"}};
  image.isOpaque = true;
  p.answers["https://other.example/img.png"] = image;
  p.eval("globalThis.seen = ''; fetch('https://other.example/img.png', {mode: 'no-cors'}).then(r => {"
         " seen = [r.type, r.status, r.url === '', r.headers.get('x-secret'), r.body === null, r.bodyUsed, r.redirected, r.statusText === ''].join('|');"
         " return r.clone().text().then(t => { seen += '|' + JSON.stringify(t) + '|' + r.clone().status + '|' + (r.clone().body === null); }); });");
  p.run();
  EXPECT_EQ(p.eval("seen"), "opaque|0|true||true|false|false|true|\"\"|0|true");
  // Answered as it is, the browser gets the head and the body that the script does not see.
  p.eval("self.onfetch = e => { e.respondWith(fetch('https://other.example/img.png', {mode: 'no-cors'})); }");
  p.context->serviceWorkerGlobal().fetch(fetchOf(1, "https://example.com/app/proxy"));
  p.run();
  EXPECT_EQ(answerKinds(p.browser), "answer,data,end,done");
  const auto answers = sentOf<ipc::ServiceFetchAnswer>(p.browser);
  if (answers.size() == 1) {
    const auto head = answerHead(*answers[0]);
    EXPECT(head.has_value());
    if (head) {
      EXPECT(head->type == ipc::ServiceResponseType::Opaque);
      EXPECT_EQ(head->status, uint16_t{200});
      EXPECT_EQ(head->url, std::string("https://other.example/img.png"));
      EXPECT(std::any_of(head->headers.begin(), head->headers.end(), [](const ipc::HttpHeader& h) { return h.name == "x-secret"; }));
    }
  }
  const auto data = sentOf<ipc::ServiceFetchData>(p.browser);
  if (data.size() == 1) EXPECT_EQ(piecesText(*data[0]), std::string("secret"));
}

TEST(cache_keeps_what_an_opaque_response_hides_for_the_browser) {
  Context::Settings settings;
  settings.isWorker = true;
  settings.isServiceWorker = true;
  Fake p("", {}, std::move(settings), "https://example.com/app/sw.js", true, false, true);
  Fake::Answer image;
  image.body = "secret";
  image.mimeType = "image/png";
  image.headers = {{"x-secret", "1"}};
  image.isOpaque = true;
  p.answers["https://other.example/img.png"] = image;
  p.eval("globalThis.hold = null; globalThis.put = ''; fetch('https://other.example/img.png', {mode: 'no-cors'}).then(r => { hold = r;"
         " return caches.open('x'); }).then(c => c.put('https://other.example/img.png', hold)).then(() => { put = 'ok'; }, e => { put = e.name; });");
  p.run();
  EXPECT_EQ(p.cacheBrowser.waiting.size(), size_t{1});
  p.answerCache({.error = ipc::CacheError::None, .cache = 9});
  EXPECT_EQ(p.cacheBrowser.waiting.size(), size_t{1});
  if (p.cacheBrowser.waiting.size() != 1 || !p.cacheBrowser.waiting[0].isPut || p.cacheBrowser.waiting[0].put.size() != 1) return;
  ipc::CachePut& entry = p.cacheBrowser.waiting[0].put[0];
  const auto headBytes = entry.head.take(ipc::kMaxCacheHead);
  EXPECT(headBytes.has_value());
  if (!headBytes) return;
  const auto cached = ipc::decode<ipc::CachedHead>({reinterpret_cast<const uint8_t*>(headBytes->data()), headBytes->size()});
  EXPECT(cached.has_value());
  if (!cached) return;
  const auto details = decodeCacheDetails(cached->details);
  EXPECT(details.has_value());
  if (!details) return;
  // What the script saw is what the entry says for the page; what was hidden is kept too.
  EXPECT_EQ(details->type, std::string("opaque"));
  EXPECT_EQ(details->status, uint32_t{0});
  EXPECT(details->hidden.isHeld);
  EXPECT_EQ(details->hidden.status, uint32_t{200});
  EXPECT_EQ(details->hidden.url, std::string("https://other.example/img.png"));
  EXPECT(std::any_of(details->hidden.headers.begin(), details->hidden.headers.end(), [](const ipc::CachedHeader& h) { return h.name == "x-secret"; }));
  EXPECT_EQ(entry.body.size(), size_t{1});
  if (entry.body.size() == 1) EXPECT_EQ(entry.body[0].take(ipc::kMaxCacheBody).value_or("<missing>"), std::string("secret"));
  // A match gives the opaque response back, and a worker can answer with it as it was.
  ipc::CacheFound found;
  found.head = std::move(entry.head);
  found.body = std::move(entry.body);
  p.answerCache({.error = ipc::CacheError::None});
  p.run();
  EXPECT_EQ(p.eval("put"), "ok");
  p.eval("self.onfetch = e => { e.respondWith(caches.match(e.request.url).then(r => r || new Response('none'))); }");
  p.context->serviceWorkerGlobal().fetch(fetchOf(1, "https://other.example/img.png"));
  p.run();
  p.answerCache({.error = ipc::CacheError::None}, oneOf(std::move(found)));
  p.run();
  EXPECT_EQ(answerKinds(p.browser), "answer,data,end,done");
  const auto answers = sentOf<ipc::ServiceFetchAnswer>(p.browser);
  if (!answers.empty()) {
    const auto head = answerHead(*answers.back());
    EXPECT(head.has_value());
    if (head) {
      EXPECT(head->type == ipc::ServiceResponseType::Opaque);
      EXPECT_EQ(head->status, uint16_t{200});
      EXPECT(std::any_of(head->headers.begin(), head->headers.end(), [](const ipc::HttpHeader& h) { return h.name == "x-secret"; }));
    }
  }
  const auto data = sentOf<ipc::ServiceFetchData>(p.browser);
  if (!data.empty()) EXPECT_EQ(piecesText(*data.back()), std::string("secret"));
}

TEST(cache_details_of_version_one_are_read_with_nothing_hidden) {
  ipc::Writer w;
  uint8_t version = 1;
  CacheDetails d;
  d.type = "basic";
  d.url = "https://example.test/";
  d.status = 204;
  w(version, d);
  const std::string old(w.bytes.begin(), w.bytes.end());
  const auto back = decodeCacheDetails(old);
  EXPECT(back.has_value());
  if (!back) return;
  EXPECT(!back->hidden.isHeld);
  EXPECT_EQ(back->type, std::string("basic"));
  EXPECT_EQ(back->status, uint32_t{204});
}

TEST(fetch_event_request_copies_keep_destination_and_navigation_flags) {
  ipc::ServiceFetchHead head;
  head.destination = "image";
  head.isReload = true;
  head.isHistory = true;
  Fake p = serviceWorkerContext();
  p.eval("globalThis.flags = ''; self.onfetch = e => { const r = e.request; flags = [r.destination, r.clone().destination,"
         " new Request(r).destination, r.clone().isReloadNavigation, new Request(r).isHistoryNavigation].join('|'); };");
  p.context->serviceWorkerGlobal().fetch(fetchOf(1, "https://example.com/app/img", head));
  p.run();
  EXPECT_EQ(p.eval("flags"), "image|image|image|true|true");
}

TEST(fetch_event_opaqueredirect_has_the_request_url_and_no_location_for_scripts) {
  Fake::Answer redirect;
  redirect.isOpaqueRedirect = true;
  redirect.location = "https://other.example/next";
  Fake p = serviceWorkerContext();
  p.answers["https://other.example/redir#frag"] = redirect;
  p.eval("globalThis.seen = ''; fetch('https://other.example/redir#frag', {redirect: 'manual'}).then(r => {"
         " seen = [r.type, r.url, r.status, r.statusText, r.headers.get('location'), r.redirected].join('|'); });");
  p.run();
  EXPECT_EQ(p.eval("seen"), "opaqueredirect|https://other.example/redir|0|||false");
}

TEST(fetch_event_opaqueredirect_goes_out_with_its_location) {
  Fake::Answer redirect;
  redirect.isOpaqueRedirect = true;
  redirect.location = "https://other.example/next";
  Fake p = serviceWorkerContext();
  p.answers["https://other.example/redir"] = redirect;
  p.eval("self.onfetch = e => { e.respondWith(fetch('https://other.example/redir', {redirect: 'manual'})); };");
  p.context->serviceWorkerGlobal().fetch(fetchOf(1, "https://example.com/app/go"));
  p.run();
  EXPECT_EQ(answerKinds(p.browser), "answer,end,done");
  const auto answers = sentOf<ipc::ServiceFetchAnswer>(p.browser);
  if (answers.size() == 1) {
    const auto head = answerHead(*answers[0]);
    EXPECT(head.has_value());
    if (head) {
      EXPECT(head->type == ipc::ServiceResponseType::OpaqueRedirect);
      EXPECT_EQ(head->location, std::string("https://other.example/next"));
    }
  }
}

TEST(fetch_event_response_redirect_goes_out_as_a_default_response_with_its_location) {
  Fake p = serviceWorkerContext();
  p.eval("self.onfetch = e => { e.respondWith(Response.redirect('https://example.com/next', 302)); };");
  p.context->serviceWorkerGlobal().fetch(fetchOf(1, "https://example.com/app/go"));
  p.run();
  EXPECT_EQ(answerKinds(p.browser), "answer,end,done");
  const auto answers = sentOf<ipc::ServiceFetchAnswer>(p.browser);
  if (answers.size() == 1) {
    const auto head = answerHead(*answers[0]);
    EXPECT(head.has_value());
    if (head) {
      EXPECT(head->type == ipc::ServiceResponseType::Default);
      EXPECT_EQ(head->status, uint16_t{302});
      EXPECT(std::any_of(head->headers.begin(), head->headers.end(),
                         [](const ipc::HttpHeader& h) { return h.name == "location" && h.value == "https://example.com/next"; }));
    }
  }
}

TEST(fetch_event_a_response_cannot_be_cloned_to_a_script_copy_or_a_worker_message) {
  Fake p = serviceWorkerContext();
  EXPECT_EQ(p.eval("try { structuredClone(new Response('x')); 'no' } catch (e) { e.name }"), "DataCloneError");
}

TEST(fetch_event_opaque_clone_goes_to_the_cache_and_to_the_browser_and_both_complete) {
  Context::Settings settings;
  settings.isWorker = true;
  settings.isServiceWorker = true;
  Fake p("", {}, std::move(settings), "https://example.com/app/sw.js", true, false, true);
  Fake::Answer image;
  image.body = "secret";
  image.mimeType = "image/png";
  image.isOpaque = true;
  p.answers["https://other.example/img.png"] = image;
  p.eval("globalThis.put = 'none'; self.onfetch = e => { e.respondWith(fetch('https://other.example/img.png', {mode: 'no-cors'}).then(r => {"
         " const copy = r.clone(); caches.open('x').then(c => c.put('https://other.example/img.png', r)).then(() => { put = 'ok'; },"
         " x => { put = x.name; }); return copy; })); };");
  p.context->serviceWorkerGlobal().fetch(fetchOf(1, "https://example.com/app/img"));
  p.run();
  EXPECT_EQ(p.cacheBrowser.waiting.size(), size_t{1});
  p.answerCache({.error = ipc::CacheError::None, .cache = 9});
  p.run();
  p.answerCache({.error = ipc::CacheError::None});
  p.run();
  EXPECT_EQ(p.eval("put"), "ok");
  EXPECT_EQ(answerKinds(p.browser), "answer,data,end,done");
  const auto answers = sentOf<ipc::ServiceFetchAnswer>(p.browser);
  if (answers.size() == 1) {
    const auto head = answerHead(*answers[0]);
    EXPECT(head.has_value());
    if (head) { EXPECT(head->type == ipc::ServiceResponseType::Opaque); }
  }
  const auto data = sentOf<ipc::ServiceFetchData>(p.browser);
  if (data.size() == 1) EXPECT_EQ(piecesText(*data[0]), std::string("secret"));
}

TEST(fetch_event_stop_before_the_respond_with_promise_settles_drops_its_answer) {
  Fake p = serviceWorkerContext();
  p.eval("globalThis.log = []; self.onfetch = e => { e.handled.then(() => log.push('ok'), () => log.push('rejected'));"
         " e.respondWith(new Promise(r => { globalThis.later = r; })); };");
  p.context->serviceWorkerGlobal().fetch(fetchOf(1, "https://example.com/app/slow"));
  p.run();
  p.context->serviceWorkerGlobal().stopFetch(1);
  p.run();
  EXPECT_EQ(p.eval("log.join()"), "rejected");
  EXPECT_EQ(answerKinds(p.browser), "done");
  p.eval("later(new Response('late'))");
  p.run();
  EXPECT_EQ(answerKinds(p.browser), "done");
  EXPECT_EQ(p.eval("log.join()"), "rejected");
}

TEST(fetch_event_stop_during_the_body_ends_the_event_and_sends_nothing_more) {
  Fake p = serviceWorkerContext();
  p.eval("globalThis.log = []; self.onfetch = e => { e.handled.then(() => log.push('ok'), () => log.push('rejected'));"
         " e.respondWith(new Response(new ReadableStream({ start(c) { globalThis.ctl = c; c.enqueue(new Uint8Array(3)); } }))); };");
  p.context->serviceWorkerGlobal().fetch(fetchOf(1, "https://example.com/app/body"));
  p.run();
  EXPECT_EQ(answerKinds(p.browser), "answer,data");
  p.context->serviceWorkerGlobal().stopFetch(1);
  p.run();
  // The answer was given, so handled stays resolved; the stream is cancelled and the event is over.
  EXPECT_EQ(p.eval("log.join()"), "ok");
  p.eval("try { ctl.enqueue(new Uint8Array(2)); } catch (e) {}");
  p.context->serviceWorkerGlobal().pieceUsed(1);
  p.run();
  EXPECT_EQ(answerKinds(p.browser), "answer,data,done");
}

TEST(fetch_event_stop_after_the_end_does_nothing) {
  Fake p = serviceWorkerContext();
  p.eval("globalThis.log = []; self.onfetch = e => { e.handled.then(() => log.push('ok'), () => log.push('rejected'));"
         " e.respondWith(new Response('x')); };");
  p.context->serviceWorkerGlobal().fetch(fetchOf(1, "https://example.com/app/done"));
  p.run();
  EXPECT_EQ(answerKinds(p.browser), "answer,data,end,done");
  p.context->serviceWorkerGlobal().stopFetch(1);
  p.run();
  EXPECT_EQ(answerKinds(p.browser), "answer,data,end,done");
  EXPECT_EQ(p.eval("log.join()"), "ok");
}

TEST(fetch_event_body_of_32_megabytes_goes_out_in_pieces_quickly) {
  Fake p = serviceWorkerContext();
  p.eval("self.onfetch = e => { e.respondWith(new Response(new ReadableStream({ start(c) {"
         " c.enqueue(new Uint8Array(32 * 1024 * 1024).fill(7)); c.close(); } }))); };");
  p.context->serviceWorkerGlobal().fetch(fetchOf(1, "https://example.com/app/big"));
  p.run();
  for (int i = 0; i < 1000 && answerKinds(p.browser).find("done") == std::string::npos; ++i) {
    p.context->serviceWorkerGlobal().pieceUsed(1);
    p.run();
  }
  EXPECT(answerKinds(p.browser).ends_with("end,done"));
  size_t total = 0;
  size_t pieces = 0;
  for (const auto& m : p.browser.sent) {
    if (const auto* d = std::get_if<ipc::ServiceFetchData>(&m)) {
      const auto text = d->data.take(ipc::kMaxServiceFetchPiece);
      if (text) total += text->size();
      ++pieces;
    }
  }
  EXPECT_EQ(total, size_t{32} * 1024 * 1024);
  EXPECT_EQ(pieces, size_t{512});
}
