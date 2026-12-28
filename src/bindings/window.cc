#include <sys/random.h>

#include <algorithm>
#include <cmath>
#include <cstring>

#include "base/log.h"
#include "base/user_agent.h"
#include "base/strings.h"
#include "bindings/glue.h"

namespace twb::bindings {

using namespace js;
using dom::Element;

// ---- Window ----

Value Window_window(Context& c, EventTarget&) { return c.global(); }
Value Window_self(Context& c, EventTarget&) { return c.global(); }
Value Window_frames(Context& c, EventTarget&) { return c.global(); }
Value Window_top(Context& c, EventTarget&) { return c.frame().isClosed() ? Value::null() : c.windowOf(c.frame().top()); }
Value Window_parent(Context& c, EventTarget&) {
  if (c.frame().isClosed()) return Value::null();
  return c.windowOf(c.frame().parent() ? *c.frame().parent() : c.frame());
}
dom::Document* Window_document(Context& c, EventTarget&) { return &c.document(); }
std::string Window_name(Context& c, EventTarget&) { return c.frame().name; }
void Window_set_name(Context& c, EventTarget&, const std::string& value) { c.frame().name = value; }
Location* Window_location(Context& c, EventTarget&) {
  return c.single("location", [&] { return c.make<Location>(Id::Location); });
}
Plain* Window_history(Context& c, EventTarget&) {
  return c.single("history", [&] { return c.make<Plain>(Id::History); });
}
uint32_t Window_length(Context& c, EventTarget&) { return static_cast<uint32_t>(c.frame().children().size()); }
Value Window_opener(Context&, EventTarget&) { return Value::null(); }
Value Window_frameElement(Context& c, EventTarget&) {
  Context* const outer = c.frame().parent() ? c.frame().parent()->context() : nullptr;
  return outer && c.isSameOrigin(*outer) ? toJs(*outer, static_cast<dom::Node*>(c.frame().element())) : Value::null();
}
std::string Window_status(Context&, EventTarget&) { return ""; }
void Window_set_status(Context&, EventTarget&, const std::string&) {}
bool Window_closed(Context& c, EventTarget&) { return c.frame().isClosed(); }
// Only windows that scripts have opened could be closed, and those are on their own.
void Window_close(Context&, EventTarget&) {}
void Window_stop(Context&, EventTarget&) {}
void Window_focus(Context& c, EventTarget&) {
  if (Frame::Owner* o = c.frame().owner) o->focusFrame();
}
void Window_blur(Context&, EventTarget&) {}
Value Window_open(Context& c, EventTarget&, const std::string& url, const std::string& target, const std::string&) {
  const auto u = c.resolve(url);
  if (!u) {
    domError(c, "SyntaxError", "'" + url + "' is no valid URL");
    return {};
  }
  Frame* const f = c.client().openWindow(url.empty() ? "" : u->href(), target);
  return f ? c.windowOf(*f) : Value::null();
}
Plain* Window_navigator(Context& c, EventTarget&) {
  return c.single("navigator", [&] { return c.make<Plain>(Id::Navigator); });
}
Plain* Window_clientInformation(Context& c, EventTarget& self) { return Window_navigator(c, self); }
bool Window_originAgentCluster(Context&, EventTarget&) { return false; }

// Dialogs are the client's to show, or not; a line break is the same in all of them.
std::string lineBreaks(const std::string& s) {
  std::string out;
  for (size_t i = 0; i < s.size(); ++i) {
    if (s[i] != '\r') {
      out += s[i];
    } else {
      out += '\n';
      if (i + 1 < s.size() && s[i + 1] == '\n') ++i;
    }
  }
  return out;
}
void Window_alert(Context& c, EventTarget&, Value message) {
  c.client().ask(DialogKind::Alert, lineBreaks(message.isUndefined() ? "" : text(c, message)), "");
}
bool Window_confirm(Context& c, EventTarget&, const std::string& message) {
  return c.client().ask(DialogKind::Confirm, lineBreaks(message), "").isAccepted;
}
std::optional<std::string> Window_prompt(Context& c, EventTarget&, const std::string& message, const std::string& initial) {
  const DialogAnswer answer = c.client().ask(DialogKind::Prompt, lineBreaks(message), lineBreaks(initial));
  if (!answer.isAccepted) return std::nullopt;
  return lineBreaks(answer.text);
}
void Window_print(Context&, EventTarget&) {}

void Window_postMessage(Context& c, EventTarget&, Value message, Value options, Value list) {
  Context& from = callerOf(c.vm());
  ValueList transfer(c.vm());
  Value target;
  if (readPostOptions(from, options, list, !list.isUndefined(), target, transfer)) postMessage(from, c.frame(), message, target, transfer);
}
Value Window_event(Context& c, EventTarget&) { return c.currentEvent; }

// ---- Timers ----

namespace {
int32_t startTimer(Context& c, Value handler, Value timeout, std::span<const Value> arguments, bool isRepeated) {
  VM& vm = c.vm();
  Context::Timer t;
  if (!isCallable(handler)) {
    if (!c.runsScripts()) return 0;
    TRY(const std::string code, trusted(c, handler, TrustedKind::Script,
                                         (std::string(c.isWorker() ? "WorkerGlobalScope" : "Window") + (isRepeated ? " setInterval" : " setTimeout")).c_str()));
    if (!c.client().allowsEval(code)) return 0;
    handler = vm.string(code);
  }
  TRY(const int32_t delay, toLong(vm, timeout));
  t.callback = handler;
  t.args.assign(arguments.begin(), arguments.end());
  t.delay = std::chrono::milliseconds(std::max(0, delay));
  t.isRepeated = isRepeated;
  return c.setTimer(std::move(t));
}
}  // namespace
int32_t WindowOrWorker_setTimeout(Context& c, EventTarget&, Value handler, Value timeout, std::span<const Value> arguments) {
  return startTimer(c, handler, timeout, arguments, false);
}
int32_t WindowOrWorker_setInterval(Context& c, EventTarget&, Value handler, Value timeout, std::span<const Value> arguments) {
  return startTimer(c, handler, timeout, arguments, true);
}
void WindowOrWorker_clearTimeout(Context& c, EventTarget&, int32_t id) { c.clearTimer(id); }
void WindowOrWorker_clearInterval(Context& c, EventTarget&, int32_t id) { c.clearTimer(id); }
void WindowOrWorker_queueMicrotask(Context& c, EventTarget&, Value callback) {
  c.vm().enqueue({VM::JobKind::Native, c.realm(), callback, {}, {}, {}, [](VM& vm, Args& args) -> Value {
                    Context::of(vm).callback(args[0], {}, {});
                    return {};
                  }});
}
void WindowOrWorker_reportError(Context& c, EventTarget&, Value error) { c.report(error); }
uint32_t AnimationFrames_requestAnimationFrame(Context& c, EventTarget&, Value callback) { return c.requestFrame(callback); }
void AnimationFrames_cancelAnimationFrame(Context& c, EventTarget&, uint32_t id) { c.cancelFrame(id); }
uint32_t Window_requestIdleCallback(Context& c, EventTarget&, Value callback, Value) {
  VM& vm = c.vm();
  Object* deadline = vm.object();
  put(c, deadline, "didTimeout", false);
  put(c, deadline, "timeRemaining", vm.function([](VM&, Args&) -> Value { return 10; }, "timeRemaining", 0));
  Context::Timer t;
  t.callback = callback;
  t.args.push_back(deadline);
  t.delay = std::chrono::milliseconds(1);
  return static_cast<uint32_t>(c.setTimer(std::move(t)));
}
void Window_cancelIdleCallback(Context& c, EventTarget&, uint32_t id) { c.clearTimer(static_cast<int32_t>(id)); }

// ---- Base64 ----

std::string WindowOrWorker_btoa(Context& c, EventTarget&, Value data) {
  VM& vm = c.vm();
  TRY(const String* s, js::toString(vm, data));
  const Chars in = s->chars();
  std::string bytes;
  for (uint32_t i = 0; i < in.size; ++i) {
    if (in[i] > 255) return c.throwDom("InvalidCharacterError", "the text has characters beyond Latin-1");
    bytes += static_cast<char>(in[i]);
  }
  return encodeBase64(bytes);
}

std::string WindowOrWorker_atob(Context& c, EventTarget&, Value data) {
  VM& vm = c.vm();
  TRY(const std::string s, toText(vm, data));
  std::string in;
  for (const char ch : s) {
    if (!dom::isHtmlSpace(ch)) in += ch;
  }
  if (in.size() % 4 == 0) {
    for (int i = 0; i < 2 && in.ends_with('='); ++i) in.pop_back();
  }
  std::string out;
  uint32_t bits = 0;
  int count = 0;
  bool isValid = in.size() % 4 != 1;
  for (const char ch : in) {
    const int digit = ch >= 'A' && ch <= 'Z'   ? ch - 'A'
                      : ch >= 'a' && ch <= 'z' ? ch - 'a' + 26
                      : ch >= '0' && ch <= '9' ? ch - '0' + 52
                      : ch == '+'              ? 62
                      : ch == '/'              ? 63
                                               : -1;
    if (digit < 0) isValid = false;
    bits = bits << 6 | static_cast<uint32_t>(digit & 63);
    count += 6;
    if (count >= 8) {
      count -= 8;
      out += static_cast<char>(bits >> count & 255);
    }
  }
  if (!isValid) return c.throwDom("InvalidCharacterError", "this is not base64");
  return Chars(out.data(), static_cast<uint32_t>(out.size()), false).toUtf8();
}

// ---- What belongs to the window ----

namespace {
Storage* storage(Context& c, const char* name, bool isSession) {
  StorageArea* area = c.client().storage(isSession);
  if (!area) return c.throwDom("SecurityError", "this page may not store anything");
  return c.single(name, [&] { return c.make<Storage>(Id::Storage, *area); });
}
}  // namespace
Storage* Window_localStorage(Context& c, EventTarget&) { return storage(c, "localStorage", false); }
Storage* Window_sessionStorage(Context& c, EventTarget&) { return storage(c, "sessionStorage", true); }
Performance* WindowOrWorker_performance(Context& c, EventTarget&) {
  return c.single("performance", [&] { return c.make<Performance>(Id::Performance); });
}
Plain* WindowOrWorker_crypto(Context& c, EventTarget&) {
  return c.single("crypto", [&] { return c.make<Plain>(Id::Crypto); });
}
std::string WindowOrWorker_origin(Context& c, EventTarget&) { return c.origin(); }
bool isSecureContext(Context& c) {
  if (!c.isWorker()) {
    if (const std::optional<bool> secure = c.client().secureContext()) return *secure;
  }
  // A worker may come from a blob: or data: URL, which says nothing by itself.
  const auto own = c.isWorker() ? url::Url::parse(c.origin()) : std::optional(c.url());
  if (!own) return false;
  const std::string host = own->host();
  return own->scheme() == "https" || host == "localhost" || host.ends_with(".localhost") || host == "[::1]" ||
         (host.starts_with("127.") && host.find_first_not_of("0123456789.") == std::string::npos);
}
bool WindowOrWorker_isSecureContext(Context& c, EventTarget&) { return isSecureContext(c); }
bool WindowOrWorker_crossOriginIsolated(Context&, EventTarget&) { return false; }
Plain* Window_screen(Context& c, EventTarget&) {
  return c.single("screen", [&] { return c.make<Plain>(Id::Screen); });
}

double Window_innerWidth(Context& c, EventTarget&) { return std::round(c.client().viewport().width); }
double Window_innerHeight(Context& c, EventTarget&) { return std::round(c.client().viewport().height); }
double Window_outerWidth(Context& c, EventTarget& self) { return Window_innerWidth(c, self); }
double Window_outerHeight(Context& c, EventTarget& self) { return Window_innerHeight(c, self); }
double Window_scrollX(Context& c, EventTarget&) { return static_cast<double>(c.client().scrollPosition().first); }
double Window_scrollY(Context& c, EventTarget&) { return static_cast<double>(c.client().scrollPosition().second); }
double Window_pageXOffset(Context& c, EventTarget& self) { return Window_scrollX(c, self); }
double Window_pageYOffset(Context& c, EventTarget& self) { return Window_scrollY(c, self); }
double Window_screenX(Context&, EventTarget&) { return 0; }
double Window_screenY(Context&, EventTarget&) { return 0; }
double Window_devicePixelRatio(Context& c, EventTarget&) { return static_cast<double>(c.client().viewport().scale); }

// Of the page, or of an element.
void scroll(Context& c, const dom::Element* e, Value x, Value y, bool isRelative) {
  VM& vm = c.vm();
  const auto [oldX, oldY] = e ? c.client().scrollPosition(*e) : c.client().scrollPosition();
  double to[] = {isRelative ? 0.0 : static_cast<double>(oldX), isRelative ? 0.0 : static_cast<double>(oldY)};
  const Value given[] = {x.isObject() ? member(vm, x, "left") : x, x.isObject() ? member(vm, x, "top") : y};
  for (size_t i = 0; i < 2 && !vm.hasException(); ++i) {
    if (!given[i].isUndefined()) to[i] = toDouble(vm, given[i]);
    if (!std::isfinite(to[i])) to[i] = 0;
  }
  if (vm.hasException()) return;
  if (isRelative) {
    to[0] += static_cast<double>(oldX);
    to[1] += static_cast<double>(oldY);
  }
  constexpr double kFar = 1e7;
  const auto toX = static_cast<float>(std::clamp(to[0], -kFar, kFar)), toY = static_cast<float>(std::clamp(to[1], -kFar, kFar));
  e ? c.client().scrollTo(*e, toX, toY) : c.client().scrollTo(toX, toY);
}
void Window_scroll(Context& c, EventTarget&, Value x, Value y) { scroll(c, nullptr, x, y, false); }
void Window_scrollTo(Context& c, EventTarget&, Value x, Value y) { scroll(c, nullptr, x, y, false); }
void Window_scrollBy(Context& c, EventTarget&, Value x, Value y) { scroll(c, nullptr, x, y, true); }

// ---- Location ----

namespace {
// The page of the script that asks may be another than the one that goes.
bool mayGo(Context& c) {
  if (mayNavigate(callerOf(c.vm()), c.frame())) return true;
  return domError(c, "SecurityError", "this page may not send the window elsewhere"), false;
}
void go(Context& c, const std::string& url, bool replace) {
  const auto u = callerOf(c.vm()).resolve(url);
  if (!u) return domError(c, "SyntaxError", "'" + url + "' is no valid URL");
  if (mayGo(c)) c.client().navigate(u->href(), replace);
}
}  // namespace
std::string Location_href(Context& c, Location&) { return c.url().href(); }
void Location_set_href(Context& c, Location&, const std::string& value) { go(c, value, false); }
std::string Location_origin(Context& c, Location&) { return c.url().origin(); }
#define TWB_LOCATION_PART(name, part)                                                                \
  std::string Location_##name(Context& c, Location&) { return urlPart(c.url(), UrlPart::part); }     \
  void Location_set_##name(Context& c, Location&, const std::string& value) {                        \
    if (!mayGo(c)) return;                                                                           \
    url::Url u = c.url();                                                                            \
    setUrlPart(u, UrlPart::part, value);                                                             \
    if (UrlPart::part != UrlPart::Hash) return c.client().navigate(u.href(), false);                 \
    if (u.fragment().value_or("") == c.url().fragment().value_or("")) return;                        \
    /* An empty one stays there, as without any this would load the page again. */                   \
    c.client().navigate(u.href(false) + "#" + u.fragment().value_or(""), false);                     \
  }
