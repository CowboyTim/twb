#pragma once

#include <map>
#include <memory>
#include <set>
#include <vector>

#include "bindings/cache_client.h"
#include "bindings/wrapper.h"
#include "js/heap.h"

// The Cache API as a page or worker sees it: `caches`, its CacheStorage and its Cache objects. The browser holds the
// caches and decides what matches; this side makes the objects, reads the bodies and settles the promises.
namespace twb::bindings {

class Caches;
class Context;
struct AddAll;  // an addAll that waits for its requests

// What the caches of one context share: the way to the browser, and the Cache objects that are still open, which must
// release their cache when the context ends.
struct CacheSession {
  Context* context = nullptr;
  CacheClient* client = nullptr;  // null for an opaque origin: every call is then a SecurityError
  bool ended = false;             // the context has ended: nothing comes any more, and nothing is sent
  std::set<class Cache*> open;
  // The promises that wait for the browser. Each is dropped when the context ends.
  std::vector<std::weak_ptr<js::Handle<js::PromiseObject>>> waiting;
};

// A cache, as one successful open has given it. Each such open gives one object, which releases the cache when it is
// collected, or when its context ends, whichever is first.
class Cache final : public Wrapper {
 public:
  Cache(js::Shape* shape, Id i, std::shared_ptr<CacheSession> session, ipc::CacheId number);
  ~Cache() override;
  std::shared_ptr<CacheSession> session;
  ipc::CacheId number;
  bool released = false;
};

// The caches of one context. Made the first time `caches` is used, and ended with the context.
class Caches {
 public:
  Caches(Context& c, CacheClient* client);
  ~Caches();
  Caches(const Caches&) = delete;
  Caches& operator=(const Caches&) = delete;

  void trace(js::Tracer& t);
  // The context has ended: the caches still open are released, and no result is delivered any more.
  void end();

  Plain* storage() const { return storage_; }
  std::map<uint32_t, std::shared_ptr<AddAll>>& adds() { return adds_; }
  uint32_t& nextAdd() { return nextAdd_; }
  const std::shared_ptr<CacheSession>& session() const { return session_; }

 private:
  std::shared_ptr<CacheSession> session_;
  Plain* storage_ = nullptr;  // the one `caches` gives; the context keeps it
  std::map<uint32_t, std::shared_ptr<AddAll>> adds_;  // by number, until all of their requests are there
  uint32_t nextAdd_ = 1;
};

}  // namespace twb::bindings
