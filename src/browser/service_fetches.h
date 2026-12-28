#pragma once

#include <cstddef>
#include <cstdint>
#include <map>
#include <optional>
#include <variant>

#include "browser/service_worker_state.h"
#include "ipc/service_fetch_messages.h"

namespace twb::browser {

// Who asks for a fetch: a page process, by the request number of its StartServiceFetch; or a tab, which is process 0 and
// has a number of its own. The pair is unique among the open fetches.
struct FetchAsker {
  uint32_t process = 0;
  uint32_t request = 0;
  auto operator<=>(const FetchAsker&) const = default;
};

// A navigation of a tab that the worker has not answered this long after the event was sent goes to the network.
inline constexpr int64_t kNavigationFetchTimeoutMs = 30'000;

// The open `fetch` events of a session: which asker waits for which event of which worker, and the messages between
// them. The bodies and heads are passed on as they are, without being decoded. The events themselves are sent by
// ServiceWorkers, through the life cycle of the state; this class is told when they are sent.
//
// A call from a worker or an asker that breaks the contract returns false; the caller ends that process. A message
// that is merely late (after a cancel, or after a timeout) is ignored, and returns true.
class ServiceFetches {
 public:
  using ToAsker = std::variant<ipc::ServiceFetchAnswer, ipc::ServiceFetchData, ipc::ServiceFetchEnd>;
  using ToWorker = std::variant<ipc::StopServiceFetch, ipc::ServicePieceUsed>;

  class Host {
   public:
    virtual ~Host() = default;
    // The message to the asker. Its number is set to the asker's request number here.
    virtual void toAsker(FetchAsker asker, ToAsker message) = 0;
    // The message to the worker of the version, for the event named in the message.
    virtual void toWorker(VersionId version, ToWorker message) = 0;
  };

  explicit ServiceFetches(Host& host) : host_(host) {}

  // An asker asks for an event of a version, which the caller numbers `event` (unused by any other event). The caller
  // sends the event later, and reports it with sent(). False: the asker already has an open fetch, or its process has
  // too many. A navigation is a fetch of a tab: its timeout runs from sent().
  bool open(FetchAsker asker, VersionId version, uint32_t event, bool isNavigation, bool hasBody);
  // The event went to the worker at `now`.
  void sent(uint32_t event, Time now);
  // The event will not run: the state refused it. It is answered as a failure, and forgotten.
  void refused(uint32_t event);
  // The version's worker is gone: all its events are answered as failures, and forgotten.
  void versionGone(VersionId version);
  // The asker is not waiting any more (cancelled, or its page or tab is gone). Nothing is sent to it.
  void cancel(FetchAsker asker);
  // Every asker of a process is gone.
  void processGone(uint32_t process);

  // Messages of the asker.
  bool fromAsker(FetchAsker asker, const ipc::ServiceFetchUsed& m);

  // Messages of the worker of `version`.
  bool fromWorker(VersionId version, ipc::ServiceFetchAnswer m);
  bool fromWorker(VersionId version, ipc::ServiceFetchData m);
  bool fromWorker(VersionId version, const ipc::ServiceFetchEnd& m);
  // The event is over: the worker has finished it. An answer without an end is ended, and nothing is answered late.
  bool eventDone(VersionId version, uint32_t event);

  // Navigations that the worker has not answered in time go to the network, and their events are stopped.
  void timePasses(Time now);
  // Whether `open` would take the asker: it has no open fetch, and its process has room.
  bool mayOpen(FetchAsker asker) const;
  // The steady time at which timePasses() has something to do, if a navigation waits for its answer.
  std::optional<int64_t> nextTimer() const;
  // Whether an event of this number is open.
  bool isOpen(uint32_t event) const { return events_.count(event) != 0; }
  // The number of open events, and of askers.
  size_t openEvents() const { return events_.size(); }
  size_t askers() const { return askers_.size(); }

 private:
  struct Event {
    VersionId version = 0;
    FetchAsker asker;
    bool isNavigation = false;
    bool hasBody = false;
    bool sent = false;
    int64_t sentAt = 0;   // steady time, for the timeout of a navigation
    bool answered = false;
    bool isResponse = false;
    bool ended = false;   // the worker has sent its end
    bool stopped = false; // nothing more goes to the asker, and the worker has been told
    bool askerLive = true;  // the asker is in askers_ and is waiting
    uint32_t pendingFromWorker = 0;  // pieces received from the worker and not yet used by the asker
    uint32_t pendingToAsker = 0;     // pieces forwarded to the asker and not yet used by it
  };

  // Forgets the asker of the event, once nothing more goes to it.
  void dropAsker(Event& event);
  // Answers the asker of the event as a failure, unless it has been answered; nothing follows it.
  void answerFailure(Event& event, ipc::ServiceFetchResult result);
  // Ends the response of the asker: an End with isOk.
  void endAsker(Event& event, bool isOk);
  // The event stops: the asker gets nothing more, and the worker is told to stop, once it has the event.
  void stop(uint32_t number, Event& event);

  Host& host_;
  std::map<uint32_t, Event> events_;
  std::map<FetchAsker, uint32_t> askers_;  // the event of each asker that waits
  std::map<uint32_t, uint32_t> perProcess_;  // askers_ of each page process
};

}  // namespace twb::browser
