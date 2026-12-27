// Element.animate() and the objects behind it, which also stand for the animations
// and transitions of stylesheets.

#include <algorithm>
#include <limits>

#include "base/strings.h"
#include "bindings/glue.h"
#include "css/serialize.h"
#include "css/terms.h"

namespace twb::bindings {

using namespace js;
using css::Timing;
using Kind = css::Animation::Kind;
using State = css::Animation::State;
using Change = css::Animation::Change;

namespace {

constexpr size_t kMaxFrames = 10'000;

constexpr std::string_view kDirections[] = {"normal", "reverse", "alternate", "alternate-reverse"};
constexpr std::string_view kFills[] = {"none", "forwards", "backwards", "both"};
constexpr std::string_view kComposites[] = {"replace", "add", "accumulate"};

template <typename E, size_t N>
bool fromName(const std::string_view (&names)[N], const std::string& name, E& out) {
  const auto it = std::find(std::begin(names), std::end(names), name);
  if (it == std::end(names)) return false;
  out = static_cast<E>(it - std::begin(names));
  return true;
}
template <size_t N, typename E>
std::string nameOf(const std::string_view (&names)[N], E e) { return std::string(names[static_cast<size_t>(e)]); }

double nowOf(Context& c) {
  css::Animator* const a = c.client().animator();
  return a ? a->now() : 0;
}

TimelineObject* timelineOf(Context& c) {
  return c.single("timeline", [&] { return c.make<TimelineObject>(Id::DocumentTimeline, 0.0); });
}

std::optional<css::Term> easingFrom(const std::string& text) {
  const css::TokenList tokens = css::tokenize(text);
  css::Reader r(tokens.tokens);
  css::ParseContext context;
  css::Terms terms;
  if (!css::parseLayer(css::Prop::AnimationTimingFunction, r, context, terms) || !r.done() || terms.size() != 1) return std::nullopt;
  return css::computeTerms(css::Prop::AnimationTimingFunction, terms, {})[0];
}

std::optional<css::PseudoElement> pseudoFrom(const std::string& text, bool& isValid) {
  isValid = true;
  if (text == "::before" || text == ":before") return css::PseudoElement::Before;
  if (text == "::after" || text == ":after") return css::PseudoElement::After;
  if (text == "::file-selector-button") return css::PseudoElement::FileButton;
  isValid = text.empty();
  return std::nullopt;
}

std::string camelCase(std::string_view name) {
  if (name == "float") return "cssFloat";
  std::string out;
  for (size_t i = 0; i < name.size(); ++i) {
    if (name[i] == '-' && i + 1 < name.size() && !name.starts_with("--")) {
      out += static_cast<char>(name[++i] >= 'a' && name[i] <= 'z' ? name[i] - 32 : name[i]);
    } else {
      out += name[i];
    }
  }
  return out;
}

// Empty for what is no property that can be animated.
std::string propertyOf(const std::string& name) {
  if (name.starts_with("--")) return name;
  if (name == "cssFloat") return "float";
  if (name == "float" || name.find('-') != std::string::npos) return "";
  std::string out = name.starts_with("webkit") ? "-" : "";
  for (const char ch : name) {
    if (ch >= 'A' && ch <= 'Z') out += '-';
    out += asciiLower(ch);
  }
  const auto prop = css::propertyFromName(out);
  if (!prop || *prop == css::Prop::Custom) return "";
  const auto parts = css::longhandsOf(*prop);
  const bool isAnimatable = std::any_of(parts.begin(), parts.end(), [](css::Prop p) { return css::isAnimatable(css::toPhysical(p, css::Direction::Ltr)); });
  return isAnimatable ? out : "";
}

// ---- Timing ----

// The members that are there replace those of `t`. False if it has thrown.
bool readTiming(VM& vm, Value options, Timing& t) {
  Timing next = t;
  const auto fail = [&](const char* what) { return vm.throwTypeError(std::string("the ") + what + " is not valid"), false; };
  const auto number = [&](const char* name, double& out) {
    const Value v = member(vm, options, name);
    if (vm.hasException()) return false;
    if (!v.isUndefined()) out = toFinite(vm, v);
    return !vm.hasException();
  };
  if (!number("delay", next.delay)) return false;
  Value v = member(vm, options, "direction");
  if (vm.hasException()) return false;
  if (!v.isUndefined()) {
    const std::string s = toText(vm, v);
    if (vm.hasException()) return false;
    if (!fromName(kDirections, s, next.direction)) return fail("direction");
  }
  v = member(vm, options, "duration");
  if (vm.hasException()) return false;
  if (!v.isUndefined()) {
    if (v.isNumber()) {
      next.duration = v.asNumber();
      next.isAutoDuration = false;
      if (!(next.duration >= 0)) return fail("duration");
    } else {
      const std::string s = toText(vm, v);
      if (vm.hasException()) return false;
      if (s != "auto") return fail("duration");
      next.duration = 0;
      next.isAutoDuration = true;
    }
  }
  v = member(vm, options, "easing");
  if (vm.hasException()) return false;
  if (!v.isUndefined()) {
    const std::string s = toText(vm, v);
    if (vm.hasException()) return false;
    const auto easing = easingFrom(s);
    if (!easing) return fail("easing");
    next.easing = *easing;
  }
  if (!number("endDelay", next.endDelay)) return false;
  v = member(vm, options, "fill");
  if (vm.hasException()) return false;
  if (!v.isUndefined()) {
    const std::string s = toText(vm, v);
    if (vm.hasException()) return false;
    next.isAutoFill = s == "auto";
    next.fill = Timing::Fill::None;
    if (!next.isAutoFill && !fromName(kFills, s, next.fill)) return fail("fill");
  }
  if (!number("iterationStart", next.iterationStart)) return false;
  if (next.iterationStart < 0) return fail("iterationStart");
  v = member(vm, options, "iterations");
  if (vm.hasException()) return false;
  if (!v.isUndefined()) {
    next.iterations = toDouble(vm, v);
    if (vm.hasException()) return false;
    if (!(next.iterations >= 0)) return fail("number of iterations");
  }
  t = next;
  return true;
}

Object* timingObject(Context& c, const Timing& t, bool isComputed) {
  Object* o = c.vm().object();
  put(c, o, "delay", Value::number(t.delay));
  put(c, o, "direction", c.vm().string(nameOf(kDirections, t.direction)));
  put(c, o, "duration", t.isAutoDuration && !isComputed ? Value(c.vm().string(std::string_view("auto"))) : Value::number(t.duration));
  put(c, o, "easing", c.vm().string(css::serialize(std::span(&t.easing, 1))));
  put(c, o, "endDelay", Value::number(t.endDelay));
  put(c, o, "fill", c.vm().string(t.isAutoFill && !isComputed ? std::string("auto") : nameOf(kFills, t.fill)));
  put(c, o, "iterationStart", Value::number(t.iterationStart));
  put(c, o, "iterations", Value::number(t.iterations));
  return o;
}

// ---- Keyframes ----

// What one property of the objects says.
struct Read {
  std::vector<std::pair<std::string, std::string>> values;  // by the names that scripts use
  std::optional<double> offset;
  std::string easing = "linear", composite = "auto";
};

// The own, enumerable properties that are animated, in the order of their names.
bool namesIn(VM& vm, Value v, std::vector<std::string>& out) {
  Object* o = v.asObject();
  ValueList keys(vm);
  o->ownKeys(vm, keys);
  if (vm.hasException()) return false;
  for (const Value k : keys) {
    if (!k.isString()) continue;
    const std::string name = k.asString()->toUtf8();
    if (!propertyOf(name).empty()) out.push_back(name);
  }
  std::sort(out.begin(), out.end());
  return true;
}

bool readOffset(VM& vm, Value v, std::optional<double>& out) {
  if (v.isUndefined() || v.isNull()) return true;
  out = toFinite(vm, v);
  if (vm.hasException()) return false;
  if (*out < 0 || *out > 1) return vm.throwTypeError("the offset of a keyframe must be from 0 to 1"), false;
  return true;
}
bool readText(VM& vm, Value v, std::string& out) {
  if (v.isUndefined()) return true;
  out = toText(vm, v);
  return !vm.hasException();
}

// One object for each frame.
bool readFrame(VM& vm, Value v, std::vector<Read>& out) {
  Read r;
  if (!v.isObject()) {
    if (!v.isUndefined() && !v.isNull()) return vm.throwTypeError("a keyframe must be an object"), false;
    out.push_back(std::move(r));
    return true;
  }
  Value m = member(vm, v, "composite");
  if (vm.hasException() || !readText(vm, m, r.composite)) return false;
  m = member(vm, v, "easing");
  if (vm.hasException() || !readText(vm, m, r.easing)) return false;
  m = member(vm, v, "offset");
  if (vm.hasException() || !readOffset(vm, m, r.offset)) return false;
  std::vector<std::string> names;
  if (!namesIn(vm, v, names)) return false;
  for (const std::string& name : names) {
    m = member(vm, v, name.c_str());
    std::string value;
    if (vm.hasException()) return false;
    value = toText(vm, m);
    if (vm.hasException()) return false;
    r.values.emplace_back(name, std::move(value));
  }
  out.push_back(std::move(r));
  return true;
}

// The texts of a list, or of one value.
bool readTexts(VM& vm, Value v, std::vector<std::string>& out) {
  if (!v.isObject()) {
    out.push_back(toText(vm, v));
    return !vm.hasException();
  }
  return iterate(vm, v, [&](Value one) {
    out.push_back(toText(vm, one));
    return !vm.hasException() && out.size() < kMaxFrames;
  }) && !vm.hasException();
}

// One object with a list for each property.
bool readLists(VM& vm, Value v, std::vector<Read>& out) {
  std::vector<std::string> easings, composites;
  std::vector<std::optional<double>> offsets;
  Value m = member(vm, v, "composite");
  if (vm.hasException() || (!m.isUndefined() && !readTexts(vm, m, composites))) return false;
  m = member(vm, v, "easing");
  if (vm.hasException() || (!m.isUndefined() && !readTexts(vm, m, easings))) return false;
  m = member(vm, v, "offset");
  if (vm.hasException()) return false;
  if (m.isObject()) {
    const bool ok = iterate(vm, m, [&](Value one) {
      offsets.emplace_back();
      return readOffset(vm, one, offsets.back()) && offsets.size() < kMaxFrames;
    });
    if (!ok || vm.hasException()) return false;
  } else if (!m.isUndefined()) {
    offsets.emplace_back();
    if (!readOffset(vm, m, offsets.back())) return false;
  }
  std::vector<std::string> names;
  if (!namesIn(vm, v, names)) return false;
  std::vector<std::pair<double, Read>> frames;
  for (const std::string& name : names) {
    m = member(vm, v, name.c_str());
    std::vector<std::string> values;
    if (vm.hasException() || !readTexts(vm, m, values)) return false;
    for (size_t i = 0; i < values.size(); ++i) {
      const double at = values.size() == 1 ? 1 : static_cast<double>(i) / static_cast<double>(values.size() - 1);
      auto it = std::find_if(frames.begin(), frames.end(), [&](const auto& f) { return f.first == at && (f.second.values.empty() || f.second.values.back().first != name); });
      if (it == frames.end()) {
        if (frames.size() >= kMaxFrames) return true;
        it = frames.insert(std::upper_bound(frames.begin(), frames.end(), at, [](double x, const auto& f) { return x < f.first; }), {at, Read()});
      }
      it->second.values.emplace_back(name, std::move(values[i]));
    }
  }
  for (size_t i = 0; i < frames.size(); ++i) {
    Read r = std::move(frames[i].second);
    if (i < offsets.size()) r.offset = offsets[i];
    if (!easings.empty()) r.easing = easings[i % easings.size()];
    if (!composites.empty()) r.composite = composites[i % composites.size()];
    out.push_back(std::move(r));
  }
  return true;
}

// Offsets for the frames that have none.
void placeFrames(std::vector<double>& at, const std::vector<ScriptFrame>& frames) {
  const size_t n = frames.size();
  at.assign(n, -1);
  for (size_t i = 0; i < n; ++i) at[i] = frames[i].offset.value_or(-1);
  if (n == 0) return;
  if (at[n - 1] < 0) at[n - 1] = 1;
  if (n > 1 && at[0] < 0) at[0] = 0;
  for (size_t i = 1; i < n; ++i) {
    if (at[i] >= 0) continue;
    size_t next = i;
    while (at[next] < 0) ++next;
    const double from = at[i - 1], step = (at[next] - from) / static_cast<double>(next - i + 1);
    for (size_t k = i; k < next; ++k) at[k] = from + step * static_cast<double>(k - i + 1);
  }
}

bool readKeyframes(Context& c, Value v, std::vector<ScriptFrame>& out) {
  VM& vm = c.vm();
  out.clear();
  if (v.isUndefined() || v.isNull()) return true;
  if (!v.isObject()) return vm.throwTypeError("keyframes must be objects"), false;
  std::vector<Read> frames;
  const Value iterator = v.asObject()->get(vm, vm.symbols.iterator);
  if (vm.hasException()) return false;
  if (iterator.isUndefined() || iterator.isNull()) {
    if (!readLists(vm, v, frames)) return false;
  } else {
    iterate(vm, v, [&](Value one) { return readFrame(vm, one, frames) && frames.size() < kMaxFrames; });
    if (vm.hasException()) return false;
  }
  double last = 0;
  for (Read& r : frames) {
    if (r.offset && *r.offset < last) return vm.throwTypeError("the offsets of keyframes must not go down"), false;
    last = r.offset.value_or(last);
    ScriptFrame f;
    f.offset = r.offset;
    const auto easing = easingFrom(r.easing);
    if (!easing) return vm.throwTypeError("'" + r.easing + "' is no valid easing"), false;
    f.easing = *easing;
    css::Composite how{};
    if (r.composite != "auto" && !fromName(kComposites, r.composite, how)) return vm.throwTypeError("'" + r.composite + "' is no composite operation"), false;
    if (r.composite != "auto") f.composite = how;
    for (const auto& [name, value] : r.values) {
      css::InlineStyle one;
      const std::string property = propertyOf(name);
      if (!one.set(property, value, false)) continue;
      f.values.emplace_back(name, one.get(property));
      f.css += one.text();
    }
    out.push_back(std::move(f));
  }
  return true;
}

void useFrames(Context& c, EffectObject& e) {
  css::Animation& a = *e.data;
  std::vector<double> at;
  placeFrames(at, e.frames);
  a.frames.clear();
  const auto resolve = [&](std::string_view u) {
    const auto url = c.resolve(u);
    return url ? url->href() : std::string();
  };
  for (size_t i = 0; i < e.frames.size(); ++i) {
    css::EffectFrame f;
    f.offset = at[i];
    f.easing = e.frames[i].easing;
    f.composite = e.frames[i].composite;
    f.block = *css::parseInlineStyle(e.frames[i].css, resolve);
    a.frames.push_back(std::move(f));
  }
}

// ---- Between the objects and what runs ----

void setTarget(EffectObject& e, dom::Element* target, NodeWrapper* wrapper) {
  e.targetWrapper = wrapper;
  e.data->target = target;
}

EffectObject* makeEffect(Context& c, std::shared_ptr<css::Animation> data) {
  auto* e = c.make<EffectObject>(Id::KeyframeEffect, std::move(data));
  if (e->data->target) e->targetWrapper = c.wrap(*const_cast<dom::Element*>(e->data->target));
  return e;
}

void copyEffect(const css::Animation& from, css::Animation& to) {
  to.target = from.target;
  to.pseudo = from.pseudo;
  to.timing = from.timing;
  to.frames = from.frames;
  to.composite = from.composite;
  to.easing = from.easing;
}

void announce(Context& c, AnimationObject& a) {
  if (css::Animator* animator = c.client().animator()) {
    animator->changed(a.data);
    c.client().documentChanged();
  }
}
// The effect of an animation is another one.
void announce(Context& c, EffectObject& e) {
  if (!e.owner) return;
  e.data->timingChanged(nowOf(c));
  announce(c, *e.owner);
}

void sendPlayback(Context& c, AnimationObject& a, const char* type, Value time) {
  const double now = nowOf(c);
  const auto handle = std::make_shared<Handle<AnimationObject>>(c.vm(), &a);
  c.post([&c, handle, type, time, now] {
    const Context::Entry entry(c);
    c.dispatch(*c.event(Id::AnimationPlaybackEvent, type, false, false, {{"currentTime", time}, {"timelineTime", Value::number(now)}}), *handle->get());
  });
}

void settle(Context& c, AnimationObject& a) {
  a.isSettling = false;
  if (a.data->state(nowOf(c)) != State::Finished || a.isFinished) return;
  a.isFinished = true;
  const auto t = a.data->time(nowOf(c));
  resolvePromise(c.vm(), a.finished, &a);
  sendPlayback(c, a, "finish", t ? Value::number(*t) : Value::null());
}

void onChange(Context& c, AnimationObject& a, Change change) {
  VM& vm = c.vm();
  // The animator, a layout or a change of the tree may be in the middle of things.
  const Context::Entry entry(c, Context::Entry::Then::Nothing);
  switch (change) {
    case Change::Ready:
      if (!a.isReady) resolvePromise(vm, a.ready, &a);
      a.isReady = true;
      return;
    case Change::Finished:
      // Only if that is still so after the script that did it.
      if (std::exchange(a.isSettling, true)) return;
      return vm.enqueue({VM::JobKind::Native, c.realm(), Value(&a), {}, {}, {}, [](VM& v, Args& args) -> Value {
                           settle(Context::of(v), *static_cast<AnimationObject*>(args[0].asObject()));
                           return {};
                         }});
    case Change::Resumed:
      if (!std::exchange(a.isFinished, false)) return;
      a.finished = newPromise(vm);
      return;
    case Change::Cancelled: {
      const Value error = c.domException("AbortError", "the animation was cancelled");
      if (!a.isReady) {
        rejectPromise(vm, a.ready, error);
        a.ready->isHandled = true;
      }
      a.isReady = true;
      a.ready = newPromise(vm);
      resolvePromise(vm, a.ready, &a);
      if (!a.isFinished) {
        rejectPromise(vm, a.finished, error);
        a.finished->isHandled = true;
      }
      a.isFinished = false;
      a.finished = newPromise(vm);
      return sendPlayback(c, a, "cancel", Value::null());
    }
  }
}

// Waiting for a frame again.
void unready(Context& c, AnimationObject& a) {
  if (!a.data->isPending() || !a.isReady) return;
  a.isReady = false;
  a.ready = newPromise(c.vm());
}

AnimationObject* objectFor(Context& c, const std::shared_ptr<css::Animation>& data) {
  if (data->object) return static_cast<AnimationObject*>(data->object);
  const Id id = data->kind == Kind::Transition ? Id::CSSTransition : data->kind == Kind::Rule ? Id::CSSAnimation : Id::Animation;
  auto* a = c.make<AnimationObject>(id, data);
  a->ready = newPromise(c.vm());
  a->finished = newPromise(c.vm());
  a->timeline = timelineOf(c);
  a->isReady = !data->isPending();
  if (a->isReady) resolvePromise(c.vm(), a->ready, a);
  a->isFinished = data->state(nowOf(c)) == State::Finished;
  if (a->isFinished) resolvePromise(c.vm(), a->finished, a);
  data->object = a;
  data->onChange = [&c, a](Change change) { onChange(c, *a, change); };
  a->all = c.animations;
  a->all->insert(a);
  return a;
}

void setEffect(Context& c, AnimationObject& a, EffectObject* e) {
  if (e == a.effect) return;
  if (a.effect) {
    // It keeps what it says, but nothing runs it.
    auto alone = std::make_shared<css::Animation>(Kind::Script);
    copyEffect(*a.data, *alone);
    a.effect->data = std::move(alone);
    a.effect->owner = nullptr;
  }
  a.effect = e;
  if (!e) {
    copyEffect(css::Animation(Kind::Script), *a.data);
    return;
  }
  if (AnimationObject* before = e->owner) {
    setEffect(c, *before, nullptr);
    announce(c, *before);
  }
  copyEffect(*e->data, *a.data);
  e->data = a.data;
  e->owner = &a;
}

std::optional<double> toTime(Context& c, Value v) {
  if (v.isNull() || v.isUndefined()) return std::nullopt;
  return toFinite(c.vm(), v);
}

Array* list(Context& c, const std::vector<std::shared_ptr<css::Animation>>& all) {
  Array* out = c.vm().array();
  for (const auto& a : all) out->push(objectFor(c, a));
  return out;
}

// Style changes that are still to come may start or end some.
css::Animator* upToDate(Context& c, const dom::Element* e) {
  if (e) c.client().metrics(*e);
  return c.client().animator();
}

}  // namespace

js::Value Context::animationObject(const std::shared_ptr<css::Animation>& animation) { return objectFor(*this, animation); }

AnimationObject::~AnimationObject() {
  if (all) all->erase(this);
  if (data->object != this) return;
  data->object = nullptr;
  data->onChange = nullptr;
}

void Context::traceAnimations(Tracer& t) {
  // Those that run may still have something to tell.
  css::Animator* const animator = client_->animator();
  const double now = animator ? animator->now() : 0;
  for (AnimationObject* a : *animations) {
    const State s = a->data->state(now);
    if (animator && (a->data->isPending() || s == State::Running || a->isSettling || (s == State::Finished && a->data->moment(now).progress))) t.visit(a);
  }
}

// ---- Timelines ----

Value AnimationTimeline_currentTime(Context& c, TimelineObject& self) { return Value::number(nowOf(c) - self.origin); }
TimelineObject* DocumentTimeline_new(Context& c, Value options) {
  VM& vm = c.vm();
  const Value v = member(vm, options, "originTime");
  if (vm.hasException()) return nullptr;
  const double origin = v.isUndefined() ? 0 : toFinite(vm, v);
  return vm.hasException() ? nullptr : c.make<TimelineObject>(Id::DocumentTimeline, origin);
}
TimelineObject* Document_timeline(Context& c, dom::Document&) { return timelineOf(c); }

// ---- Effects ----

Value AnimationEffect_getTiming(Context& c, EffectObject& self) { return timingObject(c, self.data->timing, false); }
Value AnimationEffect_getComputedTiming(Context& c, EffectObject& self) {
  const Timing& t = self.data->timing;
  Object* o = timingObject(c, t, true);
  const double now = nowOf(c);
  const auto time = self.owner ? self.data->time(now) : std::nullopt;
  const css::Moment m = css::momentAt(t, time, self.data->rate() < 0);
  // The progress before the timing function of the whole.
  Timing plain = t;
  plain.easing = css::Term::word("linear");
  const css::Moment even = css::momentAt(plain, time, self.data->rate() < 0);
  put(c, o, "activeDuration", Value::number(t.activeDuration()));
  put(c, o, "endTime", Value::number(t.end()));
  put(c, o, "localTime", toJs(c, time));
  put(c, o, "progress", m.progress ? toJs(c, even.progress && t.easing.isWord("linear") ? even.progress : m.progress) : Value::null());
  put(c, o, "currentIteration", m.progress ? Value::number(m.iteration) : Value::null());
  return o;
}
void AnimationEffect_updateTiming(Context& c, EffectObject& self, Value timing) {
  if (readTiming(c.vm(), timing, self.data->timing)) announce(c, self);
}

EffectObject* KeyframeEffect_new(Context& c, Value target, Value keyframes, Value options) {
  VM& vm = c.vm();
  if (auto* other = objectOf<EffectObject>(c, target, Id::KeyframeEffect)) {
    auto data = std::make_shared<css::Animation>(Kind::Script);
    copyEffect(*other->data, *data);
    EffectObject* e = makeEffect(c, std::move(data));
    e->frames = other->frames;
    return e;
  }
  auto* const element = objectOf<dom::Element>(c, target, Id::Element);
  if (!element && !target.isNull()) return vm.throwTypeError("the target must be an element"), nullptr;
  EffectObject* e = makeEffect(c, std::make_shared<css::Animation>(Kind::Script));
  e->data->timing.isAutoDuration = e->data->timing.isAutoFill = true;
  setTarget(*e, element, element ? c.wrap(*element) : nullptr);
  if (options.isObject()) {
    if (!readTiming(vm, options, e->data->timing)) return nullptr;
    const Value composite = member(vm, options, "composite");
    if (vm.hasException()) return nullptr;
    if (!composite.isUndefined()) {
      const std::string s = toText(vm, composite);
      if (vm.hasException()) return nullptr;
      if (!fromName(kComposites, s, e->data->composite)) return vm.throwTypeError("'" + s + "' is no composite operation"), nullptr;
    }
    const Value pseudo = member(vm, options, "pseudoElement");
    if (vm.hasException()) return nullptr;
    if (!pseudo.isUndefined() && !pseudo.isNull()) {
      const std::string s = toText(vm, pseudo);
      if (vm.hasException()) return nullptr;
      KeyframeEffect_set_pseudoElement(c, *e, s);
      if (vm.hasException()) return nullptr;
    }
  } else if (!options.isUndefined()) {
    const double duration = toDouble(vm, options);
    if (vm.hasException()) return nullptr;
    if (!(duration >= 0)) return vm.throwTypeError("the duration is not valid"), nullptr;
    e->data->timing.duration = duration;
    e->data->timing.isAutoDuration = false;
  }
  if (!readKeyframes(c, keyframes, e->frames)) return nullptr;
  useFrames(c, *e);
  return e;
}
dom::Element* KeyframeEffect_target(Context&, EffectObject& self) { return const_cast<dom::Element*>(self.data->target); }
void KeyframeEffect_set_target(Context& c, EffectObject& self, dom::Element* target) {
  setTarget(self, target, target ? c.wrap(*target) : nullptr);
  announce(c, self);
}
std::optional<std::string> KeyframeEffect_pseudoElement(Context&, EffectObject& self) {
  if (!self.data->pseudo) return std::nullopt;
  return std::string(css::nameOf(*self.data->pseudo));
}
void KeyframeEffect_set_pseudoElement(Context& c, EffectObject& self, const std::optional<std::string>& value) {
  bool isValid = true;
  const auto pseudo = pseudoFrom(value.value_or(""), isValid);
  if (!isValid) return domError(c, "SyntaxError", "'" + *value + "' is no pseudo-element that can be animated");
  self.data->pseudo = pseudo;
  announce(c, self);
}
std::string KeyframeEffect_composite(Context&, EffectObject& self) { return nameOf(kComposites, self.data->composite); }
void KeyframeEffect_set_composite(Context& c, EffectObject& self, const std::string& value) {
  if (fromName(kComposites, value, self.data->composite)) announce(c, self);
}
std::string KeyframeEffect_iterationComposite(Context&, EffectObject&) { return "replace"; }

Value KeyframeEffect_getKeyframes(Context& c, EffectObject& self) {
  Array* out = c.vm().array();
  const auto add = [&](std::optional<double> offset, double computed, const css::Term& easing, std::optional<css::Composite> how) {
    Object* o = c.vm().object();
    put(c, o, "offset", toJs(c, offset));
    put(c, o, "computedOffset", Value::number(computed));
    put(c, o, "easing", c.vm().string(css::serialize(std::span(&easing, 1))));
    put(c, o, "composite", c.vm().string(how ? nameOf(kComposites, *how) : std::string("auto")));
    out->push(o);
    return o;
  };
  if (self.data->kind == Kind::Script) {
    std::vector<double> at;
    placeFrames(at, self.frames);
    for (size_t i = 0; i < self.frames.size(); ++i) {
      const ScriptFrame& f = self.frames[i];
      Object* o = add(f.offset, at[i], f.easing, f.composite);
      for (const auto& [name, value] : f.values) put(c, o, name.c_str(), c.vm().string(value));
    }
    return out;
  }
  for (const css::EffectFrame& f : self.data->frames) {
    Object* o = add(f.offset, f.offset, f.easing, f.composite);
    for (const css::Declaration& d : f.block.list) {
      if (d.prop != css::Prop::Custom) put(c, o, camelCase(css::nameOf(d.prop)).c_str(), c.vm().string(css::serialize(d)));
    }
  }
  return out;
}
void KeyframeEffect_setKeyframes(Context& c, EffectObject& self, Value keyframes) {
  std::vector<ScriptFrame> frames;
  if (!readKeyframes(c, keyframes, frames)) return;
  self.frames = std::move(frames);
  useFrames(c, self);
  announce(c, self);
}

// ---- Animations ----

AnimationObject* Animation_new(Context& c, Value effect, Value timeline) {
  auto* const e = objectOf<EffectObject>(c, effect, Id::AnimationEffect);
  if (!e && !effect.isUndefined() && !effect.isNull()) return c.vm().throwTypeError("this is no effect"), nullptr;
  auto* const t = objectOf<TimelineObject>(c, timeline, Id::AnimationTimeline);
  if (!t && !timeline.isUndefined() && !timeline.isNull()) return c.vm().throwTypeError("this is no timeline"), nullptr;
  AnimationObject* a = objectFor(c, std::make_shared<css::Animation>(Kind::Script));
  a->timeline = timeline.isNull() ? nullptr : t ? t : timelineOf(c);
  setEffect(c, *a, e);
  return a;
}
std::string Animation_id(Context&, AnimationObject& self) { return self.name; }
void Animation_set_id(Context&, AnimationObject& self, const std::string& id) { self.name = id; }
Value Animation_effect(Context& c, AnimationObject& self) {
  if (!self.effect && self.data->kind != Kind::Script) {
    self.effect = makeEffect(c, self.data);
    self.effect->owner = &self;
  }
  return toJs(c, self.effect);
}
void Animation_set_effect(Context& c, AnimationObject& self, Value effect) {
  auto* const e = objectOf<EffectObject>(c, effect, Id::AnimationEffect);
  if (!e && !effect.isNull() && !effect.isUndefined()) return typeError(c, "this is no effect");
  Animation_effect(c, self);
  setEffect(c, self, e);
  self.data->timingChanged(nowOf(c));
  announce(c, self);
}
Value Animation_timeline(Context& c, AnimationObject& self) { return toJs(c, self.timeline); }
void Animation_set_timeline(Context& c, AnimationObject& self, Value timeline) {
  auto* const t = objectOf<TimelineObject>(c, timeline, Id::AnimationTimeline);
  if (!t && !timeline.isNull() && !timeline.isUndefined()) return typeError(c, "this is no timeline");
  self.timeline = t;
}
Value Animation_startTime(Context& c, AnimationObject& self) { return toJs(c, self.data->startTime()); }
void Animation_set_startTime(Context& c, AnimationObject& self, Value time) {
  const auto t = toTime(c, time);
  if (c.vm().hasException()) return;
  self.data->setStartTime(t, nowOf(c));
  announce(c, self);
}
Value Animation_currentTime(Context& c, AnimationObject& self) { return toJs(c, self.data->time(nowOf(c))); }
void Animation_set_currentTime(Context& c, AnimationObject& self, Value time) {
  const auto t = toTime(c, time);
  if (c.vm().hasException()) return;
  if (!t && self.data->time(nowOf(c))) return typeError(c, "the time cannot be taken away");
  self.data->setTime(t, nowOf(c));
  announce(c, self);
}
double Animation_playbackRate(Context&, AnimationObject& self) { return self.data->currentRate(); }
void Animation_set_playbackRate(Context& c, AnimationObject& self, double rate) {
  self.data->setRate(rate, nowOf(c));
  announce(c, self);
}
void Animation_updatePlaybackRate(Context& c, AnimationObject& self, double rate) {
  self.data->updateRate(rate, nowOf(c));
  unready(c, self);
  announce(c, self);
}
std::string Animation_playState(Context& c, AnimationObject& self) {
  constexpr std::string_view kNames[] = {"idle", "running", "paused", "finished"};
  return nameOf(kNames, self.data->state(nowOf(c)));
}
std::string Animation_replaceState(Context&, AnimationObject&) { return "active"; }
bool Animation_pending(Context&, AnimationObject& self) { return self.data->isPending(); }
Value Animation_ready(Context&, AnimationObject& self) { return self.ready; }
Value Animation_finished(Context&, AnimationObject& self) { return self.finished; }
void Animation_cancel(Context& c, AnimationObject& self) {
  self.data->cancel(nowOf(c));
  announce(c, self);
}
void Animation_finish(Context& c, AnimationObject& self) {
  if (!self.data->finish(nowOf(c))) return domError(c, "InvalidStateError", "the animation has no end");
  settle(c, self);
  announce(c, self);
}
void Animation_play(Context& c, AnimationObject& self) {
  if (!self.data->play(nowOf(c))) return domError(c, "InvalidStateError", "the animation has no end to start from");
  unready(c, self);
  announce(c, self);
}
void Animation_pause(Context& c, AnimationObject& self) {
  if (!self.data->pause(nowOf(c))) return domError(c, "InvalidStateError", "the animation has no end to start from");
  unready(c, self);
  announce(c, self);
}
void Animation_reverse(Context& c, AnimationObject& self) {
  if (!self.data->reverse(nowOf(c))) return domError(c, "InvalidStateError", "the animation has no end to start from");
  unready(c, self);
  announce(c, self);
}
void Animation_persist(Context&, AnimationObject&) {}
void Animation_commitStyles(Context& c, AnimationObject& self) {
  auto* const e = const_cast<dom::Element*>(self.data->target);
  if (!e || self.data->pseudo) return domError(c, "NoModificationAllowedError", "the animation has no element with a style of its own");
  const auto style = c.client().style(*e, std::nullopt);
  if (!style) return;
  css::InlineStyle inlineStyle = css::InlineStyle::parse(e->attributeOrEmpty("style"));
  for (const css::EffectFrame& f : self.data->frames) {
    for (const css::Declaration& d : f.block.list) {
      if (d.prop == css::Prop::Custom) continue;
      const css::Prop p = css::toPhysical(d.prop, style->direction);
      inlineStyle.set(css::nameOf(p), css::serialize(p, *style), false);
    }
  }
  e->setAttribute(Atom("style"), inlineStyle.text());
}
std::string CSSAnimation_animationName(Context&, AnimationObject& self) { return self.data->name; }
std::string CSSTransition_transitionProperty(Context&, AnimationObject& self) { return self.data->name; }

AnimationObject* Element_animate(Context& c, dom::Element& self, Value keyframes, Value options) {
  VM& vm = c.vm();
  EffectObject* e = KeyframeEffect_new(c, toJs(c, &self), keyframes, options);
  if (!e) return nullptr;
  Value id, timeline;
  if (options.isObject()) {
    id = member(vm, options, "id");
    if (vm.hasException()) return nullptr;
    timeline = member(vm, options, "timeline");
    if (vm.hasException()) return nullptr;
  }
  AnimationObject* a = Animation_new(c, Value(static_cast<Object*>(e)), timeline);
  if (!a) return nullptr;
  if (!id.isUndefined()) a->name = toText(vm, id);
  if (vm.hasException()) return nullptr;
  Animation_play(c, *a);
  return vm.hasException() ? nullptr : a;
}
Value Element_getAnimations(Context& c, dom::Element& self, Value options) {
  const Value subtree = member(c.vm(), options, "subtree");
  if (c.vm().hasException()) return {};
  css::Animator* const animator = upToDate(c, &self);
  if (!animator) return c.vm().array();
  auto all = animator->animations(nullptr);
  std::erase_if(all, [&](const auto& a) { return a->target != &self && !(toBoolean(subtree) && a->target && self.contains(*a->target)); });
  if (!toBoolean(subtree)) std::erase_if(all, [](const auto& a) { return a->pseudo.has_value(); });
  return list(c, all);
}
namespace {
Value animationsIn(Context& c, dom::Node& root) {
  if (&root.document() != &c.document() || !root.isConnected()) return c.vm().array();
  css::Animator* const animator = upToDate(c, c.document().documentElement());
  if (!animator) return c.vm().array();
  auto all = animator->animations(nullptr);
  std::erase_if(all, [&](const auto& a) { return !a->target || &a->target->root() != &root; });
  return list(c, all);
}
}  // namespace
Value Document_getAnimations(Context& c, dom::Document& self) { return animationsIn(c, self); }
Value ShadowRoot_getAnimations(Context& c, dom::DocumentFragment& self) { return animationsIn(c, self); }

}  // namespace twb::bindings