TWB_LOCATION_PART(protocol, Protocol)
TWB_LOCATION_PART(host, Host)
TWB_LOCATION_PART(hostname, Hostname)
TWB_LOCATION_PART(port, Port)
TWB_LOCATION_PART(pathname, Pathname)
TWB_LOCATION_PART(search, Search)
TWB_LOCATION_PART(hash, Hash)
#undef TWB_LOCATION_PART
void Location_assign(Context& c, Location&, const std::string& url) { go(c, url, false); }
void Location_replace(Context& c, Location&, const std::string& url) { go(c, url, true); }
void Location_reload(Context& c, Location&) {
  if (mayGo(c)) c.client().reload();
}

// ---- History ----

uint32_t History_length(Context& c, Plain&) { return c.client().historyLength(); }
std::string History_scrollRestoration(Context&, Plain&) { return "auto"; }
void History_set_scrollRestoration(Context&, Plain&, const std::string&) {}
Value History_state(Context& c, Plain&) {
  Array* kept = c.single("historyState", [&] {
    const Value v = c.historyState.empty() ? Value::null() : parseClone(c, c.historyState);
    return c.vm().arrayFrom({v});
  });
  return kept->elements()[0];
}
void History_go(Context& c, Plain&, int32_t delta) {
  if (delta == 0) return c.client().reload();
  c.client().go(delta);
}
void History_back(Context& c, Plain&) { c.client().go(-1); }
void History_forward(Context& c, Plain&) { c.client().go(1); }
namespace {
void changeState(Context& c, Value data, const std::optional<std::string>& url, bool replace) {
  std::string state = data.isNull() ? "" : serializeClone(c, data);
  if (c.vm().hasException()) return;
  constexpr size_t kMax = 1u << 20;  // as much as the browser process keeps
  if (state.size() > kMax) return domError(c, "DataCloneError", "the state is too large");
  const auto u = url ? c.resolve(*url) : std::optional(c.url());
  if (!u || u->origin() != c.url().origin() || u->scheme() != c.url().scheme() || u->username() != c.url().username() ||
      u->password() != c.url().password() || (!u->isHttp() && u->href(false) != c.url().href(false))) {
    return domError(c, "SecurityError", "the page cannot have the address '" + url.value_or("") + "'");
  }
  c.setState(std::move(state));
  c.setUrl(*u);
  c.client().setUrl(u->href(), replace);
}
}  // namespace
void History_pushState(Context& c, Plain&, Value data, const std::string&, const std::optional<std::string>& url) { changeState(c, data, url, false); }
void History_replaceState(Context& c, Plain&, Value data, const std::string&, const std::optional<std::string>& url) { changeState(c, data, url, true); }

