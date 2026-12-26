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

// Runs the script that a worker was made for. This is the first thing that happens in its context.
void runWorker(Context& c, const WorkerSetup& setup);

}  // namespace twb::bindings
