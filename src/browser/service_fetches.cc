#include "browser/service_fetches.h"

#include <vector>

namespace twb::browser {
namespace {

// The size of a body, as Bytes keeps it: the length of the small string, or of the one shared blob.
size_t sizeOf(const ipc::Bytes& b) { return b.large.empty() ? b.small.size() : static_cast<size_t>(b.large[0].size); }

bool isResult(ipc::ServiceFetchResult result) { return static_cast<uint8_t>(result) <= static_cast<uint8_t>(ipc::ServiceFetchResult::kLast); }

// What the asker is told when the worker fails before its answer. A navigation of a tab goes to the network unless it has
// a body, as after a timeout. Otherwise a request that was never sent, and has no body, goes to the network too.
ipc::ServiceFetchResult failureOf(bool isNavigation, bool sent, bool hasBody) {
  if (isNavigation) return hasBody ? ipc::ServiceFetchResult::Error : ipc::ServiceFetchResult::Network;
  return !sent && !hasBody ? ipc::ServiceFetchResult::Network : ipc::ServiceFetchResult::Error;
}

}  // namespace

bool ServiceFetches::mayOpen(FetchAsker asker) const {
  if (askers_.count(asker)) return false;
  const auto count = perProcess_.find(asker.process);
  return asker.process == 0 || count == perProcess_.end() || count->second < ipc::kMaxServiceFetches;
}

std::optional<int64_t> ServiceFetches::nextTimer() const {
  std::optional<int64_t> next;
  for (const auto& [number, e] : events_) {
    if (!e.isNavigation || !e.sent || e.answered || e.stopped) continue;
    const int64_t at = e.sentAt + kNavigationFetchTimeoutMs;
    if (!next || at < *next) next = at;
  }
  return next;
}

bool ServiceFetches::open(FetchAsker asker, VersionId version, uint32_t event, bool isNavigation, bool hasBody) {
  if (event == 0 || events_.count(event) || !mayOpen(asker)) return false;
  Event e;
  e.version = version;
  e.asker = asker;
  e.isNavigation = isNavigation;
  e.hasBody = hasBody;
  events_.emplace(event, std::move(e));
  askers_[asker] = event;
  if (asker.process != 0) ++perProcess_[asker.process];
  return true;
}

void ServiceFetches::sent(uint32_t event, Time now) {
  const auto it = events_.find(event);
  if (it == events_.end() || it->second.sent) return;
  Event& e = it->second;
  e.sent = true;
  e.sentAt = now.steady;
  // Cancelled before it was sent: the worker is told to stop as soon as it has the event.
  if (e.stopped) host_.toWorker(e.version, ipc::StopServiceFetch{event});
}

void ServiceFetches::refused(uint32_t event) {
  const auto it = events_.find(event);
  if (it == events_.end()) return;
  Event& e = it->second;
  // A refused event was never sent, so a request without a body goes to the network.
  if (!e.answered) answerFailure(e, failureOf(e.isNavigation, e.sent, e.hasBody));
  dropAsker(e);
  events_.erase(it);
}

void ServiceFetches::versionGone(VersionId version) {
  std::vector<uint32_t> gone;
  for (const auto& [number, e] : events_) {
    if (e.version == version) gone.push_back(number);
  }
  for (const uint32_t number : gone) {
    const auto it = events_.find(number);
    if (it == events_.end()) continue;
    Event& e = it->second;
    if (!e.answered) answerFailure(e, failureOf(e.isNavigation, e.sent, e.hasBody));
    else if (e.isResponse && !e.ended && e.askerLive) endAsker(e, false);
    dropAsker(e);
    events_.erase(it);
  }
}

void ServiceFetches::cancel(FetchAsker asker) {
  const auto it = askers_.find(asker);
  if (it == askers_.end()) return;
  const uint32_t number = it->second;
  Event& e = events_.at(number);
  dropAsker(e);
  stop(number, e);
}

void ServiceFetches::processGone(uint32_t process) {
  std::vector<FetchAsker> gone;
  for (const auto& [asker, number] : askers_) {
    if (asker.process == process) gone.push_back(asker);
  }
  for (const FetchAsker& asker : gone) cancel(asker);
}

bool ServiceFetches::fromAsker(FetchAsker asker, const ipc::ServiceFetchUsed&) {
  const auto it = askers_.find(asker);
  // A piece that the asker used after it was cancelled, or after its end, is late: it is ignored.
  if (it == askers_.end()) return true;
  const uint32_t number = it->second;
  Event& e = events_.at(number);
  if (e.pendingToAsker == 0) return false;  // used a piece that was never sent
  --e.pendingToAsker;
  --e.pendingFromWorker;
  host_.toWorker(e.version, ipc::ServicePieceUsed{number});
  return true;
}

bool ServiceFetches::fromWorker(VersionId version, ipc::ServiceFetchAnswer m) {
  const auto it = events_.find(m.number);
  if (it == events_.end() || it->second.version != version || !it->second.sent) return false;
  Event& e = it->second;
  if (e.stopped) return true;  // answered by the timeout, or cancelled: late
  if (e.answered || !isResult(m.result)) return false;
  // Only a response has a head; the other answers carry nothing.
  if (m.result == ipc::ServiceFetchResult::Response) {
    if (sizeOf(m.head) > ipc::kMaxServiceFetchHead) return false;
  } else {
    m.head = ipc::Bytes{};
  }
  e.answered = true;
  e.isResponse = m.result == ipc::ServiceFetchResult::Response;
  if (e.askerLive) {
    host_.toAsker(e.asker, ipc::ServiceFetchAnswer{e.asker.request, m.result, std::move(m.head)});
  }
  // Nothing follows a failure for the asker, so it is done with its request now.
  if (!e.isResponse) dropAsker(e);
  return true;
}

bool ServiceFetches::fromWorker(VersionId version, ipc::ServiceFetchData m) {
  const auto it = events_.find(m.number);
  if (it == events_.end() || it->second.version != version || !it->second.sent) return false;
  Event& e = it->second;
  if (!e.answered || !e.isResponse || e.ended) return false;
  if (sizeOf(m.data) > ipc::kMaxServiceFetchPiece) return false;
  if (e.pendingFromWorker >= ipc::kServiceFetchWindow) return false;
  ++e.pendingFromWorker;
  // A stopped fetch takes its pieces but passes none on; the worker has been told to stop and does not wait for them.
  if (!e.askerLive || e.stopped) return true;
  ++e.pendingToAsker;
  host_.toAsker(e.asker, ipc::ServiceFetchData{e.asker.request, std::move(m.data)});
  return true;
}

bool ServiceFetches::fromWorker(VersionId version, const ipc::ServiceFetchEnd& m) {
  const auto it = events_.find(m.number);
  if (it == events_.end() || it->second.version != version || !it->second.sent) return false;
  Event& e = it->second;
  if (!e.answered || !e.isResponse || e.ended) return false;
  e.ended = true;
  if (!e.askerLive || e.stopped) return true;
  // The asker is over with the end: a piece it uses later is late, and the worker needs no ServicePieceUsed after it.
  endAsker(e, m.isOk);
  dropAsker(e);
  return true;
}

bool ServiceFetches::eventDone(VersionId version, uint32_t event) {
  const auto it = events_.find(event);
  if (it == events_.end() || it->second.version != version || !it->second.sent) return false;
  Event& e = it->second;
  // The worker has finished without an answer: that is an error. A response without its end is ended with an error.
  if (!e.answered) {
    if (e.askerLive && !e.stopped) answerFailure(e, failureOf(e.isNavigation, e.sent, e.hasBody));
  } else if (e.isResponse && !e.ended) {
    e.ended = true;
    if (e.askerLive && !e.stopped) endAsker(e, false);
  }
  dropAsker(e);
  events_.erase(it);
  return true;
}

void ServiceFetches::timePasses(Time now) {
  std::vector<uint32_t> late;
  for (const auto& [number, e] : events_) {
    if (e.isNavigation && e.sent && !e.answered && !e.stopped && now.steady - e.sentAt >= kNavigationFetchTimeoutMs) {
      late.push_back(number);
    }
  }
  for (const uint32_t number : late) {
    Event& e = events_.at(number);
    // The page has waited long enough: a request without a body goes to the network, and one with a body fails.
    e.answered = true;
    if (e.askerLive) answerFailure(e, failureOf(true, true, e.hasBody));
    stop(number, e);
  }
}

void ServiceFetches::dropAsker(Event& e) {
  if (!e.askerLive) return;
  e.askerLive = false;
  askers_.erase(e.asker);
  if (e.asker.process != 0) {
    const auto count = perProcess_.find(e.asker.process);
    if (count != perProcess_.end() && --count->second == 0) perProcess_.erase(count);
  }
}

void ServiceFetches::answerFailure(Event& e, ipc::ServiceFetchResult result) {
  e.answered = true;
  if (!e.askerLive) return;
  ipc::ServiceFetchAnswer answer;
  answer.number = e.asker.request;
  answer.result = result;
  host_.toAsker(e.asker, std::move(answer));
  // Nothing follows a failure: the asker is done with it.
  dropAsker(e);
}

void ServiceFetches::endAsker(Event& e, bool isOk) {
  ipc::ServiceFetchEnd end;
  end.number = e.asker.request;
  end.isOk = isOk;
  host_.toAsker(e.asker, std::move(end));
}

void ServiceFetches::stop(uint32_t number, Event& e) {
  if (e.stopped) return;
  e.stopped = true;
  dropAsker(e);
  if (e.sent) host_.toWorker(e.version, ipc::StopServiceFetch{number});
}

}  // namespace twb::browser
