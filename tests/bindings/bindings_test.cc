#include <cstdlib>
#include <deque>
#include <map>
#include <set>

#include "bindings/form_util.h"
#include "bindings/messages.h"
#include "bindings/worker.h"
#include "csp/sandbox.h"
#include "bindings/objects.h"
#include "bindings/scripts.h"
#include "html/parser.h"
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

// A page without a layout, with time that only passes when the tests say so.
class Fake final : public Client {
 public:
  struct Answer {
    std::string body, mimeType = "text/javascript";
    int status = 200;
    std::vector<HttpHeader> headers = {};
  };

  explicit Fake(const std::string& html, std::map<std::string, Answer> files = {}, Context::Settings settings = {},
                const std::string& address = "https://example.com/dir/page?q=1#part")
      : answers(std::move(files)) {
    document.url = address;
    context = std::make_unique<Context>(*this, document, *url::Url::parse(document.url), std::move(settings));
    // To find objects that are collected too early.
    if (const char* n = std::getenv("TWB_GC_STRESS")) context->vm().heap().setStress(static_cast<uint32_t>(std::atoi(n)));
    parser = std::make_unique<html::Parser>(document, html::ParserOptions{.scripting = true});
    parser->write(html);
    parser->finish();
    pump();
    run();
  }
  ~Fake() override {
    parser.reset();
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
    tasks.emplace(time + 10, [this, id, a, url, handler] {
      if (!active.contains(id)) return;
      if (a.status == 0) return handler.onEnd("no connection");
      ResponseHead head;
      head.url = url;
      head.status = a.status;
      head.statusText = a.status == 200 ? "OK" : "Not Found";
      head.mimeType = a.mimeType;
      head.headers = a.headers;
      head.headers.push_back({"Content-Type", a.mimeType});
      handler.onStart(head);
      if (!active.contains(id)) return;
      handler.onData({reinterpret_cast<const uint8_t*>(a.body.data()), a.body.size()});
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

TEST(shared_worker_from_data_or_blob_fails_later) {
  Fake p("");
  p.eval("globalThis.errors = 0; const w = new SharedWorker('data:text/javascript,1'); w.onerror = () => errors++");
  // The error comes as a task of its own, so it is there once the page has settled.
  p.run();
  EXPECT_EQ(p.eval("errors"), "1");
  EXPECT_EQ(p.shared.size(), size_t{0});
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

