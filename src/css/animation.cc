#include "css/animation.h"

#include <algorithm>
#include <cmath>
#include <limits>

namespace twb::css {

uint64_t Animation::last_ = 0;

Moment momentAt(const Timing& t, std::optional<double> time, bool isBackwards) {
  Moment m;
  if (!time) return m;
  const double active = t.activeDuration(), end = t.end();
  const double begins = std::clamp(t.delay, 0.0, end), ends = std::clamp(t.delay + active, 0.0, end);
  using Fill = Timing::Fill;
  double at = 0;
  if (*time < begins || (isBackwards && *time == begins)) {
    m.phase = Phase::Before;
    if (t.fill != Fill::Backwards && t.fill != Fill::Both) return m;
    at = std::max(*time - t.delay, 0.0);
  } else if (*time > ends || (!isBackwards && *time == ends)) {
    m.phase = Phase::After;
    m.iteration = std::max(0.0, std::ceil(t.iterationStart + t.iterations) - 1);
    if (t.fill != Fill::Forwards && t.fill != Fill::Both) return m;
    at = std::max(std::min(*time - t.delay, active), 0.0);
  } else {
    m.phase = Phase::Active;
    at = *time - t.delay;
  }

  double overall = t.duration == 0 ? (m.phase == Phase::Before ? 0 : t.iterations) : at / t.duration;
  overall += t.iterationStart;
  double simple = std::isinf(overall) ? std::fmod(t.iterationStart, 1) : std::fmod(overall, 1);
  // The end of one iteration rather than the start of the next.
  if (simple == 0 && m.phase != Phase::Before && at == active && t.iterations != 0) simple = 1;
  m.iteration = m.phase == Phase::After && std::isinf(t.iterations) ? std::numeric_limits<double>::infinity()
                : simple == 1                                       ? std::floor(overall) - 1
                                                                    : std::floor(overall);
  using Way = Timing::Direction;
  bool goesBack = t.direction == Way::Reverse;
  if (t.direction == Way::Alternate || t.direction == Way::AlternateReverse) {
    const double d = m.iteration + (t.direction == Way::AlternateReverse ? 1 : 0);
    goesBack = !std::isinf(d) && std::fmod(d, 2) != 0;
  }
  const double directed = goesBack ? 1 - simple : simple;
  m.isBefore = (m.phase == Phase::Before && !goesBack) || (m.phase == Phase::After && goesBack);
  m.progress = ease(t.easing, directed, m.isBefore);
  return m;
}

std::optional<double> Animation::runningTime(double now) const {
  if (!start_) return std::nullopt;
  return (now - *start_) * rate_;
}

std::optional<double> Animation::time(double now) const { return hold_ ? hold_ : runningTime(now); }

Animation::State Animation::state(double now) const {
  const auto t = time(now);
  if (!t && pending_ == Pending::None) return State::Idle;
  if (pending_ == Pending::Pause || (!start_ && pending_ != Pending::Play)) return State::Paused;
  const double r = rate();
  if (t && ((r > 0 && *t >= timing.end()) || (r < 0 && *t <= 0))) return State::Finished;
  return State::Running;
}

void Animation::updateFinished(bool didSeek, double now) {
  const auto at = didSeek ? time(now) : runningTime(now);
  const double end = timing.end();
  if (at && start_ && pending_ == Pending::None) {
    if (rate_ > 0 && *at >= end) {
      hold_ = didSeek ? *at : std::max(previous_.value_or(end), end);
    } else if (rate_ < 0 && *at <= 0) {
      hold_ = didSeek ? *at : std::min(previous_.value_or(0), 0.0);
    } else if (rate_ != 0) {
      if (didSeek && hold_) start_ = now - *hold_ / rate_;
      hold_.reset();
    }
  }
  previous_ = time(now);
  const bool isDone = state(now) == State::Finished;
  if (isDone != std::exchange(isFinished_, isDone)) tell(isDone ? Change::Finished : Change::Resumed);
}

bool Animation::play(double now, bool rewinds) {
  const bool wasPausing = pending_ == Pending::Pause;
  const double r = rate(), end = timing.end();
  const auto at = time(now);
  std::optional<double> to;
  if (r >= 0 && rewinds && (!at || *at < 0 || *at >= end)) {
    to = 0;
  } else if (r < 0 && rewinds && (!at || *at <= 0 || *at > end)) {
    if (std::isinf(end)) return false;
    to = end;
  } else if (r == 0 && !at) {
    to = 0;
  }
  if (to) hold_ = to;
  if (hold_) start_.reset();
  if (!hold_ && !wasPausing && !pendingRate_) return true;
  pending_ = Pending::Play;
  updateFinished(false, now);
  return true;
}

bool Animation::pause(double now) {
  if (pending_ == Pending::Pause || state(now) == State::Paused) return true;
  if (!time(now)) {
    if (rate() < 0 && std::isinf(timing.end())) return false;
    hold_ = rate() >= 0 ? 0 : timing.end();
  }
  pending_ = Pending::Pause;
  updateFinished(false, now);
  return true;
}

void Animation::tick(double now) {
  if (pending_ == Pending::Play) {
    pending_ = Pending::None;
    if (hold_) {
      applyRate();
      start_ = rate_ == 0 ? now : now - *hold_ / rate_;
      if (rate_ != 0) hold_.reset();
    } else if (start_ && pendingRate_) {
      const double at = (now - *start_) * rate_;
      applyRate();
      if (rate_ == 0) hold_ = at;
      start_ = rate_ == 0 ? now : now - at / rate_;
    }
    tell(Change::Ready);
  } else if (pending_ == Pending::Pause) {
    pending_ = Pending::None;
    if (start_ && !hold_) hold_ = (now - *start_) * rate_;
    applyRate();
    start_.reset();
    tell(Change::Ready);
  }
  updateFinished(false, now);
}

bool Animation::finish(double now) {
  const double r = rate(), end = timing.end();
  if (r == 0 || (r > 0 && std::isinf(end))) return false;
  applyRate();
  const double to = rate_ > 0 ? end : 0;
  seek(to, now);
  if (!start_) start_ = now - to / rate_;
  if (pending_ == Pending::Pause) hold_.reset();
  if (std::exchange(pending_, Pending::None) != Pending::None) tell(Change::Ready);
  updateFinished(true, now);
  return true;
}

bool Animation::reverse(double now) {
  const auto before = pendingRate_;
  pendingRate_ = -rate();
  if (play(now)) return true;
  pendingRate_ = before;
  return false;
}

void Animation::cancel(double now) {
  const bool wasIdle = state(now) == State::Idle;
  pending_ = Pending::None;
  applyRate();
  start_.reset();
  hold_.reset();
  previous_.reset();
  isFinished_ = false;
  if (!wasIdle) tell(Change::Cancelled);
}

void Animation::seek(double to, double now) {
  if (hold_ || !start_ || rate_ == 0) {
    hold_ = to;
  } else {
    start_ = now - to / rate_;
  }
  previous_.reset();
}

void Animation::setTime(std::optional<double> to, double now) {
  if (!to) return;
  seek(*to, now);
  if (pending_ == Pending::Pause) {
    hold_ = to;
    applyRate();
    start_.reset();
    pending_ = Pending::None;
    tell(Change::Ready);
  }
  updateFinished(true, now);
}

void Animation::setStartTime(std::optional<double> start, double now) {
  const auto before = time(now);
  applyRate();
  start_ = start;
  if (!start) {
    hold_ = before;
  } else if (rate_ != 0) {
    hold_.reset();
  }
  if (std::exchange(pending_, Pending::None) != Pending::None) tell(Change::Ready);
  updateFinished(true, now);
}

void Animation::setRate(double rate, double now) {
  pendingRate_.reset();
  const auto before = time(now);
  rate_ = rate;
  if (before) setTime(before, now);
}

void Animation::updateRate(double rate, double now) {
  const State before = state(now);
  pendingRate_ = rate;
  if (pending_ != Pending::None) return;
  if (before == State::Idle || before == State::Paused) return applyRate();
  if (before == State::Finished) {
    const auto at = runningTime(now);
    start_ = rate == 0 ? now : now - at.value_or(0) / rate;
    applyRate();
    return updateFinished(true, now);
  }
  play(now, false);
}

std::optional<double> Animation::quietFor(double now) const {
  if (isPending()) return 0;
  if (state(now) != State::Running || rate_ == 0) return std::nullopt;
  const Moment m = moment(now);
  if (m.phase == Phase::Active) return 0;
  const double at = *time(now);
  const double next = rate_ > 0 ? (m.phase == Phase::Before ? timing.delay : timing.end())
                                : (m.phase == Phase::After ? timing.delay + timing.activeDuration() : 0);
  return std::max(0.0, (next - at) / rate_);
}

}  // namespace twb::css
