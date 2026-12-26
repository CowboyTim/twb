#pragma once

#include <map>
#include <memory>
#include <unordered_set>
#include <vector>

#include "css/animation.h"
#include "css/registry.h"

namespace twb::css {

// A property that has a value of its own for a while.
struct Animated {
  Prop prop{};
  Atom name{};  // of a custom one
  bool operator==(const Animated&) const = default;
};

// What the cascade can do for animations, for the element that it is at.
class Cascade {
 public:
  virtual ~Cascade() = default;
  // The style if these declarations were stronger than all but important ones, and the custom
  // properties among these had the values that they have in `values`.
  virtual ComputedStyle with(const DeclarationBlock& extra, const ComputedStyle& values, const std::vector<Animated>& props) const = 0;
  // The style if these properties had the values that they have in `values`. Others
  // may depend on them.
  virtual ComputedStyle over(const ComputedStyle& values, const std::vector<Animated>& props) const = 0;
  virtual const Registry& registry() const = 0;
  // Null if the custom property is not registered.
  virtual const PropertyRule* registration(const Atom& name) const = 0;
  virtual std::shared_ptr<const KeyframesRule> keyframes(const std::string& name) const = 0;
};

// The animations and transitions of a document.
class Animator {
 public:
  struct Event {
    std::string type;
    const dom::Element* target = nullptr;
    std::optional<PseudoElement> pseudo;
    std::string name;    // of the animation or the property
    double elapsed = 0;  // seconds
    std::shared_ptr<Animation> animation;
  };
  using PreviousStyle = std::function<std::shared_ptr<const ComputedStyle>(const dom::Element&, std::optional<PseudoElement>)>;

  // Where to find what an element looked like after the last layout.
  explicit Animator(PreviousStyle previous) : previous_(std::move(previous)) {}

  double now() const { return now_; }
  // A frame begins. Returns whether anything may look different now.
  bool tick(double now);
  // What looks different since the last frame.
  struct Touched {
    const dom::Element* element = nullptr;
    std::optional<PseudoElement> pseudo;
    std::vector<Prop> props;
  };
  const std::vector<Touched>& touched() const { return touched_; }
  // How long until the next frame is needed. Nothing if none is.
  std::optional<double> quietFor() const;
  bool hasEvents() const { return !events_.empty(); }
  std::vector<Event> takeEvents() { return std::exchange(events_, {}); }

  // Around a layout, which asks for the style of every element that is shown. Only then
  // do transitions and the animations of rules start and end.
  void beginLayout();
  void endLayout();
  ComputedStyle apply(const dom::Element& e, std::optional<PseudoElement> pseudo, ComputedStyle style, const Cascade& cascade);
  // Whether an element with this style may have transitions or animations of rules.
  static bool concerns(const ComputedStyle& style);

  // Something about an animation is different, or it is a new one of a script.
  void changed(const std::shared_ptr<Animation>& a);
  // Those that run or still have an effect: of one element, or of all. In the order in
  // which they are applied.
  std::vector<std::shared_ptr<Animation>> animations(const dom::Element* e) const;
  // A node was taken out of the tree. It may come back, but starts anew then.
  void removed(const dom::Node& node);
  // An element is about to go, for good.
  void forget(const dom::Element* e);
  bool isEmpty() const { return states_.empty() && scripts_.empty(); }

 private:
  using Key = std::pair<const dom::Element*, int>;  // 0, or 1 and more for pseudo elements
  struct Running {
    std::shared_ptr<Animation> animation;
    Phase phase = Phase::Idle;  // that the page has been told
    double iteration = 0;
    bool isPaused = false;  // by the style
  };
  struct Transition : Running {
    Animated prop;
    std::shared_ptr<const ComputedStyle> from, to;
    // For one that turns back: where the one before it came from, and how far that got.
    std::shared_ptr<const ComputedStyle> reversed;
    double factor = 1;
  };
  struct State {
    // Without animations.
    std::shared_ptr<const ComputedStyle> base;
    std::vector<Transition> transitions;
    std::vector<Running> rules;
    uint64_t seen = 0;
  };

  static Key keyOf(const dom::Element* e, std::optional<PseudoElement> p) { return {e, p ? 1 + static_cast<int>(*p) : 0}; }
  void updateRules(State& state, const dom::Element& e, std::optional<PseudoElement> pseudo, const ComputedStyle& style, const Cascade& cascade);
  void updateTransitions(State& state, const dom::Element& e, std::optional<PseudoElement> pseudo, const ComputedStyle& style, const Cascade& cascade);
  void tellPhase(Running& r);
  void end(Running& r);
  bool wasMoved(const dom::Element& e) const;
  void add(const Running& r, const char* type, double elapsed);

  PreviousStyle previous_;
  double now_ = 0;
  uint64_t layout_ = 0;
  bool isInLayout_ = false;
  std::map<Key, State> states_;
  std::unordered_set<const dom::Node*> moved_;  // since the last layout; only to compare with
  std::map<Key, std::vector<std::shared_ptr<Animation>>> scripts_;  // by age
  std::vector<Event> events_;
  std::vector<Touched> touched_;
};

}  // namespace twb::css
