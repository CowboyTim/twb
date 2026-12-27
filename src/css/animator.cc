#include "css/animator.h"

#include <algorithm>
#include <cmath>
#include <limits>
#include <unordered_map>

#include "css/serialize.h"

namespace twb::css {
namespace {

using Kind = Term::Kind;

constexpr size_t kMaxEvents = 10'000;
constexpr size_t kMaxFrames = 1000;

// The value for the n-th of several animations; a list that is too short starts over.
const Term& nth(const ComputedStyle& s, Prop p, size_t n) {
  // Without commas in between.
  const Terms& all = termsOf(s, p);
  return all[n % ((all.size() + 1) / 2) * 2];
}
size_t countOf(const ComputedStyle& s, Prop p) { return (termsOf(s, p).size() + 1) / 2; }

Timing timingOf(const ComputedStyle& s, size_t n) {
  Timing t;
  const Term& duration = nth(s, Prop::AnimationDuration, n);
  t.duration = duration.is(Kind::Time) ? duration.number : 0;
  t.delay = nth(s, Prop::AnimationDelay, n).number;
  const Term& count = nth(s, Prop::AnimationIterationCount, n);
  t.iterations = count.is(Kind::Number) ? count.number : std::numeric_limits<double>::infinity();
  const Term& direction = nth(s, Prop::AnimationDirection, n);
  using Way = Timing::Direction;
  t.direction = direction.isWord("reverse")             ? Way::Reverse
                : direction.isWord("alternate")         ? Way::Alternate
                : direction.isWord("alternate-reverse") ? Way::AlternateReverse
                                                        : Way::Normal;
  const Term& fill = nth(s, Prop::AnimationFillMode, n);
  using Fill = Timing::Fill;
  t.fill = fill.isWord("forwards") ? Fill::Forwards : fill.isWord("backwards") ? Fill::Backwards : fill.isWord("both") ? Fill::Both : Fill::None;
  return t;
}

Composite compositeOf(const Term& t) { return t.isWord("add") ? Composite::Add : t.isWord("accumulate") ? Composite::Accumulate : Composite::Replace; }

std::vector<EffectFrame> framesOf(const KeyframesRule& rule, const Term& easing) {
  std::vector<EffectFrame> out;
  for (const Keyframe& k : rule.frames) {
    EffectFrame f;
    f.easing = easing;
    for (const Declaration& d : k.block.list) {
      const bool isTerms = d.value.kind == Value::Kind::Terms && d.value.data && d.value.data->terms && !d.value.data->terms->empty();
      if (d.prop == Prop::AnimationTimingFunction) {
        if (isTerms) f.easing = (*d.value.data->terms)[0];
      } else if (d.prop == Prop::AnimationComposition) {
        if (isTerms) f.composite = compositeOf((*d.value.data->terms)[0]);
      } else {
        f.block.add(d);
      }
    }
    for (const double offset : k.offsets) {
      if (out.size() >= kMaxFrames) break;
      f.offset = offset;
      out.push_back(f);
    }
  }
  std::stable_sort(out.begin(), out.end(), [](const EffectFrame& a, const EffectFrame& b) { return a.offset < b.offset; });
  return out;
}

// The properties that others are computed from, or that are looked at together at the end.
bool hasDependents(Prop p) {
  switch (p) {
    case Prop::Custom:
    case Prop::FontFamily:
    case Prop::FontSize:
    case Prop::Color:
    case Prop::LineHeight:
    case Prop::Display:
    case Prop::Position:
    case Prop::Float:
    case Prop::OverflowX:
    case Prop::OverflowY:
    case Prop::BorderTopStyle:
    case Prop::BorderRightStyle:
    case Prop::BorderBottomStyle:
    case Prop::BorderLeftStyle: return true;
    default: return false;
  }
}

// ---- One property, which may be a custom one ----

bool isSame(const Animated& p, const ComputedStyle& a, const ComputedStyle& b) {
  if (p.prop != Prop::Custom) return isSame(p.prop, a, b);
  const auto x = customValue(a, p.name), y = customValue(b, p.name);
  return x == y || (x && y && serializeTokens(trimSpace(x->tokens)) == serializeTokens(trimSpace(y->tokens)));
}
void copy(const Animated& p, const ComputedStyle& from, ComputedStyle& to) {
  p.prop == Prop::Custom ? setCustomValue(to, p.name, customValue(from, p.name)) : copyProperty(p.prop, from, to);
}

struct CustomTerms {
  Terms terms;
  std::string_view type;
};
std::optional<CustomTerms> termsOfCustom(const PropertyRule* rule, const ComputedStyle& s, const Atom& name) {
  const auto value = customValue(s, name);
  if (!rule || rule->syntax.isUniversal() || !value) return std::nullopt;
  ParseContext context;
  if (!value->texts.empty()) context.text = value->texts[0];
  CustomTerms out;
  auto terms = rule->syntax.read(value->tokens, context, &out.type);
  if (!terms) return std::nullopt;
  out.terms = computeValue(*terms, {});  // which it is already
  return out;
}

bool mix(const Animated& p, const ComputedStyle& from, const ComputedStyle& to, double at, ComputedStyle& out, const Cascade& cascade) {
  if (p.prop != Prop::Custom) return mix(p.prop, from, to, at, out);
  if (at != 0 && at != 1) {
    const PropertyRule* const rule = cascade.registration(p.name);
    const auto a = termsOfCustom(rule, from, p.name), b = termsOfCustom(rule, to, p.name);
    const auto between = a && b && a->type == b->type ? mixValues(a->type, a->terms, b->terms, at, to.color) : std::nullopt;
    if (between) {
      setCustomValue(out, p.name, tokensOf(*between));
      return true;
    }
  }
  copy(p, at < 0.5 ? from : to, out);
  return at == 0 || at == 1;
}
void combine(const Animated& p, const ComputedStyle& under, const ComputedStyle& value, Composite how, ComputedStyle& out, const Cascade& cascade) {
  if (p.prop != Prop::Custom) return combine(p.prop, under, value, how, out);
  const PropertyRule* const rule = cascade.registration(p.name);
  const auto a = termsOfCustom(rule, under, p.name), b = termsOfCustom(rule, value, p.name);
  const auto both = a && b && a->type == b->type ? combineValues(a->type, a->terms, b->terms, how, value.color) : std::nullopt;
  both ? setCustomValue(out, p.name, tokensOf(*both)) : copy(p, value, out);
}

Animated animatedOf(const Declaration& d, Direction direction) {
  if (d.prop == Prop::Custom) return {d.prop, d.raw ? d.raw->name : Atom()};
  return {toPhysical(d.prop, direction)};
}

// Works out the styles of keyframes when they are needed.
class Sampler {
 public:
  Sampler(const Animation& a, const Moment& moment, const ComputedStyle& under, const Cascade& cascade)
      : a_(a), progress_(*moment.progress), isBefore_(moment.isBefore), under_(under), cascade_(cascade), styles_(a.frames.size()) {}