// ---- Navigator and Screen ----

// As the network process says it.
std::string NavigatorBase_userAgent(Context&, Plain&) { return kUserAgent; }
std::string NavigatorBase_appCodeName(Context&, Plain&) { return "Mozilla"; }
std::string NavigatorBase_appName(Context&, Plain&) { return "Netscape"; }
std::string NavigatorBase_appVersion(Context&, Plain&) { return "5.0 (X11)"; }  // as Firefox has it
std::string NavigatorBase_platform(Context&, Plain&) { return kPlatform; }
std::string NavigatorBase_product(Context&, Plain&) { return "Gecko"; }
std::string Navigator_productSub(Context&, Plain&) { return "20100101"; }
std::string Navigator_oscpu(Context&, Plain&) { return kPlatform; }
std::string Navigator_vendor(Context&, Plain&) { return ""; }
std::string NavigatorBase_language(Context&, Plain&) { return "en-US"; }
Value NavigatorBase_languages(Context& c, Plain&) {
  return c.single("languages", [&] {
    Array* a = toArray(c, {"en-US", "en"});
    setIntegrity(c.vm(), a, true);
    return a;
  });
}
bool NavigatorBase_onLine(Context&, Plain&) { return true; }
bool Navigator_cookieEnabled(Context&, Plain&) { return true; }
// The same for everybody, as it would only help to recognise the user.
uint32_t NavigatorBase_hardwareConcurrency(Context&, Plain&) { return 4; }
uint32_t Navigator_maxTouchPoints(Context&, Plain&) { return 0; }
bool Navigator_webdriver(Context&, Plain&) { return false; }
bool Navigator_pdfViewerEnabled(Context&, Plain&) { return false; }
bool Navigator_javaEnabled(Context&, Plain&) { return false; }

