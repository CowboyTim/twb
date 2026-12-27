#pragma once

#include <memory>

#include "bindings/context.h"
#include "bindings/messages.h"

// Scripts on a thread of their own. The Worker is what those see who have started one. The worker
// itself has a Context like a page, but another global object and no document to speak of.
namespace twb::bindings {

class Worker final : public EventTarget {
 public:
  using EventTarget::EventTarget;
  void trace(js::Tracer& t) override;

  MessagePort* port = nullptr;  // null once it was stopped
  uint32_t fetch = 0;           // while its script is loading
  uint32_t running = 0;         // the number that the client has given it
};

// A shared worker: the one who has started it. Pages connect to it with ports, which the worker gets through `connect`.
class SharedWorker final : public EventTarget {
 public:
  using EventTarget::EventTarget;
  void trace(js::Tracer& t) override;

  MessagePort* port = nullptr;  // the one of the page that has made it
};

// Runs the script that a worker was made for. This is the first thing that happens in its context.
void runWorker(Context& c, const WorkerSetup& setup);
// A page has connected to the shared worker of this context, with `end`. The worker's `connect` event follows once its script has run.
void acceptConnection(Context& c, std::shared_ptr<PortEnd> end);
// The host of a shared worker, in the context of its empty page: loads the script as new Worker() does, and starts it. `started`
// gets the number of the worker, or 0 if it cannot be started. `handler` tells how it goes on.
void startSharedWorker(Context& c, const SharedRequest& request, WorkerHandler handler, std::function<void(uint32_t)> started);

}  // namespace twb::bindings
