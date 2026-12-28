#include "renderer/cache_router.h"

#include <atomic>
#include <utility>

#include "base/log.h"

namespace twb::renderer {
namespace {

// Numbers for owners, unique in the process: they are made by the threads of workers too.
std::atomic<uint32_t> lastOwner{0};

}  // namespace

CacheRouter::CacheRouter(Send send) : send_(std::move(send)) {}

CacheRouter::~CacheRouter() = default;

void CacheRouter::deliver(const Owner& owner, std::function<void()> task) {
  if (owner.ended || !owner.post) return;
  owner.post(std::move(task));
}

void CacheRouter::addOwner(uint32_t owner, std::string origin, bindings::Poster post, std::weak_ptr<CacheHandlers> handlers) {
  owners_[owner] = std::make_shared<Owner>(Owner{.origin = std::move(origin), .post = std::move(post), .handlers = std::move(handlers)});
}

void CacheRouter::endOwner(uint32_t owner) {
  const auto it = owners_.find(owner);
  if (it == owners_.end()) return;
  const std::shared_ptr<Owner> o = it->second;
  owners_.erase(it);
  o->ended = true;
  for (const auto& [cache, count] : o->open) {
    for (uint32_t i = 0; i < count; ++i) send_(ipc::ReleaseCache{.cache = cache});
  }
  o->open.clear();
}

void CacheRouter::call(uint32_t owner, ipc::CacheCall m, uint64_t handler) {
  const auto it = owners_.find(owner);
  if (it == owners_.end() || it->second->ended) return;
  const uint32_t request = ++last_;
  m.request = request;
  m.origin = it->second->origin;
  pending_[request] = Pending{.owner = it->second, .handler = handler, .isOpen = m.op == ipc::CacheOp::Open};
  send_(std::move(m));
}

void CacheRouter::put(uint32_t owner, std::vector<ipc::CachePut> entries, uint64_t handler) {
  TWB_CHECK(!entries.empty() && entries.size() <= ipc::kMaxCachePut);
  const auto it = owners_.find(owner);
  if (it == owners_.end() || it->second->ended) return;
  const uint32_t request = ++last_;
  pending_[request] = Pending{.owner = it->second, .handler = handler};
  const auto count = static_cast<uint32_t>(entries.size());
  for (ipc::CachePut& e : entries) {
    e.request = request;
    e.origin = it->second->origin;
    e.count = count;
    send_(std::move(e));
  }
}

void CacheRouter::release(uint32_t owner, ipc::CacheId cache) {
  const auto it = owners_.find(owner);
  if (it == owners_.end() || it->second->ended) return;
  const auto open = it->second->open.find(cache);
  if (open == it->second->open.end()) return;  // released more often than opened: nothing is sent twice
  if (--open->second == 0) it->second->open.erase(open);
  send_(ipc::ReleaseCache{.cache = cache});
}

void CacheRouter::onFound(ipc::CacheFound m) {
  const auto it = pending_.find(m.request);
  if (it == pending_.end()) return;
  Pending& p = it->second;
  const uint32_t request = m.request;
  ++p.found;
  if (!p.owner->ended) {
    auto found = std::make_shared<const ipc::CacheFound>(std::move(m));
    // The owner looks its handler up; a handler that is gone by then, as the owner has dropped it, is not run.
    deliver(*p.owner, [weak = p.owner->handlers, handler = p.handler, found = std::move(found)] {
      const auto handlers = weak.lock();
      if (!handlers) return;
      const auto h = handlers->handlers.find(handler);
      if (h != handlers->handlers.end() && h->second.onFound) h->second.onFound(found);
    });
  }
  // The browser waits for this after each batch, whether or not anyone wants the results.
  if (p.found % ipc::kCacheBatch == 0) send_(ipc::MoreCached{.request = request});
}

void CacheRouter::onAnswer(ipc::CacheAnswer m) {
  const auto it = pending_.find(m.request);
  if (it == pending_.end()) return;
  const Pending p = std::move(it->second);
  pending_.erase(it);
  const bool succeeded = p.isOpen && m.error == ipc::CacheError::None && m.cache != 0;
  if (p.owner->ended) {
    if (succeeded) send_(ipc::ReleaseCache{.cache = m.cache});
    return;
  }
  if (succeeded) ++p.owner->open[m.cache];
  auto answer = std::make_shared<const ipc::CacheAnswer>(std::move(m));
  deliver(*p.owner, [weak = p.owner->handlers, handler = p.handler, answer = std::move(answer)] {
    const auto handlers = weak.lock();
    if (!handlers) return;
    const auto h = handlers->handlers.find(handler);
    if (h == handlers->handlers.end()) return;
    // The handler is taken out before it runs, and it is destroyed here, on the thread of the owner, when this is done.
    bindings::CacheHandler done = std::move(h->second);
    handlers->handlers.erase(h);
    if (done.onAnswer) done.onAnswer(*answer);
  });
}

CacheClientOf::CacheClientOf(Ask ask, std::string origin, bindings::Poster post)
    : ask_(std::move(ask)), owner_(++lastOwner), handlers_(std::make_shared<CacheHandlers>()) {
  ask_([owner = owner_, origin = std::move(origin), post = std::move(post), weak = std::weak_ptr(handlers_)](CacheRouter& r) mutable {
    r.addOwner(owner, std::move(origin), std::move(post), std::move(weak));
  });
}

CacheClientOf::~CacheClientOf() {
  dropHandlers();
  ask_([owner = owner_](CacheRouter& r) { r.endOwner(owner); });
}

void CacheClientOf::dropHandlers() { handlers_->handlers.clear(); }

void CacheClientOf::call(ipc::CacheCall m, bindings::CacheHandler handler) {
  const uint64_t number = ++last_;
  handlers_->handlers.emplace(number, std::move(handler));
  // Bytes cannot be copied, so the call goes in a shared pointer: the task is copied, not the bodies. No handler goes through ask.
  auto shared = std::make_shared<ipc::CacheCall>(std::move(m));
  ask_([owner = owner_, shared, number](CacheRouter& r) { r.call(owner, std::move(*shared), number); });
}

void CacheClientOf::put(std::vector<ipc::CachePut> entries, bindings::CacheHandler handler) {
  const uint64_t number = ++last_;
  handlers_->handlers.emplace(number, std::move(handler));
  auto shared = std::make_shared<std::vector<ipc::CachePut>>(std::move(entries));
  ask_([owner = owner_, shared, number](CacheRouter& r) { r.put(owner, std::move(*shared), number); });
}

void CacheClientOf::release(ipc::CacheId cache) {
  ask_([owner = owner_, cache](CacheRouter& r) { r.release(owner, cache); });
}

}  // namespace twb::renderer
