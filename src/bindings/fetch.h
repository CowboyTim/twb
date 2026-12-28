#pragma once

#include "bindings/objects.h"

namespace twb::bindings {

// fetch() and the requests of cache.add() and addAll(). A cache's request asks the network for what an opaque answer holds
// back, so that a put of it keeps the same (see fetch.cc).
js::Value fetchRequest(Context& c, js::Value input, js::Value init, bool isForCache);

// The Response of a fetch event's request body and head is made in fetch_event.cc; this is what those two share.
bool hasNoBodyStatus(uint32_t status);

}  // namespace twb::bindings
