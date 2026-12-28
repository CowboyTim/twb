#pragma once

#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <string>
#include <vector>

#include "bindings/cache_client.h"
#include "bindings/context.h"
#include "ipc/cache_messages.h"
#include "ipc/messages.h"

namespace twb::renderer {

// The handlers of one client. They are made, kept and destroyed on the thread of the client only: its owner's, where
// the js values in them belong. The router keeps only a weak reference to this, and posts through the owner's poster.
struct CacheHandlers {
  std::map<uint64_t, bindings::CacheHandler> handlers;  // by the client's own numbers
};

// The Cache API of one renderer process: all calls of its documents and workers go through here to the browser, and
// what comes back goes to whoever called. Runs on the thread of the page only. It holds no handler, so no handler is
// ever destroyed here.
//
// A caller is an owner: its origin, a poster that runs a task on its thread, and its handlers. Its results are posted
// to it in order. Once it has ended, nothing more is posted to it, and each cache it has open is released exactly once.
class CacheRouter {
 public:
  using Send = std::function<void(ipc::RendererToBrowser)>;
  explicit CacheRouter(Send send);
  ~CacheRouter();
  CacheRouter(const CacheRouter&) = delete;
  CacheRouter& operator=(const CacheRouter&) = delete;

  void addOwner(uint32_t owner, std::string origin, bindings::Poster post, std::weak_ptr<CacheHandlers> handlers);
  // Releases what the owner has open, and drops what comes for it from now on.
  void endOwner(uint32_t owner);
  // `handler` is the number of the handler that the owner has kept for this call.
  void call(uint32_t owner, ipc::CacheCall m, uint64_t handler);
  // `entries` is not empty and has at most kMaxCachePut entries.
  void put(uint32_t owner, std::vector<ipc::CachePut> entries, uint64_t handler);
  void release(uint32_t owner, ipc::CacheId cache);

  // From the browser, on the thread of the page.
  void onFound(ipc::CacheFound m);
  void onAnswer(ipc::CacheAnswer m);

 private:
  struct Owner {
    std::string origin;
    bindings::Poster post;
    std::weak_ptr<CacheHandlers> handlers;
    bool ended = false;
    std::map<ipc::CacheId, uint32_t> open;  // of the Opens that succeeded, not yet released
  };
  struct Pending {
    std::shared_ptr<Owner> owner;
    uint64_t handler = 0;
    bool isOpen = false;
    uint32_t found = 0;  // results so far
  };
  // Runs `task` on the thread of the owner, unless it has ended.
  static void deliver(const Owner& owner, std::function<void()> task);

  const Send send_;
  uint32_t last_ = 0;  // of request numbers
  std::map<uint32_t, std::shared_ptr<Owner>> owners_;
  std::map<uint32_t, Pending> pending_;
};

// The way of a document or of a worker to the router. `ask` runs a task with the router on the thread of the page: a
// document calls it directly, a worker through its page link (which does not wait). Calls keep their order.
// The handlers stay here, on the thread of the client; only numbers and messages go through `ask`.
class CacheClientOf final : public bindings::CacheClient {
 public:
  using Ask = std::function<void(std::function<void(CacheRouter&)>)>;
  CacheClientOf(Ask ask, std::string origin, bindings::Poster post);
  // Destroys the handlers that are left, here, and ends the owner, which releases what is still open.
  ~CacheClientOf() override;
  CacheClientOf(const CacheClientOf&) = delete;
  CacheClientOf& operator=(const CacheClientOf&) = delete;

  // Destroys the handlers now, on this thread, while the js values in them are still alive. Calls still come back to the
  // client, but nothing is run for them any more.
  void dropHandlers();

  void call(ipc::CacheCall m, bindings::CacheHandler handler) override;
  void put(std::vector<ipc::CachePut> entries, bindings::CacheHandler handler) override;
  void release(ipc::CacheId cache) override;

 private:
  Ask ask_;
  const uint32_t owner_;
  std::shared_ptr<CacheHandlers> handlers_;
  uint64_t last_ = 0;
};

}  // namespace twb::renderer