  void sample(ComputedStyle& out, std::vector<Animated>& changed) {
    before_ = changed;
    std::vector<Animated> props;
    for (const EffectFrame& f : a_.frames) {
      for (const Declaration& d : f.block.list) {
        const Animated p = animatedOf(d, under_.direction);
        if ((p.prop == Prop::Custom || isAnimatable(p.prop)) && std::find(props.begin(), props.end(), p) == props.end()) props.push_back(p);
      }
    }
    for (const Animated& p : props) {
      property(p, out);
      if (std::find(changed.begin(), changed.end(), p) == changed.end()) changed.push_back(p);
    }
  }

 private:
  struct Point {
    double offset;
    const EffectFrame* frame;  // null: what there is without the animation
  };

  void property(const Animated& p, ComputedStyle& out) {
    std::vector<Point> points;
    for (const EffectFrame& f : a_.frames) {
      const auto sets = [&](const Declaration& d) { return animatedOf(d, under_.direction) == p; };
      if (std::any_of(f.block.list.begin(), f.block.list.end(), sets)) points.push_back({f.offset, &f});
    }
    if (points.front().offset > 0) points.insert(points.begin(), {0, nullptr});
    if (points.back().offset < 1) points.push_back({1, nullptr});
    // The last one that is not later, but not the very end.
    size_t from = 0;
    for (size_t i = 0; i + 1 < points.size() && points[i].offset < 1; ++i) {
      if (points[i].offset <= std::max(0.0, progress_)) from = i;
    }
    if (progress_ < 0) from = 0;
    size_t to = std::min(from + 1, points.size() - 1);
    if (progress_ >= 1 && points[to].offset == 1) to = points.size() - 1;
    const Point &a = points[from], &b = points[to];
    const double distance = b.offset - a.offset;
    double at = distance > 0 ? (progress_ - a.offset) / distance : 1;
    const Term& easing = a.frame ? a.frame->easing : a_.easing;
    if (distance > 0) at = ease(easing, at, isBefore_);
    // Colours that are not plain sRGB are mixed even at the ends, to come out in oklab.
    if ((at == 0 || at == 1) && !hasOklabColor(p.prop, value(p, a, first_)) && !hasOklabColor(p.prop, value(p, b, first_)))
      return copy(p, value(p, at == 0 ? a : b, first_), out);
    mix(p, value(p, a, first_), value(p, b, second_), at, out, cascade_);
  }