int32_t Screen_width(Context& c, Plain&) { return static_cast<int32_t>(c.client().viewport().width); }
int32_t Screen_height(Context& c, Plain&) { return static_cast<int32_t>(c.client().viewport().height); }
int32_t Screen_availWidth(Context& c, Plain& self) { return Screen_width(c, self); }
int32_t Screen_availHeight(Context& c, Plain& self) { return Screen_height(c, self); }
uint32_t Screen_colorDepth(Context&, Plain&) { return 24; }
uint32_t Screen_pixelDepth(Context&, Plain&) { return 24; }

// ---- Storage ----

namespace {
std::u16string wide(VM& vm, Value v) {
  TRY(const String* s, js::toString(vm, v));
  return s->toU16();
}
Value fromWide(Context& c, const std::u16string& s) { return c.vm().string(Chars(std::u16string_view(s))); }
void setItem(Context& c, Storage& s, const std::u16string& key, Value value) {
  const std::u16string v = wide(c.vm(), value);
  if (c.vm().hasException()) return;
  if (!s.area.set(key, v)) domError(c, "QuotaExceededError", "there is no space left for this page");
}
}  // namespace
Value Storage::named(Context& c, String* name) {
  const auto& items = area.items();
  const auto it = items.find(name->toU16());
  return it == items.end() ? Value::empty() : fromWide(c, it->second);
}
void Storage::setNamed(Context& c, String* name, Value v) { setItem(c, *this, name->toU16(), v); }
void Storage::removeNamed(Context&, String* name) { area.remove(name->toU16()); }
void Storage::names(Context& c, ValueList& out) {
  for (const auto& [key, value] : area.items()) out.push(fromWide(c, key));
}
uint32_t Storage_length(Context&, Storage& self) { return static_cast<uint32_t>(self.area.items().size()); }
Value Storage_key(Context& c, Storage& self, uint32_t index) {
  const auto& items = self.area.items();
  return index < items.size() ? fromWide(c, std::next(items.begin(), index)->first) : Value::null();
}
Value Storage_getItem(Context& c, Storage& self, Value key) {
  const std::u16string k = wide(c.vm(), key);
  if (c.vm().hasException()) return {};
  const auto it = self.area.items().find(k);
  return it == self.area.items().end() ? Value::null() : fromWide(c, it->second);
}
void Storage_setItem(Context& c, Storage& self, Value key, Value value) {
  const std::u16string k = wide(c.vm(), key);
  if (!c.vm().hasException()) setItem(c, self, k, value);
}
void Storage_removeItem(Context& c, Storage& self, Value key) {
  const std::u16string k = wide(c.vm(), key);
  if (!c.vm().hasException()) self.area.remove(k);
}
void Storage_clear(Context&, Storage& self) { self.area.clear(); }

