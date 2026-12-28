#pragma once

#include <functional>
#include <memory>
#include <vector>

#include "ipc/cache_messages.h"

namespace twb::bindings {

// What comes back from one call. Both run on the thread of the context that has called, each as a task of its own,
// and never during the call. Nothing comes any more once that context has ended.
struct CacheHandler {
  std::function<void(std::shared_ptr<const ipc::CacheFound>)> onFound;  // each result, in order
  std::function<void(const ipc::CacheAnswer&)> onAnswer;                // once, at the end
};

// The way of a document or worker to its caches in the browser process. Whoever implements it fills in the request
// numbers and the origin, asks for more results after each batch, and releases a cache that was opened for a context
// that has ended meanwhile. None of the calls waits.
class CacheClient {
 public:
  virtual ~CacheClient() = default;
  virtual void call(ipc::CacheCall m, CacheHandler handler) = 0;
  // All of one put(): at least one, and at most kMaxCachePut. `count` is filled in, too.
  virtual void put(std::vector<ipc::CachePut> entries, CacheHandler handler) = 0;
  // Once for each Open that has succeeded, when the object for it is gone. May be called while the context ends.
  virtual void release(ipc::CacheId cache) = 0;
};

}  // namespace twb::bindings
