#include <cstdlib>
#include <map>
#include <set>

#include "bindings/form_util.h"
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

  explicit Fake(const std::string& html, std::map<std::string, Answer> files = {}) : answers(std::move(files)) {
    document.url = "https://example.com/dir/page?q=1#part";
    context = std::make_unique<Context>(*this, document, *url::Url::parse(document.url));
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
  void cancelFetch(uint32_t id) override { active.erase(id); }
  void runAfter(std::chrono::milliseconds delay, std::function<void()> task) override { tasks.emplace(time + delay.count(), std::move(task)); }
  void console(const std::string& level, const std::string& text) override {
    if (!out.empty()) out += '\n';
    out += level == "log" ? text : level + ": " + text;
  }
  void documentChanged() override { ++changes; }
  void scheduleFrame() override {
    tasks.emplace(time, [this] { context->runFrameCallbacks(); });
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
  void scrollIntoView(const dom::Element&) override {}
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
  void openWindow(const std::string& to) override { console("open", to); }
  void setUrl(const std::string& to, bool replace) override { console(replace ? "replaced" : "pushed", to); }
  std::string cookies() override { return cookie; }
  void setCookie(const std::string& c) override { cookie = c; }
  StorageArea* storage(bool isSession) override { return isSession ? &session : &local; }

  dom::Document document;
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
            "error: Uncaught TypeError: the module 'https://example.com/dir/no.js' could not be loaded: 'text/plain' is not the type of a module");
}

TEST(forms) {
  const char* const kForm = "<form id=f><input id=n name=n required><input type=checkbox name=c id=c checked value=yes><select id=s name=s><option>1<option value=two selected>2</select>"
                            "<button id=b>Go</button></form>";
  EXPECT_EQ(result("f.elements.length + f.n.name + f.s.value + s.selectedIndex + s.options[0].text + c.checked", kForm), "4ntwo11true");
  EXPECT_EQ(result("n.addEventListener('invalid', () => console.log('invalid')); f.onsubmit = () => console.log('no'); b.click()", kForm), "invalid");
  EXPECT_EQ(result("n.value = 'x'; f.onsubmit = e => console.log(e.submitter.id, new URLSearchParams(new FormData(f)) + ''); b.click()", kForm), "b n=x&c=yes&s=two\nsubmit: f");
  EXPECT_EQ(result("n.value = 'x'; f.onsubmit = e => e.preventDefault(); b.click()", kForm), "");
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
  EXPECT_EQ(page.requests[0].body, "a=b");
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