// ---- Performance ----

namespace {
Object* markObject(Context& c, const Context::Mark& m) {
  Object* o = c.vm().object();
  put(c, o, "name", c.vm().string(m.name));
  put(c, o, "entryType", c.vm().string(Chars(m.isMeasure ? "measure" : "mark")));
  put(c, o, "startTime", Value::number(m.start));
  put(c, o, "duration", Value::number(m.duration));
  put(c, o, "detail", Value::null());
  return o;
}
template <typename Wanted>
Array* marksWhere(Context& c, Wanted wanted) {
  std::vector<const Context::Mark*> found;
  for (const Context::Mark& m : c.marks) {
    if (wanted(m)) found.push_back(&m);
  }
  std::stable_sort(found.begin(), found.end(), [](const auto* a, const auto* b) { return a->start < b->start; });
  Array* out = c.vm().array();
  for (const Context::Mark* m : found) out->push(markObject(c, *m));
  return out;
}
Value addMark(Context& c, Context::Mark m) {
  constexpr size_t kMax = 100000;
  Object* o = markObject(c, m);
  if (c.marks.size() < kMax) c.marks.push_back(std::move(m));
  return o;
}
// The time of a mark with this name, or the number itself.
double timeOf(Context& c, Value v, double other) {
  if (v.isUndefined()) return other;
  if (v.isNumber()) return v.asNumber();
  const std::string name = toText(c.vm(), v);
  if (c.vm().hasException()) return 0;
  for (auto it = c.marks.rbegin(); it != c.marks.rend(); ++it) {
    if (!it->isMeasure && it->name == name) return it->start;
  }
  if (name == "navigationStart") return 0;
  domError(c, "SyntaxError", "there is no mark '" + name + "'");
  return 0;
}
void clearMarks(Context& c, const std::optional<std::string>& name, bool areMeasures) {
  std::erase_if(c.marks, [&](const Context::Mark& m) { return m.isMeasure == areMeasures && (!name || m.name == *name); });
}
}  // namespace
double Performance_now(Context& c, Performance&) { return c.now(); }
double Performance_timeOrigin(Context& c, Performance&) { return c.timeOrigin; }
Value Performance_getEntries(Context& c, Performance&) {
  return marksWhere(c, [](const auto&) { return true; });
}
Value Performance_getEntriesByType(Context& c, Performance&, const std::string& type) {
  return marksWhere(c, [&](const auto& m) { return type == (m.isMeasure ? "measure" : "mark"); });
}
Value Performance_getEntriesByName(Context& c, Performance&, const std::string& name, const std::optional<std::string>& type) {
  return marksWhere(c, [&](const auto& m) { return m.name == name && (!type || *type == (m.isMeasure ? "measure" : "mark")); });
}
Value Performance_mark(Context& c, Performance&, const std::string& name, Value options) {
  VM& vm = c.vm();
  TRY(const Value start, member(vm, options, "startTime"));
  TRY(const double at, start.isUndefined() ? c.now() : toFinite(vm, start));
  return addMark(c, {name, at, 0, false});
}
Value Performance_measure(Context& c, Performance&, const std::string& name, Value start, Value end) {
  VM& vm = c.vm();
  Value duration;
  if (start.isObject()) {
    const Value options = start;
    TRY(start, member(vm, options, "start"));
    TRY(end, member(vm, options, "end"));
    TRY(duration, member(vm, options, "duration"));
  }
  TRY(double from, timeOf(c, start, 0));
  TRY(double to, timeOf(c, end, c.now()));
  if (!duration.isUndefined()) {
    TRY(const double d, toFinite(vm, duration));
    (end.isUndefined() ? to : from) = end.isUndefined() ? from + d : to - d;
  }
  return addMark(c, {name, from, to - from, true});
}
void Performance_clearMarks(Context& c, Performance&, const std::optional<std::string>& name) { clearMarks(c, name, false); }
void Performance_clearMeasures(Context& c, Performance&, const std::optional<std::string>& name) { clearMarks(c, name, true); }
Value Performance_toJSON(Context& c, Performance&) {
  Object* o = c.vm().object();
  put(c, o, "timeOrigin", Value::number(c.timeOrigin));
  return o;
}