  // `room` is for what has to be put together.
  const ComputedStyle& value(const Animated& p, const Point& point, std::optional<ComputedStyle>& room) {
    if (!point.frame) return under_;
    const auto i = static_cast<size_t>(point.frame - a_.frames.data());
    if (!styles_[i]) styles_[i] = cascade_.with(point.frame->block, under_, before_);
    const Composite how = point.frame->composite.value_or(a_.composite);
    if (how == Composite::Replace) return *styles_[i];
    if (!room) room = under_;
    room->color = styles_[i]->color;
    room->colorData = styles_[i]->colorData;
    room->backgroundColorData = styles_[i]->backgroundColorData;
    combine(p, under_, *styles_[i], how, *room, cascade_);
    return *room;
  }

  const Animation& a_;
  const double progress_;
  const bool isBefore_;
  const ComputedStyle& under_;
  const Cascade& cascade_;
  std::vector<Animated> before_;  // that other animations have changed
  std::vector<std::optional<ComputedStyle>> styles_;
  std::optional<ComputedStyle> first_, second_;
};

// A style of which only this property matters.
std::shared_ptr<const ComputedStyle> only(const Animated& p, const ComputedStyle& s) {
  auto out = std::make_shared<ComputedStyle>();
  out->color = s.color;
  out->colorData = s.colorData;
  copy(p, s, *out);
  return out;
}

struct Rule {
  double duration = 0, delay = 0;
  Term easing;
  bool allowsDiscrete = false;
  bool isNamed = false;
  bool isThere = false;  // and takes time
};

// How the style says that a property is to change; the last one that names it counts.
struct Rules {
  std::vector<Rule> all;  // by property
  std::unordered_map<Atom, Rule> custom;
  Rule otherCustom;

