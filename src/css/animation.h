#pragma once

#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <vector>

#include "css/mix.h"
#include "css/parser.h"
#include "css/style_engine.h"
#include "css/terms.h"

// How animations run, whether they come from a stylesheet or a script.
// https://www.w3.org/TR/web-animations-1/
// All times are milliseconds; those called `now` are of the page.

namespace twb::css {

struct Timing {
  enum class Direction : uint8_t { Normal, Reverse, Alternate, AlternateReverse };
  enum class Fill : uint8_t { None, Forwards, Backwards, Both };

  double delay = 0, endDelay = 0, duration = 0, iterationStart = 0, iterations = 1;
  Direction direction = Direction::Normal;
  Fill fill = Fill::None;
  Term easing = Term::word("linear");
  bool isAutoDuration = false, isAutoFill = false;  // for scripts that ask

  double activeDuration() const { return duration == 0 || iterations == 0 ? 0 : duration * iterations; }
  double end() const { return std::max(0.0, delay + activeDuration() + endDelay); }
};

enum class Phase : uint8_t { Idle, Before, Active, After };

// Where an animation is.
struct Moment {
  Phase phase = Phase::Idle;
  std::optional<double> progress;  // none: it has no effect
  double iteration = 0;            // the current one
  bool isBefore = false;           // for timing functions that jump
};
Moment momentAt(const Timing& timing, std::optional<double> time, bool isBackwards);

// What an element looks like at one point of an animation.
struct EffectFrame {
  double offset = 0;
  Term easing = Term::word("linear");  // up to the next one
  std::optional<Composite> composite;
  DeclarationBlock block;
};

class Animation {
 public:
  enum class Kind : uint8_t { Transition, Rule, Script };
  enum class State : uint8_t { Idle, Running, Paused, Finished };
  enum class Change : uint8_t { Ready, Finished, Resumed, Cancelled };  // Resumed: after it was finished

  explicit Animation(Kind k) : kind(k), id(++last_) {}

  const Kind kind;
  const uint64_t id;  // later ones have a larger one

  // ---- What it does ----
  const dom::Element* target = nullptr;  // null: nothing
  std::optional<PseudoElement> pseudo;
  Timing timing;
  std::vector<EffectFrame> frames;  // by offset
  Composite composite = Composite::Replace;
  Term easing = Term::word("linear");  // up to the first frame
  std::string name;  // of the rule or property

  // ---- When ----
  std::optional<double> time(double now) const;
  State state(double now) const;
  bool isPending() const { return pending_ != Pending::None; }
  std::optional<double> startTime() const { return start_; }
  double rate() const { return pendingRate_.value_or(rate_); }  // that is wanted
  double currentRate() const { return rate_; }
  Moment moment(double now) const { return momentAt(timing, time(now), rate_ < 0); }

  // Return false if that is impossible, as there is no end.
  bool play(double now, bool rewinds = true);
  bool pause(double now);
  bool finish(double now);
  bool reverse(double now);
  void cancel(double now);
  void setTime(std::optional<double> time, double now);
  void setStartTime(std::optional<double> start, double now);
  void setRate(double rate, double now);
  void updateRate(double rate, double now);
  void timingChanged(double now) { updateFinished(false, now); }

  // A frame begins.
  void tick(double now);
  // How long nothing will happen from now on. Nothing if that is for ever.
  std::optional<double> quietFor(double now) const;

  std::function<void(Change)> onChange;  // for scripts that look at it
  // The object that they see. Kept by whoever made it.
  void* object = nullptr;

 private:
  enum class Pending : uint8_t { None, Play, Pause };

  std::optional<double> runningTime(double now) const;
  void applyRate() {
    if (pendingRate_) rate_ = *std::exchange(pendingRate_, std::nullopt);
  }
  void seek(double time, double now);
  void updateFinished(bool didSeek, double now);
  void tell(Change c) {
    if (onChange) onChange(c);
  }

  std::optional<double> start_, hold_, previous_, pendingRate_;
  double rate_ = 1;
  Pending pending_ = Pending::None;
  bool isFinished_ = false;
  static uint64_t last_;
};

}  // namespace twb::css