// ---- Crypto ----

void fillRandom(std::span<uint8_t> out) {
  for (size_t at = 0; at < out.size();) {
    const ssize_t n = ::getrandom(out.data() + at, out.size() - at, 0);
    if (n < 0 && errno == EINTR) continue;
    TWB_CHECK(n > 0);
    at += static_cast<size_t>(n);
  }
}
std::string randomUuid() {
  uint8_t b[16];
  fillRandom(b);
  b[6] = static_cast<uint8_t>((b[6] & 15) | 0x40);
  b[8] = static_cast<uint8_t>((b[8] & 63) | 0x80);
  std::string out;
  for (size_t i = 0; i < 16; ++i) {
    if (i == 4 || i == 6 || i == 8 || i == 10) out += '-';
    out += {"0123456789abcdef"[b[i] >> 4], "0123456789abcdef"[b[i] & 15]};
  }
  return out;
}
Value Crypto_getRandomValues(Context& c, Plain&, Value array) {
  const auto* t = as<TypedArray>(array);
  if (!t || t->type == ElementType::Float16 || t->type == ElementType::Float32 || t->type == ElementType::Float64) {
    return c.throwDom("TypeMismatchError", "this is no array of whole numbers");
  }
  std::span<uint8_t> bytes;
  bytesOf(array, bytes);
  if (bytes.size() > 65536) return c.throwDom("QuotaExceededError", "at most 65536 bytes can be had at once");
  fillRandom(bytes);
  return array;
}
std::string Crypto_randomUUID(Context&, Plain&) { return randomUuid(); }

}  // namespace twb::bindings