  const Rule& of(const Animated& p) const {
    if (p.prop != Prop::Custom) return all[static_cast<size_t>(p.prop)];
    const auto it = custom.find(p.name);
    return it == custom.end() ? otherCustom : it->second;
  }
};
void rulesOf(const ComputedStyle& s, Rules& rules) {
  std::vector<Rule>& out = rules.all;
  out.assign(kPhysicalCount, {});
  rules.custom.clear();
  rules.otherCustom = {};
  const Terms& names = termsOf(s, Prop::TransitionProperty);
  if (names[0].isWord("none")) return;
  for (size_t i = 0; i < countOf(s, Prop::TransitionProperty); ++i) {
    Rule r;
    r.duration = nth(s, Prop::TransitionDuration, i).number;
    r.delay = nth(s, Prop::TransitionDelay, i).number;
    r.easing = nth(s, Prop::TransitionTimingFunction, i);
    r.allowsDiscrete = nth(s, Prop::TransitionBehavior, i).isWord("allow-discrete");
    r.isNamed = true;
    r.isThere = r.duration + std::max(0.0, r.delay) > 0;
    if (names[i * 2].isWord("all")) {
      out.assign(kPhysicalCount, r);
      rules.custom.clear();
      rules.otherCustom = r;
      continue;
    }
    const auto prop = propertyFromName(names[i * 2].text);
    if (prop == Prop::Custom) rules.custom[Atom(names[i * 2].text)] = r;
    if (!prop || *prop == Prop::Custom) continue;
    for (const Prop p : longhandsOf(*prop)) {
      const auto at = static_cast<size_t>(toPhysical(p, s.direction));
      if (at < out.size()) out[at] = r;
    }
  }
}

}  // namespace

bool Animator::concerns(const ComputedStyle& s) {
  if (!s.terms) return false;
  return !isInitial(s, Prop::AnimationName) || !isInitial(s, Prop::TransitionDuration) || !isInitial(s, Prop::TransitionDelay);
}

// ---- Events ----

void Animator::add(const Running& r, const char* type, double elapsed) {
  const Animation& a = *r.animation;
  if (events_.size() >= kMaxEvents || !a.target) return;
  events_.push_back({type, a.target, a.pseudo, a.name, elapsed / 1000, r.animation});
}

void Animator::tellPhase(Running& r) {
  const Animation& a = *r.animation;
  const Moment m = a.moment(now_);
  const Phase before = r.phase, after = m.phase;
  const Timing& t = a.timing;
  const double active = t.activeDuration(), first = std::clamp(-t.delay, 0.0, active);
  if (a.kind == Animation::Kind::Transition) {
    if (before == after) return;
    if (before == Phase::Idle && after != Phase::Idle) add(r, "transitionrun", first);
    if (after == Phase::Idle) {
      add(r, "transitioncancel", 0);
    } else if (after == Phase::Active) {
      add(r, "transitionstart", before == Phase::After ? active : first);
    } else if (after == Phase::After) {
      if (before != Phase::Active) add(r, "transitionstart", first);
      add(r, "transitionend", active);
    } else if (before != Phase::Idle) {
      if (before == Phase::After) add(r, "transitionstart", active);
      add(r, "transitionend", first);
    }
  } else {
    if (before == after) {
      if (after == Phase::Active && m.iteration != r.iteration) {
        const double next = m.iteration > r.iteration ? m.iteration : m.iteration + 1;
        add(r, "animationiteration", (next - t.iterationStart) * t.duration);
      }
    } else if (after == Phase::Idle) {
      if (before != Phase::After) add(r, "animationcancel", 0);
    } else if (after == Phase::Active) {
      add(r, "animationstart", before == Phase::After ? active : first);
    } else if (after == Phase::After) {
      if (before != Phase::Active) add(r, "animationstart", first);
      add(r, "animationend", active);
    } else if (before != Phase::Idle) {
      if (before == Phase::After) add(r, "animationstart", active);
      add(r, "animationend", first);
    }
  }
  r.phase = after;
  r.iteration = m.iteration;
}

void Animator::end(Running& r) {
  // It may have got to its end since the last frame.
  if (r.animation->state(now_) == Animation::State::Finished) tellPhase(r);
  const auto time = r.animation->time(now_);
  const Phase before = r.phase;
  r.animation->cancel(now_);
  r.phase = Phase::Idle;
  if (before == Phase::Idle || before == Phase::After) return;
  const double elapsed = std::max(0.0, time.value_or(0) - r.animation->timing.delay);
  add(r, r.animation->kind == Animation::Kind::Transition ? "transitioncancel" : "animationcancel", elapsed);
}

// ---- Time ----

bool Animator::tick(double now) {
  touched_.clear();
  const auto step = [&](Animation& a, const Transition* transition) {
    const Moment before = a.moment(now_);
    const bool wasPending = a.isPending();
    a.tick(now);
    const Moment after = a.moment(now);
    const bool isDifferent = before.phase != after.phase || before.progress != after.progress || before.iteration != after.iteration || (wasPending && before.progress);
    if (!isDifferent || !a.target || (!before.progress && !after.progress)) return;
    if (touched_.empty() || touched_.back().element != a.target || touched_.back().pseudo != a.pseudo) touched_.push_back({a.target, a.pseudo, {}});
    std::vector<Prop>& props = touched_.back().props;
    if (transition) return props.push_back(transition->prop.prop);
    for (const EffectFrame& f : a.frames) {
      for (const Declaration& d : f.block.list) props.push_back(d.prop);
    }
  };
  for (auto& [key, state] : states_) {
    for (auto& t : state.transitions) step(*t.animation, &t);
    for (auto& r : state.rules) step(*r.animation, nullptr);
  }
  for (auto& [key, list] : scripts_) {
    for (const auto& a : list) step(*a, nullptr);
  }
  now_ = now;
  const auto told = static_cast<std::ptrdiff_t>(events_.size());
  for (auto& [key, state] : states_) {
    for (auto& t : state.transitions) tellPhase(t);
    for (auto& r : state.rules) tellPhase(r);
    std::erase_if(state.transitions, [&](const Transition& t) {
      const auto s = t.animation->state(now_);
      return s == Animation::State::Finished || s == Animation::State::Idle;
    });
  }
  // Transitions come first, and older ones before newer ones.
  std::stable_sort(events_.begin() + told, events_.end(), [](const Event& a, const Event& b) {
    return std::pair(a.animation->kind, a.animation->id) < std::pair(b.animation->kind, b.animation->id);
  });
  // Those that are over and leave nothing behind.
  for (auto it = scripts_.begin(); it != scripts_.end();) {
    std::erase_if(it->second, [&](const auto& a) {
      const auto s = a->state(now_);
      return s == Animation::State::Idle || (s == Animation::State::Finished && !a->moment(now_).progress);
    });
    it = it->second.empty() ? scripts_.erase(it) : std::next(it);
  }
  return !touched_.empty();
}

std::optional<double> Animator::quietFor() const {
  std::optional<double> out;
  const auto look = [&](const Animation& a) {
    const auto q = a.quietFor(now_);
    if (q && (!out || *q < *out)) out = q;
  };
  for (const auto& [key, state] : states_) {
    for (const auto& t : state.transitions) look(*t.animation);
    for (const auto& r : state.rules) look(*r.animation);
  }
  for (const auto& [key, list] : scripts_) {
    for (const auto& a : list) look(*a);
  }
  return out;
}

// ---- Layouts ----

void Animator::beginLayout() {
  ++layout_;
  isInLayout_ = true;
}

void Animator::endLayout() {
  isInLayout_ = false;
  moved_.clear();
  // What is not shown any more has no animations either.
  for (auto it = states_.begin(); it != states_.end();) {
    State& s = it->second;
    // A new one would start from the last layout, so what that shows must be the plain style.
    if (s.seen == layout_ && !(s.transitions.empty() && s.rules.empty() && !scripts_.contains(it->first))) {
      ++it;
      continue;
    }
    if (s.seen != layout_) {
      for (auto& t : s.transitions) end(t);
      for (auto& r : s.rules) end(r);
    }
    it = states_.erase(it);
  }
}

void Animator::updateRules(State& state, const dom::Element& e, std::optional<PseudoElement> pseudo, const ComputedStyle& style, const Cascade& cascade) {
  std::vector<Running> old = std::move(state.rules);
  state.rules.clear();
  if (isInitial(style, Prop::AnimationName) && old.empty()) return;
  const size_t n = countOf(style, Prop::AnimationName);
  std::vector<Running> next;
  // From the last one, as that is the one which goes on if a name is there twice.
  for (size_t i = n; i-- > 0;) {
    const Term& name = nth(style, Prop::AnimationName, i);
    if (name.isWord("none") && !name.is(Kind::String)) continue;
    const auto rule = cascade.keyframes(name.text);
    if (!rule) continue;
    const bool isPaused = nth(style, Prop::AnimationPlayState, i).isWord("paused");
    const auto it = std::find_if(old.rbegin(), old.rend(), [&](const Running& r) { return r.animation && r.animation->name == name.text; });
    Running r;
    if (it != old.rend()) {
      r = std::exchange(*it, {});
    } else {
      r.animation = std::make_shared<Animation>(Animation::Kind::Rule);
      r.animation->target = &e;
      r.animation->pseudo = pseudo;
      r.animation->name = name.text;
    }
    Animation& a = *r.animation;
    a.timing = timingOf(style, i);
    a.composite = compositeOf(nth(style, Prop::AnimationComposition, i));
    a.easing = nth(style, Prop::AnimationTimingFunction, i);
    a.frames = framesOf(*rule, a.easing);
    if (it == old.rend()) {
      a.play(now_);
      if (isPaused) a.pause(now_);
      r.isPaused = isPaused;
    } else {
      a.timingChanged(now_);
      // Only if the style says something new, as a script may have had its say.
      if (std::exchange(r.isPaused, isPaused) != isPaused) isPaused ? a.pause(now_) : a.play(now_, false);
    }
    next.push_back(std::move(r));
  }
  for (Running& r : old) {
    if (r.animation) end(r);
  }
  std::reverse(next.begin(), next.end());
  state.rules = std::move(next);
}

void Animator::updateTransitions(State& state, const dom::Element& e, std::optional<PseudoElement> pseudo, const ComputedStyle& style, const Cascade& cascade) {
  const std::shared_ptr<const ComputedStyle> before = state.base;
  if (!before) return;
  const bool mayStart = !isInitial(style, Prop::TransitionDuration) || !isInitial(style, Prop::TransitionDelay);
  if (!mayStart && state.transitions.empty()) return;
  static thread_local Rules rules;
  rulesOf(style, rules);

  // Those that run, but should not.
  std::erase_if(state.transitions, [&](Transition& t) {
    const Rule& rule = rules.of(t.prop);
    // What it holds may be something else by now.
    ComputedStyle unused;
    const bool isGone = t.prop.prop == Prop::Custom && !rule.allowsDiscrete && !mix(t.prop, *t.from, *t.to, 0.5, unused, cascade);
    if (!isGone && rule.isNamed && (rule.isThere || isSame(t.prop, *t.to, style))) return false;
    end(t);
    return true;
  });
  if (!mayStart) return;

  const auto look = [&](const Animated& p) {
    const Rule& rule = rules.of(p);
    if (!rule.isThere) return;
    const auto it = std::find_if(state.transitions.begin(), state.transitions.end(), [&](const Transition& t) { return t.prop == p; });
    const bool isRunning = it != state.transitions.end();
    if (isSame(p, isRunning ? *it->to : *before, style)) return;
    // From where it is right now.
    auto from = only(p, *before);
    if (isRunning) {
      auto now = std::make_shared<ComputedStyle>(*it->from);
      const Moment m = it->animation->moment(now_);
      if (m.progress) mix(p, *it->from, *it->to, *m.progress, *now, cascade);
      from = m.phase == Phase::After ? it->to : std::move(now);
    }
    ComputedStyle unused;
    if (isSame(p, *from, style) || (!mix(p, *from, style, 0.5, unused, cascade) && !rule.allowsDiscrete)) {
      if (isRunning) {
        end(*it);
        state.transitions.erase(it);
      }
      return;
    }
    Transition t;
    t.prop = p;
    t.from = from;
    t.to = only(p, style);
    t.reversed = from;
    t.animation = std::make_shared<Animation>(Animation::Kind::Transition);
    Animation& a = *t.animation;
    a.target = &e;
    a.pseudo = pseudo;
    a.name = p.prop == Prop::Custom ? p.name.str() : std::string(nameOf(p.prop));
    a.timing.delay = rule.delay;
    a.timing.duration = rule.duration;
    a.timing.easing = rule.easing;
    a.timing.fill = Timing::Fill::Backwards;
    if (isRunning) {
      // Turning back takes as long as it took to get there.
      if (isSame(p, *it->reversed, style) && it->animation->moment(now_).phase != Phase::After) {
        const double done = it->animation->moment(now_).progress.value_or(0);
        t.factor = std::clamp(std::abs(done * it->factor + 1 - it->factor), 0.0, 1.0);
        t.reversed = it->to;
        a.timing.duration *= t.factor;
        if (a.timing.delay < 0) a.timing.delay *= t.factor;
      }
      end(*it);
      state.transitions.erase(it);
    }
    a.play(now_);
    state.transitions.push_back(std::move(t));
  };
  for (size_t i = 0; i < kPhysicalCount; ++i) {
    if (isAnimatable(static_cast<Prop>(i))) look({static_cast<Prop>(i)});
  }
  if (!hasSameCustoms(*before, style)) {
    for (const auto& [name, rule] : rules.custom) look({Prop::Custom, name});
    if (rules.otherCustom.isThere) {
      for (const auto& [name, rule] : cascade.registry().rules()) {
        if (!rules.custom.contains(name)) look({Prop::Custom, name});
      }
    }
  }
  std::sort(state.transitions.begin(), state.transitions.end(), [](const Transition& a, const Transition& b) { return a.animation->id < b.animation->id; });
}

ComputedStyle Animator::apply(const dom::Element& e, std::optional<PseudoElement> pseudo, ComputedStyle style, const Cascade& cascade) {
  const Key key = keyOf(&e, pseudo);
  auto it = states_.empty() ? states_.end() : states_.find(key);
  if (isInLayout_ && (it != states_.end() || concerns(style))) {
    if (it == states_.end()) {
      it = states_.emplace(key, State()).first;
      if (!wasMoved(e)) it->second.base = previous_(e, pseudo);
    }
    State& s = it->second;
    s.seen = layout_;
    updateTransitions(s, e, pseudo, style, cascade);
    updateRules(s, e, pseudo, style, cascade);
    s.base = std::make_shared<const ComputedStyle>(style);
  }
  const auto scripts = scripts_.empty() ? scripts_.end() : scripts_.find(key);
  if (it == states_.end() && scripts == scripts_.end()) return style;

  ComputedStyle values = style;
  std::vector<Animated> changed;
  if (it != states_.end()) {
    for (const Transition& t : it->second.transitions) {
      const Moment m = t.animation->moment(now_);
      if (!m.progress) continue;
      mix(t.prop, *t.from, *t.to, *m.progress, values, cascade);
      changed.push_back(t.prop);
    }
  }
  const auto sample = [&](const Animation& a) {
    const Moment m = a.moment(now_);
    if (!m.progress || a.frames.empty()) return;
    const ComputedStyle under = values;
    Sampler(a, m, under, cascade).sample(values, changed);
  };
  if (it != states_.end()) {
    for (const Running& r : it->second.rules) sample(*r.animation);
  }
  if (scripts != scripts_.end()) {
    for (const auto& a : scripts->second) sample(*a);
  }
  if (std::any_of(changed.begin(), changed.end(), [](const Animated& a) { return hasDependents(a.prop); })) values = cascade.over(values, changed);
  // What is not shown has no animations, unless they are what keeps it there.
  if (isInLayout_ && it != states_.end() && style.display == Display::None && values.display == Display::None &&
      std::find(changed.begin(), changed.end(), Animated{Prop::Display}) == changed.end()) {
    it->second.seen = 0;
  }
  return values;
}

// ---- For scripts ----

void Animator::changed(const std::shared_ptr<Animation>& a) {
  if (a->kind != Animation::Kind::Script) return;
  for (auto it = scripts_.begin(); it != scripts_.end();) {
    std::erase(it->second, a);
    it = it->second.empty() ? scripts_.erase(it) : std::next(it);
  }
  if (!a->target || a->state(now_) == Animation::State::Idle) return;
  auto& list = scripts_[keyOf(a->target, a->pseudo)];
  list.insert(std::upper_bound(list.begin(), list.end(), a, [](const auto& x, const auto& y) { return x->id < y->id; }), a);
}

void Animator::removed(const dom::Node& node) {
  constexpr size_t kMaxMoved = 10'000;
  if (node.firstChild() || dom::asElement(&node)) {
    if (moved_.size() < kMaxMoved) moved_.insert(&node);
  }
  for (auto& [key, s] : states_) {
    if (key.first != &node && !node.contains(*key.first)) continue;
    for (auto& t : s.transitions) end(t);
    for (auto& r : s.rules) end(r);
    s.transitions.clear();
    s.rules.clear();
    s.base.reset();
  }
}

bool Animator::wasMoved(const dom::Element& e) const {
  if (moved_.empty()) return false;
  for (const dom::Node* n = &e; n; n = n->parent()) {
    if (moved_.contains(n)) return true;
  }
  return false;
}

void Animator::forget(const dom::Element* e) {
  std::erase_if(states_, [&](const auto& s) { return s.first.first == e; });
  std::erase_if(scripts_, [&](const auto& s) { return s.first.first == e; });
}

std::vector<std::shared_ptr<Animation>> Animator::animations(const dom::Element* e) const {
  std::vector<std::shared_ptr<Animation>> out;
  const auto add = [&](const std::shared_ptr<Animation>& a) {
    if (e && a->target != e) return;
    const auto s = a->state(now_);
    if (s != Animation::State::Idle && (s != Animation::State::Finished || a->moment(now_).progress)) out.push_back(a);
  };
  for (const auto& [key, state] : states_) {
    for (const auto& t : state.transitions) add(t.animation);
  }
  for (const auto& [key, state] : states_) {
    for (const auto& r : state.rules) add(r.animation);
  }
  for (const auto& [key, list] : scripts_) {
    for (const auto& a : list) add(a);
  }
  // Those of one element are in the right order already, but elements are not.
  std::map<Key, uint64_t> oldest;
  for (const auto& a : out) {
    if (a->kind != Animation::Kind::Rule) continue;
    uint64_t& id = oldest.try_emplace(keyOf(a->target, a->pseudo), a->id).first->second;
    id = std::min(id, a->id);
  }
  const auto place = [&](const auto& a) { return std::pair(a->kind, a->kind == Animation::Kind::Rule ? oldest.at(keyOf(a->target, a->pseudo)) : a->id); };
  std::stable_sort(out.begin(), out.end(), [&](const auto& a, const auto& b) { return place(a) < place(b); });
  return out;
}

}  // namespace twb::css
