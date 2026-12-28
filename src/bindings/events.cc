#include <algorithm>
#include <cmath>

#include "base/strings.h"
#include "bindings/glue.h"
#include "dom/forms.h"

namespace twb::bindings {

using namespace js;

namespace {

struct FieldSpec {
  Id id;
  const char* name;
  enum Kind : uint8_t { Null, Any, Number, Finite, Integer, False, Text, Enforce, Array } kind;
};
// What a constructor takes from its dictionary, and what is there otherwise.
constexpr FieldSpec kFields[] = {
    {Id::CustomEvent, "detail", FieldSpec::Null},
    {Id::FontFaceSetLoadEvent, "fontfaces", FieldSpec::Any},
    {Id::UIEvent, "view", FieldSpec::Null},
    {Id::UIEvent, "detail", FieldSpec::Integer},
    {Id::UIEvent, "which", FieldSpec::Integer},
    {Id::MouseEvent, "screenX", FieldSpec::Number},
    {Id::MouseEvent, "screenY", FieldSpec::Number},
    {Id::MouseEvent, "clientX", FieldSpec::Number},
    {Id::MouseEvent, "clientY", FieldSpec::Number},
    {Id::MouseEvent, "movementX", FieldSpec::Number},
    {Id::MouseEvent, "movementY", FieldSpec::Number},
    {Id::MouseEvent, "ctrlKey", FieldSpec::False},
    {Id::MouseEvent, "shiftKey", FieldSpec::False},
    {Id::MouseEvent, "altKey", FieldSpec::False},
    {Id::MouseEvent, "metaKey", FieldSpec::False},
    {Id::MouseEvent, "button", FieldSpec::Integer},
    {Id::MouseEvent, "buttons", FieldSpec::Integer},
    {Id::MouseEvent, "relatedTarget", FieldSpec::Null},
    {Id::PointerEvent, "pointerId", FieldSpec::Integer},
    {Id::PointerEvent, "width", FieldSpec::Number},
    {Id::PointerEvent, "height", FieldSpec::Number},
    {Id::PointerEvent, "pressure", FieldSpec::Number},
    {Id::PointerEvent, "pointerType", FieldSpec::Text},
    {Id::PointerEvent, "isPrimary", FieldSpec::False},
    {Id::WheelEvent, "deltaX", FieldSpec::Number},
    {Id::WheelEvent, "deltaY", FieldSpec::Number},
    {Id::WheelEvent, "deltaZ", FieldSpec::Number},
    {Id::WheelEvent, "deltaMode", FieldSpec::Integer},
    {Id::KeyboardEvent, "key", FieldSpec::Text},
    {Id::KeyboardEvent, "code", FieldSpec::Text},
    {Id::KeyboardEvent, "location", FieldSpec::Integer},
    {Id::KeyboardEvent, "ctrlKey", FieldSpec::False},
    {Id::KeyboardEvent, "shiftKey", FieldSpec::False},
    {Id::KeyboardEvent, "altKey", FieldSpec::False},
    {Id::KeyboardEvent, "metaKey", FieldSpec::False},
    {Id::KeyboardEvent, "repeat", FieldSpec::False},
    {Id::KeyboardEvent, "isComposing", FieldSpec::False},
    {Id::KeyboardEvent, "charCode", FieldSpec::Integer},
    {Id::KeyboardEvent, "keyCode", FieldSpec::Integer},
    {Id::InputEvent, "data", FieldSpec::Null},
    {Id::InputEvent, "isComposing", FieldSpec::False},
    {Id::InputEvent, "inputType", FieldSpec::Text},
    {Id::InputEvent, "dataTransfer", FieldSpec::Null},
    {Id::InputEvent, "targetRanges", FieldSpec::Array},
    {Id::ClipboardEvent, "clipboardData", FieldSpec::Null},
    {Id::CompositionEvent, "data", FieldSpec::Text},
    {Id::FocusEvent, "relatedTarget", FieldSpec::Null},
    {Id::SubmitEvent, "submitter", FieldSpec::Null},
    {Id::FormDataEvent, "formData", FieldSpec::Null},
    {Id::StorageEvent, "key", FieldSpec::Null},
    {Id::StorageEvent, "oldValue", FieldSpec::Null},
    {Id::StorageEvent, "newValue", FieldSpec::Null},
    {Id::StorageEvent, "url", FieldSpec::Text},
    {Id::StorageEvent, "storageArea", FieldSpec::Null},
    {Id::MessageEvent, "data", FieldSpec::Null},
    {Id::MessageEvent, "origin", FieldSpec::Text},
    {Id::MessageEvent, "lastEventId", FieldSpec::Text},
    {Id::MessageEvent, "source", FieldSpec::Null},
    {Id::MessageEvent, "ports", FieldSpec::Array},
    {Id::ExtendableMessageEvent, "data", FieldSpec::Null},
    {Id::ExtendableMessageEvent, "origin", FieldSpec::Text},
    {Id::ExtendableMessageEvent, "lastEventId", FieldSpec::Text},
    {Id::ExtendableMessageEvent, "source", FieldSpec::Null},
    {Id::ExtendableMessageEvent, "ports", FieldSpec::Array},
    {Id::CloseEvent, "wasClean", FieldSpec::False},
    {Id::CloseEvent, "code", FieldSpec::Integer},
    {Id::CloseEvent, "reason", FieldSpec::Text},
    {Id::PopStateEvent, "state", FieldSpec::Null},
    {Id::HashChangeEvent, "oldURL", FieldSpec::Text},
    {Id::HashChangeEvent, "newURL", FieldSpec::Text},
    {Id::PageTransitionEvent, "persisted", FieldSpec::False},
    {Id::BeforeUnloadEvent, "returnValue", FieldSpec::Text},
    {Id::MediaQueryListEvent, "media", FieldSpec::Text},
    {Id::MediaQueryListEvent, "matches", FieldSpec::False},
    {Id::AnimationPlaybackEvent, "currentTime", FieldSpec::Null},
    {Id::AnimationPlaybackEvent, "timelineTime", FieldSpec::Null},
    {Id::AnimationEvent, "animationName", FieldSpec::Text},
    {Id::AnimationEvent, "elapsedTime", FieldSpec::Finite},
    {Id::AnimationEvent, "animation", FieldSpec::Null},
    {Id::AnimationEvent, "pseudoElement", FieldSpec::Text},
    {Id::TransitionEvent, "propertyName", FieldSpec::Text},
    {Id::TransitionEvent, "elapsedTime", FieldSpec::Finite},
    {Id::TransitionEvent, "animation", FieldSpec::Null},
    {Id::TransitionEvent, "pseudoElement", FieldSpec::Text},
    {Id::SecurityPolicyViolationEvent, "documentURI", FieldSpec::Text},
    {Id::SecurityPolicyViolationEvent, "referrer", FieldSpec::Text},
    {Id::SecurityPolicyViolationEvent, "blockedURI", FieldSpec::Text},
    {Id::SecurityPolicyViolationEvent, "violatedDirective", FieldSpec::Text},
    {Id::SecurityPolicyViolationEvent, "effectiveDirective", FieldSpec::Text},
    {Id::SecurityPolicyViolationEvent, "originalPolicy", FieldSpec::Text},
    {Id::SecurityPolicyViolationEvent, "sourceFile", FieldSpec::Text},
    {Id::SecurityPolicyViolationEvent, "sample", FieldSpec::Text},
    {Id::SecurityPolicyViolationEvent, "disposition", FieldSpec::Enforce},
    {Id::SecurityPolicyViolationEvent, "statusCode", FieldSpec::Integer},
    {Id::SecurityPolicyViolationEvent, "lineNumber", FieldSpec::Integer},
    {Id::SecurityPolicyViolationEvent, "columnNumber", FieldSpec::Integer},
    {Id::ProgressEvent, "lengthComputable", FieldSpec::False},
    {Id::ProgressEvent, "loaded", FieldSpec::Number},
    {Id::ProgressEvent, "total", FieldSpec::Number},
    {Id::ErrorEvent, "message", FieldSpec::Text},
    {Id::ErrorEvent, "filename", FieldSpec::Text},
    {Id::ErrorEvent, "lineno", FieldSpec::Integer},
    {Id::ErrorEvent, "colno", FieldSpec::Integer},
    {Id::ErrorEvent, "error", FieldSpec::Any},
    {Id::PromiseRejectionEvent, "promise", FieldSpec::Any},
    {Id::PromiseRejectionEvent, "reason", FieldSpec::Any},
};

Value defaultOf(Context& c, FieldSpec::Kind kind) {
  switch (kind) {
    case FieldSpec::Null: return Value::null();
    case FieldSpec::Any: return {};
    case FieldSpec::False: return false;
    case FieldSpec::Text: return c.vm().emptyString();
    case FieldSpec::Array: return c.vm().array();
    case FieldSpec::Enforce: return c.vm().string(std::string_view("enforce"));
    default: return 0;
  }
}

Value converted(VM& vm, FieldSpec::Kind kind, Value v) {
  switch (kind) {
    case FieldSpec::Number: return Value::number(toDouble(vm, v));
    case FieldSpec::Finite: {
      const double d = toDouble(vm, v);
      if (!vm.hasException() && !std::isfinite(d)) return vm.throwTypeError("that is not a number");
      return Value::number(d);
    }
    case FieldSpec::Integer: return toLong(vm, v);
    case FieldSpec::False: return toBoolean(v);
    case FieldSpec::Text: return js::toString(vm, v);
    default: return v;
  }
}

Value stored(const Event& e, std::string_view name) {
  for (const auto& [n, v] : e.fields) {
    if (n == name) return v;
  }
  return Value::empty();
}

double numberOf(Context& c, Event& e, std::string_view name) {
  const Value v = field(c, e, name);
  return v.isNumber() ? v.asNumber() : 0;
}

bool modifier(Context& c, Event& e, const std::string& key) {
  const char* const name = key == "Control" ? "ctrlKey" : key == "Shift" ? "shiftKey" : key == "Alt" ? "altKey" : key == "Meta" ? "metaKey" : nullptr;
  return name && toBoolean(field(c, e, name));
}

}  // namespace

// ---- Event ----

void Event::trace(Tracer& t) {
  Wrapper::trace(t);
  t.visit(target);
  t.visit(currentTarget);
  for (const auto& [name, v] : fields) t.visit(v);
}

Value field(Context& c, Event& e, std::string_view name) {
  if (const Value v = stored(e, name); !v.isEmpty()) return v;
  if (name == "x") return field(c, e, "clientX");
  if (name == "y") return field(c, e, "clientY");
  if (name == "pageX") return Value::number(numberOf(c, e, "clientX") + c.client().scrollPosition().first);
  if (name == "pageY") return Value::number(numberOf(c, e, "clientY") + c.client().scrollPosition().second);
  if (name == "offsetX" || name == "offsetY") {
    const dom::Element* t = dom::asElement(e.targetNode);
    const Metrics m = t && e.target ? c.client().metrics(*t) : Metrics();
    return Value::number(name == "offsetX" ? numberOf(c, e, "clientX") - static_cast<double>(m.border.x + m.clientLeft)
                                           : numberOf(c, e, "clientY") - static_cast<double>(m.border.y + m.clientTop));
  }
  if (name == "which" && e.isA(Id::KeyboardEvent)) return field(c, e, "keyCode");
  if (name == "which" && e.isA(Id::MouseEvent)) return Value::number(numberOf(c, e, "button") + 1);
  for (const FieldSpec& f : kFields) {
    if (f.name == name && e.isA(f.id)) {
      const Value v = defaultOf(c, f.kind);
      if (f.kind == FieldSpec::Array) e.fields.emplace_back(name, v);
      return v;
    }
  }
  return {};
}

namespace {
// A message comes from a window or a port, and brings only ports.
bool checkMessage(Context& c, Event& e, bool isExtendable = false) {
  VM& vm = c.vm();
  for (auto& [name, v] : e.fields) {
    if (std::string_view(name) == "source" && !v.isNull()) {
      // A message event of a service worker has a client or a worker as its source; any other event has a window or a port.
      if (isExtendable) {
        if (!native(c, v, Id::Client) && !native(c, v, Id::ServiceWorker) && !native(c, v, Id::MessagePort)) {
          return vm.throwTypeError("'source' is neither a client, a service worker nor a port"), false;
        }
      } else if (!(v.isObject() && v.asObject()->isWindow()) && !native(c, v, Id::MessagePort)) {
        return vm.throwTypeError("'source' is neither a window nor a port"), false;
      }
    }
    if (std::string_view(name) != "ports") continue;
    if (!v.isObject()) return vm.throwTypeError("'ports' is no list"), false;
    Array* const list = vm.array();
    const bool isFine = iterate(vm, v, [&](Value port) {
      if (!native(c, port, Id::MessagePort)) return vm.throwTypeError("something in 'ports' is no port"), false;
      list->push(port);
      return true;
    });
    if (!isFine) return false;
    setIntegrity(vm, list, true);
    v = list;
  }
  return true;
}
}  // namespace

Event* Event_make(Context& c, Id id, const std::string& type, Value init) {
  VM& vm = c.vm();
  if (!init.isNullish() && !init.isObject()) return vm.throwTypeError("the second argument is not an object");
  auto* e = c.make<Event>(id, type, c.now());
  if (!init.isObject()) {
    if (id == Id::PromiseRejectionEvent) return vm.throwTypeError("'promise' is missing");
    return e;
  }
  TRY(const Value bubbles, member(vm, init, "bubbles"));
  TRY(const Value cancelable, member(vm, init, "cancelable"));
  TRY(const Value composed, member(vm, init, "composed"));
  e->bubbles = toBoolean(bubbles);
  e->cancelable = toBoolean(cancelable);
  e->composed = toBoolean(composed);
  for (const FieldSpec& f : kFields) {
    if (!e->isA(f.id)) continue;
    TRY(const Value v, member(vm, init, f.name));
    if (v.isUndefined()) continue;
    TRY(const Value own, converted(vm, f.kind, v));
    e->fields.emplace_back(f.name, own);
  }
  if ((id == Id::MessageEvent || id == Id::ExtendableMessageEvent) && !checkMessage(c, *e, id == Id::ExtendableMessageEvent)) return nullptr;
  return e;
}
Event* Event_new(Context& c, const std::string& type, Value init) { return Event_make(c, Id::Event, type, init); }

Event* Context::event(Id id, const char* type, bool bubbles, bool cancelable,
                      std::initializer_list<std::pair<const char*, Value>> fields) {
  auto* e = make<Event>(id, std::string(type), now());
  e->bubbles = bubbles;
  e->cancelable = cancelable;
  e->composed = e->isA(Id::UIEvent);
  e->isTrusted = true;
  for (const auto& [name, v] : fields) e->fields.emplace_back(name, v);
  if (e->isA(Id::UIEvent)) e->fields.emplace_back("view", global());
  return e;
}

std::string Event_type(Context&, Event& self) { return self.type; }
EventTarget* Event_target(Context&, Event& self) { return self.target; }
EventTarget* Event_srcElement(Context&, Event& self) { return self.target; }
EventTarget* Event_currentTarget(Context&, Event& self) { return self.currentTarget; }
Value Event_composedPath(Context& c, Event& self) {
  Array* out = c.vm().array();
  if (!self.isDispatching) return out;
  if (self.path.empty()) {
    if (self.target) out->push(toJs(c, self.target));
    return out;
  }
  // What is in closed trees that the listener is not in itself is left out. The level
  // says how many of those one is in, compared to where the listener is.
  const dom::Node* const current = self.currentTarget && self.currentTarget->isA(Id::Node) ? static_cast<NodeWrapper*>(self.currentTarget)->node : nullptr;
  size_t at = self.path.size();
  int level = 0;
  for (size_t i = self.path.size(); current && i-- > 0;) {
    if (self.path[i].isClosedRoot) ++level;
    if (self.path[i].node == current) {
      at = i;
      break;
    }
    if (self.path[i].isInClosedSlot) --level;
  }
  std::vector<dom::Node*> before;
  int now = level, most = level;
  for (size_t i = at; i-- > 0;) {
    if (self.path[i].isClosedRoot) ++now;
    if (now <= most) before.push_back(self.path[i].node);
    if (self.path[i].isInClosedSlot) most = std::min(most, --now);
  }
  for (size_t i = before.size(); i-- > 0;) out->push(toJs(c, before[i]));
  if (at < self.path.size()) out->push(toJs(c, self.path[at].node));
  now = most = level;
  for (size_t i = at + 1; i < self.path.size(); ++i) {
    if (self.path[i].isInClosedSlot) ++now;
    if (now <= most) out->push(toJs(c, self.path[i].node));
    if (self.path[i].isClosedRoot) most = std::min(most, --now);
  }
  if (self.endsAtWindow) out->push(c.global());
  return out;
}
uint32_t Event_eventPhase(Context&, Event& self) { return self.phase; }
void Event_stopPropagation(Context&, Event& self) { self.isStopped = true; }
bool Event_cancelBubble(Context&, Event& self) { return self.isStopped; }
void Event_set_cancelBubble(Context&, Event& self, bool value) { self.isStopped |= value; }
void Event_stopImmediatePropagation(Context&, Event& self) { self.isStopped = self.isStoppedNow = true; }
bool Event_bubbles(Context&, Event& self) { return self.bubbles; }
bool Event_cancelable(Context&, Event& self) { return self.cancelable; }
bool Event_returnValue(Context&, Event& self) { return !self.isCancelled; }
void Event_set_returnValue(Context& c, Event& self, bool value) {
  if (!value) Event_preventDefault(c, self);
}
void Event_preventDefault(Context&, Event& self) {
  if (self.cancelable && !self.isInPassive) self.isCancelled = true;
}
// Unlike the legacy boolean of Event: the text that a page shows when it asks whether to leave.
std::string BeforeUnloadEvent_returnValue(Context& c, Event& self) { return text(c, field(c, self, "returnValue")); }
void BeforeUnloadEvent_set_returnValue(Context& c, Event& self, const std::string& value) {
  self.setField("returnValue", c.vm().string(value));
}
bool Event_defaultPrevented(Context&, Event& self) { return self.isCancelled; }
bool Event_composed(Context&, Event& self) { return self.composed; }
bool Event_isTrusted(Context&, Event& self) { return self.isTrusted; }
double Event_timeStamp(Context&, Event& self) { return self.timeStamp; }
void Event_initEvent(Context&, Event& self, const std::string& type, bool bubbles, bool cancelable) {
  if (self.isDispatching) return;
  self.isInitialised = true;
  self.isStopped = self.isStoppedNow = self.isCancelled = self.isTrusted = false;
  self.target = nullptr;
  self.targetNode = nullptr;
  self.type = type;
  self.bubbles = bubbles;
  self.cancelable = cancelable;
}
void CustomEvent_initCustomEvent(Context& c, Event& self, const std::string& type, bool bubbles, bool cancelable, Value detail) {
  if (self.isDispatching) return;
  Event_initEvent(c, self, type, bubbles, cancelable);
  self.fields = {{"detail", detail.isUndefined() ? Value::null() : detail}};
}
void UIEvent_initUIEvent(Context& c, Event& self, const std::string& type, bool bubbles, bool cancelable, Value view, int32_t detail) {
  if (self.isDispatching) return;
  if (!view.isNullish() && !native(c, view, Id::Window)) return typeError(c, "the view is no window");
  Event_initEvent(c, self, type, bubbles, cancelable);
  self.setField("view", view.isUndefined() ? Value::null() : view);
  self.setField("detail", Value::number(static_cast<double>(detail)));
}
void MouseEvent_initMouseEvent(Context& c, Event& self, const std::string& type, bool bubbles, bool cancelable, Value view, int32_t detail, int32_t screenX,
                               int32_t screenY, int32_t clientX, int32_t clientY, bool ctrl, bool alt, bool shift, bool meta, int32_t button, EventTarget* related) {
  if (self.isDispatching) return;
  UIEvent_initUIEvent(c, self, type, bubbles, cancelable, view, detail);
  if (c.vm().hasException()) return;
  const std::pair<const char*, int32_t> numbers[] = {{"screenX", screenX}, {"screenY", screenY}, {"clientX", clientX}, {"clientY", clientY}, {"button", button}};
  for (const auto& [name, n] : numbers) self.setField(name, Value::number(static_cast<double>(n)));
  const std::pair<const char*, bool> keys[] = {{"ctrlKey", ctrl}, {"altKey", alt}, {"shiftKey", shift}, {"metaKey", meta}};
  for (const auto& [name, isDown] : keys) self.setField(name, Value(isDown));
  self.setField("relatedTarget", related ? Value(related) : Value::null());
}
void MessageEvent_initMessageEvent(Context& c, Event& self, const std::string& type, bool bubbles, bool cancelable, Value data, const std::string& origin,
                                   const std::string& lastEventId, Value source, Value ports) {
  if (self.isDispatching) return;
  auto* const scratch = c.event(Id::MessageEvent, "", false, false,
                                {{"data", data.isUndefined() ? Value::null() : data}, {"origin", c.vm().string(origin)}, {"lastEventId", c.vm().string(lastEventId)},
                                 {"source", source.isUndefined() ? Value::null() : source}});
  if (!ports.isUndefined()) scratch->fields.emplace_back("ports", ports);
  if (!checkMessage(c, *scratch)) return;
  Event_initEvent(c, self, type, bubbles, cancelable);
  self.fields = scratch->fields;
}
bool MouseEvent_getModifierState(Context& c, Event& self, const std::string& key) { return modifier(c, self, key); }
bool KeyboardEvent_getModifierState(Context& c, Event& self, const std::string& key) { return modifier(c, self, key); }

Event* Document_createEvent(Context& c, dom::Document&, const std::string& type) {
  static constexpr std::pair<const char*, Id> kTypes[] = {
      {"beforeunloadevent", Id::BeforeUnloadEvent}, {"compositionevent", Id::CompositionEvent}, {"customevent", Id::CustomEvent},
      {"event", Id::Event}, {"events", Id::Event}, {"focusevent", Id::FocusEvent}, {"hashchangeevent", Id::HashChangeEvent},
      {"htmlevents", Id::Event}, {"keyboardevent", Id::KeyboardEvent}, {"messageevent", Id::MessageEvent},
      {"mouseevent", Id::MouseEvent}, {"mouseevents", Id::MouseEvent}, {"storageevent", Id::StorageEvent},
      {"svgevents", Id::Event}, {"uievent", Id::UIEvent}, {"uievents", Id::UIEvent}};
  std::string lower;
  for (const char ch : type) lower += ch >= 'A' && ch <= 'Z' ? static_cast<char>(ch + 32) : ch;
  for (const auto& [name, id] : kTypes) {
    if (lower != name) continue;
    auto* e = c.make<Event>(id, std::string(), c.now());
    e->isInitialised = false;
    return e;
  }
  return c.throwDom("NotSupportedError", "there is no event interface '" + type + "'");
}

// ---- EventTarget ----

EventTarget* EventTarget_new(Context& c) { return c.make<EventTarget>(Id::EventTarget); }

void EventTarget_addEventListener(Context& c, EventTarget& self, const std::string& type, Value callback, Value options) {
  VM& vm = c.vm();
  Listener l{.type = Atom(type), .callback = callback};
  // Scrolling does not wait for those that listen to the whole page.
  if (type == "wheel" || type == "mousewheel" || type == "touchstart" || type == "touchmove") {
    dom::Node* n = self.isA(Id::Node) ? static_cast<NodeWrapper&>(self).node : nullptr;
    l.isPassive = &self == &c.window() || (n && (n == &n->document() || n == n->document().documentElement() ||
                                                 n == n->document().body()));
  }
  AbortSignal* signal = nullptr;
  if (options.isObject()) {
    l.isCapture = toBoolean(member(vm, options, "capture"));
    if (vm.hasException()) return;
    l.isOnce = toBoolean(member(vm, options, "once"));
    if (vm.hasException()) return;
    if (const Value passive = member(vm, options, "passive"); !passive.isUndefined()) l.isPassive = toBoolean(passive);
    if (vm.hasException()) return;
    const Value s = member(vm, options, "signal");
    if (vm.hasException()) return;
    if (!s.isUndefined()) {
      signal = objectOf<AbortSignal>(c, s, Id::AbortSignal);
      if (!signal) return typeError(c, "'signal' is not an AbortSignal");
    }
  } else {
    l.isCapture = toBoolean(options);
  }
  if (callback.isNullish()) return;
  if (!callback.isObject()) return typeError(c, "the listener is not an object");
  if (signal) {
    if (signal->isAborted) return;
    // The listener goes when the signal comes.
    signal->listeners.push_back({.type = Atom("abort"), .callback = makeClosure(vm, [](VM&, Args& args) -> Value {
      const auto* data = static_cast<Array*>(captured(args, 1).asObject());
      auto* target = static_cast<EventTarget*>(captured(args, 0).asObject());
      target->removeListener(Atom(data->elements()[0].asString()->toUtf8()), data->elements()[1], data->elements()[2].asBool());
      return {};
    }, 0, {Value(&self), vm.arrayFrom({vm.string(type), callback, l.isCapture})})});
  }
  self.addListener(std::move(l));
}

void EventTarget_removeEventListener(Context& c, EventTarget& self, const std::string& type, Value callback, Value options) {
  const bool isCapture = options.isObject() ? toBoolean(member(c.vm(), options, "capture")) : toBoolean(options);
  if (c.vm().hasException() || !callback.isObject()) return;
  self.removeListener(Atom(type), callback, isCapture);
}

bool EventTarget_dispatchEvent(Context& c, EventTarget& self, Event* event) {
  if (event->isDispatching || !event->isInitialised) return c.throwDom("InvalidStateError", "the event cannot be sent now");
  event->isTrusted = false;
  return c.dispatch(*event, self);
}

// ---- Sending ----

bool isForwardedToWindow(std::string_view type) {
  constexpr std::string_view kTypes[] = {
      "blur", "error", "focus", "load", "resize", "scroll", "afterprint", "beforeprint", "beforeunload", "hashchange",
      "languagechange", "message", "messageerror", "offline", "online", "pagehide", "pageshow", "popstate",
      "rejectionhandled", "storage", "unhandledrejection", "unload"};
  return std::find(std::begin(kTypes), std::end(kTypes), type) != std::end(kTypes);
}

// The function for the text of an attribute such as onclick. Null if it is invalid.
Value Context::compileHandler(EventTarget& target, Listener& l) {
  const bool isWindow = &target == window_;
  const Atom type = l.type;
  const bool isError = isWindow && type == "error";
  std::string parameters = isError ? "event, source, lineno, colno, error" : "event";
  const std::string name = "on" + toAsciiLower(type.str());
  l.callback = Value::null();
  if (!runsScripts_) return Value::null();
  dom::Element* const element = target.isA(Id::Node) ? dom::asElement(static_cast<NodeWrapper&>(target).node) : nullptr;
  if (!client_->allowsInline(csp::Inline::ScriptAttribute, l.source, {}, element, true)) return Value::null();
  const auto compile = [this](Args& from) {
    isCompilingHandler_ = true;
    const Value made = functionFromText(vm_, from, false, false);
    isCompilingHandler_ = false;
    return made;
  };
  // The names of the element, its form and the document can be used as if they
  // were variables. A function around the handler has them in its scope.
  std::string text = "with(this[0])with(this[1])with(this[2]){return function " + name + "(" + parameters + ") {\n" + l.source + "\n}}";
  // First alone, so that what is in the text cannot end the function.
  Args check;
  Value parts[] = {vm_.string(parameters), vm_.string(l.source)};
  check.values = parts;
  check.count = 2;
  compile(check);
  if (vm_.hasException()) {
    reportException();
    return Value::null();
  }
  Args args;
  Value body[] = {vm_.string(text)};
  args.values = body;
  args.count = 1;
  const Value maker = compile(args);
  if (vm_.hasException()) {
    reportException();
    return Value::null();
  }
  Object* empty = vm_.objectWith(nullptr);
  Value scopes[] = {empty, empty, empty};
  if (!isWindow && target.isA(Id::Node)) {
    dom::Node* node = static_cast<NodeWrapper&>(target).node;
    scopes[0] = toJs(*this, &node->document());
    if (dom::Element* e = dom::asElement(node)) {
      if (dom::Element* form = dom::formOwner(*e)) scopes[1] = toJs(*this, form);
      scopes[2] = wrap(*e);
    }
  }
  const Value f = js::call(vm_, maker, vm_.arrayFrom(scopes, 3), {});
  if (vm_.hasException()) {
    reportException();
    return Value::null();
  }
  // `l` may have moved.
  if (Listener* now_ = target.handler(type)) now_->callback = f;
  return f;
}

namespace {
// Trusted events also reach those who only know their older names.
struct OldName {
  std::string_view type, old;
};
constexpr OldName kOldNames[] = {{"animationend", "webkitAnimationEnd"},
                                 {"animationiteration", "webkitAnimationIteration"},
                                 {"animationstart", "webkitAnimationStart"},
                                 {"transitionend", "webkitTransitionEnd"}};
}  // namespace

std::string handlerEvent(std::string_view name) {
  name.remove_prefix(2);
  for (const OldName& o : kOldNames) {
    if (name.starts_with("webkit") && name == toAsciiLower(o.old)) return std::string(o.old);
  }
  return std::string(name);
}

void Context::invoke(Event& event, EventTarget& target, bool isCapturing) {
  if (event.isStopped || target.listeners.empty()) return;
  const Atom type(event.type);
  if (!target.hasListeners(type)) {
    if (!event.isTrusted) return;
    for (const OldName& o : kOldNames) {
      if (event.type != o.type || !target.hasListeners(Atom(o.old))) continue;
      const std::string before = std::exchange(event.type, std::string(o.old));
      invoke(event, target, isCapturing);
      event.type = before;
      return;
    }
    return;
  }
  event.currentTarget = &target;
  ++target.dispatching;
  const Value outerEvent = currentEvent;
  // `window.event` must not give away what is in a shadow tree.
  if (!target.isA(Id::Node) || !static_cast<const NodeWrapper&>(target).node->shadowTree()) currentEvent = Value(&event);
  const size_t count = target.listeners.size();
  for (size_t i = 0; i < count && !event.isStoppedNow; ++i) {
    // It may move while the listener runs.
    Listener& l = target.listeners[i];
    if (l.isRemoved || !(l.type == type) || l.isCapture != isCapturing) continue;
    Value function = l.callback;
    const bool isHandler = l.isHandler;
    if (isHandler && function.isUndefined()) function = compileHandler(target, l);
    if (function.isNull()) continue;
    if (target.listeners[i].isOnce) target.listeners[i].isRemoved = true;
    event.isInPassive = target.listeners[i].isPassive;
    const Value self = toJs(*this, &target);
    if (!isHandler) {
      Value receiver = self;
      if (!isCallable(function)) {
        receiver = function;
        function = function.asObject()->get(vm_, vm_.key("handleEvent"));
        if (!vm_.hasException() && !isCallable(function)) vm_.throwTypeError("'handleEvent' is not a function");
        if (vm_.hasException()) {
          reportException();
          continue;
        }
      }
      callback(function, receiver, {Value(&event)});
    } else if (isCallable(function)) {
      const bool isError = &target == window_ && event.isA(Id::ErrorEvent) && event.type == "error";
      const Value result = isError ? callback(function, self, {field(*this, event, "message"), field(*this, event, "filename"),
                                                               field(*this, event, "lineno"), field(*this, event, "colno"),
                                                               field(*this, event, "error")})
                                   : callback(function, self, {Value(&event)});
      if (isError ? result == Value(true) : result == Value(false)) Event_preventDefault(*this, event);
      // For onbeforeunload, anything but null or undefined cancels, and is what the user is asked about.
      if (&target == window_ && event.isA(Id::BeforeUnloadEvent) && !result.isNullish()) {
        Event_preventDefault(*this, event);
        if (text(*this, field(*this, event, "returnValue")).empty()) event.setField("returnValue", vm_.string(text(*this, result)));
      }
    }
    event.isInPassive = false;
  }
  currentEvent = outerEvent;
  if (--target.dispatching == 0) std::erase_if(target.listeners, [](const Listener& l) { return l.isRemoved; });
}

bool Context::dispatch(Event& event, dom::Node& target) { return dispatch(event, *wrap(target)); }

namespace {

EventTarget* relatedOf(const Event& event) {
  const Value v = stored(event, "relatedTarget");
  if (!v.isObject() || v.asObject()->objectClass() != ObjectClass::Host) return nullptr;
  auto* const w = static_cast<Wrapper*>(v.asObject());
  return w->isA(Id::EventTarget) ? static_cast<EventTarget*>(w) : nullptr;
}

// From the target outwards: from a node in a slot to the slot, and from a shadow root
// to its host, unless the event is to stay in the tree it began in.
void makePath(Event& event, EventTarget* related) {
  dom::Node* target = event.targetNode;
  if (!target) return;
  const bool hasShadows = target->document().hasShadows();
  dom::Node* const relatedNode = related && related->isA(Id::Node) ? static_cast<NodeWrapper*>(related)->node : nullptr;
  const auto relatedFor = [&](const dom::Node& n) -> EventTarget* {
    if (!relatedNode || !relatedNode->document().hasShadows()) return related;
    dom::Node* const seen = dom::retarget(relatedNode, n);
    return seen == relatedNode ? related : Context::of(*seen).wrap(*seen);
  };
  const auto add = [&](dom::Node& n, dom::Node* t, EventTarget* r, bool isInClosedSlot) {
    const dom::DocumentFragment* const shadow = dom::asShadowRoot(&n);
    event.path.push_back({&n, t, r, shadow && !shadow->init().isOpen, isInClosedSlot});
  };
  EventTarget* r = relatedFor(*target);
  if (r && r == target->wrapper && r != related) return;
  add(*target, target, r, false);
  if (!hasShadows) {
    for (dom::Node* n = target->parent(); n; n = n->parent()) add(*n, nullptr, r, false);
    return;
  }
  const dom::Node& start = target->root();
  for (dom::Node* n = target;;) {
    dom::Node* parent = n->assignedSlot();
    bool isInClosedSlot = false;
    if (parent) {
      isInClosedSlot = !parent->shadowTree()->init().isOpen;
    } else if (const dom::DocumentFragment* shadow = dom::asShadowRoot(n)) {
      if (!event.composed && n == &start) return;
      parent = shadow->host();
    } else {
      parent = n->parent();
    }
    if (!parent) return;
    r = relatedFor(*parent);
    if (dom::containsWithShadows(target->root(), *parent)) {
      add(*parent, nullptr, r, isInClosedSlot);
    } else if (r && r == parent->wrapper) {
      return;
    } else {
      target = parent;
      add(*parent, target, r, isInClosedSlot);
    }
    n = parent;
  }
}

}  // namespace

void Event::setField(const char* name, Value v) {
  for (auto& [n, old] : fields) {
    if (n == name) return static_cast<void>(old = v);
  }
  fields.emplace_back(name, v);
}

bool Context::dispatch(Event& event, EventTarget& target) {
  if (target.isA(Id::Node)) {
    if (Context& owner = of(*static_cast<NodeWrapper&>(target).node); &owner != this) return owner.dispatch(event, target);
  }
  const Entry entry(*this);
  event.isDispatching = true;
  event.target = &target;
  event.targetNode = target.isA(Id::Node) ? static_cast<NodeWrapper&>(target).node : nullptr;
  event.path.clear();
  event.endsAtWindow = false;
  EventTarget* const related = relatedOf(event);
  makePath(event, related);
  // Seen from what is not a node, everything in a shadow tree is its host.
  if (event.path.empty() && related && related->isA(Id::Node)) {
    dom::Node* n = static_cast<NodeWrapper*>(related)->node;
    while (const dom::DocumentFragment* const f = n->shadowTree()) n = f->host();
    event.setField("relatedTarget", toJs(*this, of(*n).wrap(*n)));
  }
  if (event.targetNode && event.path.empty()) {  // it only goes from one place to itself
    event.isDispatching = false;
    return !event.isCancelled;
  }
  if (!event.path.empty() && event.path.back().node == &document_ && event.type != "load") event.endsAtWindow = true;
  // Afterwards nobody should learn what was in a shadow tree.
  bool isSecret = false;
  for (const Event::Step& s : event.path) {
    if (!s.target) continue;
    const auto isHidden = [](const EventTarget* t) { return t && t->isA(Id::Node) && static_cast<const NodeWrapper*>(t)->node->shadowTree(); };
    isSecret = s.target->shadowTree() || isHidden(s.related);
  }

  // Clicks do something, unless a listener objects.
  dom::Element* activated = nullptr;
  if (event.targetNode && event.type == "click" && event.isA(Id::MouseEvent) && &event.targetNode->document() == &document_) {
    activated = client_->beforeClick(*event.targetNode);
  }
  // Wrappers that nobody else holds stay for as long as this takes.
  ValueList kept(vm_);
  std::vector<EventTarget*> targets;
  const Atom handlerName("on" + event.type);
  for (const Event::Step& s : event.path) {
    dom::Node* const n = s.node;
    const dom::Element* e = dom::asElement(n);
    EventTarget* t = n->wrapper || (e && e->hasAttribute(handlerName.str())) ? wrap(*n) : nullptr;
    if (t) kept.push(t);
    targets.push_back(t);
  }
  if (targets.empty()) targets.push_back(&target);
  if (event.endsAtWindow) targets.push_back(window_);

  const auto isAtTarget = [&](size_t i) { return event.path.empty() ? i == 0 : i < event.path.size() && event.path[i].target; };
  // What the target is depends on who asks, if there are shadow trees.
  const auto prepare = [&](size_t i) {
    if (event.path.empty() || !document_.hasShadows()) return;
    if (related) event.setField("relatedTarget", toJs(*this, i < event.path.size() ? event.path[i].related : event.path.back().related));
    for (size_t k = std::min(i, event.path.size() - 1) + 1; k-- > 0;) {
      if (!event.path[k].target) continue;
      event.targetNode = event.path[k].target;
      event.target = wrap(*event.targetNode);
      return;
    }
  };
  for (size_t i = targets.size(); i-- > 0;) {
    event.phase = isAtTarget(i) ? 2 : 1;
    if (!targets[i]) continue;
    prepare(i);
    invoke(event, *targets[i], true);
  }
  for (size_t i = 0; i < targets.size(); ++i) {
    if (!isAtTarget(i) && !event.bubbles) continue;
    event.phase = isAtTarget(i) ? 2 : 3;
    if (!targets[i]) continue;
    prepare(i);
    invoke(event, *targets[i], false);
  }
  prepare(targets.size() - 1);
  event.phase = 0;
  event.currentTarget = nullptr;
  event.path.clear();
  if (isSecret) {
    event.target = nullptr;
    event.targetNode = nullptr;
    for (auto& [name, value] : event.fields) {
      if (std::string_view(name) == "relatedTarget") value = Value::null();
    }
  }
  event.isDispatching = event.isStopped = event.isStoppedNow = false;
  if (activated) {
    client_->afterClick(*activated, event.isCancelled, event.isTrusted, static_cast<float>(numberOf(*this, event, "clientX")),
                       static_cast<float>(numberOf(*this, event, "clientY")));
  }
  return !event.isCancelled;
}

bool Context::fire(EventTarget& target, const char* type, bool bubbles, bool cancelable) {
  return dispatch(*event(Id::Event, type, bubbles, cancelable), target);
}
bool Context::fire(dom::Node& target, const char* type, bool bubbles, bool cancelable) {
  return dispatch(*event(Id::Event, type, bubbles, cancelable), target);
}

// ---- Aborting ----

void AbortSignal::trace(Tracer& t) {
  EventTarget::trace(t);
  t.visit(reason);
  for (const Algorithm& a : algorithms) t.visit(a.kept);
  for (const AbortSignal* s : dependents) t.visit(s);
}

void abortSignal(Context& c, AbortSignal& s, Value reason) {
  if (s.isAborted) return;
  s.isAborted = true;
  s.reason = reason.isUndefined() ? Value(c.domException("AbortError", "The operation was aborted.")) : reason;
  ValueList kept(c.vm());
  for (const auto& a : s.algorithms) kept.push(a.kept);
  for (const auto& a : std::exchange(s.algorithms, {})) a.run();
  c.fire(s, "abort");
  for (AbortSignal* d : s.dependents) abortSignal(c, *d, s.reason);
}

AbortController* AbortController_new(Context& c) {
  auto* a = c.make<AbortController>(Id::AbortController);
  a->signal = c.make<AbortSignal>(Id::AbortSignal);
  return a;
}
AbortSignal* AbortController_signal(Context&, AbortController& self) { return self.signal; }
void AbortController_abort(Context& c, AbortController& self, Value reason) { abortSignal(c, *self.signal, reason); }

AbortSignal* AbortSignal_abort(Context& c, Value reason) {
  auto* s = c.make<AbortSignal>(Id::AbortSignal);
  abortSignal(c, *s, reason);
  return s;
}
AbortSignal* AbortSignal_timeout(Context& c, double milliseconds) {
  auto* s = c.make<AbortSignal>(Id::AbortSignal);
  auto handle = std::make_shared<Handle<AbortSignal>>(c.vm(), s);
  c.postAfter(std::chrono::milliseconds(static_cast<int64_t>(std::clamp(milliseconds, 0.0, 2147483647.0))), [&c, handle] {
    abortSignal(c, *handle->get(), c.domException("TimeoutError", "The operation timed out."));
  });
  return s;
}
AbortSignal* AbortSignal_any(Context& c, Value signals) {
  VM& vm = c.vm();
  auto* s = c.make<AbortSignal>(Id::AbortSignal);
  ValueList list(vm);
  iterate(vm, signals, [&](Value v) {
    if (!objectOf<AbortSignal>(c, v, Id::AbortSignal)) return vm.throwTypeError("this is no AbortSignal"), false;
    list.push(v);
    return true;
  });
  if (vm.hasException()) return nullptr;
  for (const Value v : list) {
    auto* source = static_cast<AbortSignal*>(v.asObject());
    if (source->isAborted) {
      s->isAborted = true;
      s->reason = source->reason;
      return s;
    }
  }
  for (const Value v : list) static_cast<AbortSignal*>(v.asObject())->dependents.push_back(s);
  return s;
}
bool AbortSignal_aborted(Context&, AbortSignal& self) { return self.isAborted; }
Value AbortSignal_reason(Context&, AbortSignal& self) { return self.reason; }
void AbortSignal_throwIfAborted(Context& c, AbortSignal& self) {
  if (self.isAborted) c.vm().throwValue(self.reason);
}

}  // namespace twb::bindings
