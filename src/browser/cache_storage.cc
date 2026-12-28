#include "browser/cache_storage.h"

#include <filesystem>
#include <optional>
#include <span>
#include <type_traits>
#include <utility>
#include <variant>
#include <vector>

#include "browser/cache_match.h"
#include "browser/site_storage.h"
#include "ipc/serialize.h"

namespace twb::browser {
namespace {

template <typename T> std::optional<T> decodeBytes(const ipc::Bytes& b, size_t maxSize) {
  const auto bytes = b.take(maxSize);
  if (!bytes) return std::nullopt;
  return ipc::decode<T>(std::span(reinterpret_cast<const uint8_t*>(bytes->data()), bytes->size()));
}

template <typename T> ipc::Bytes encodeBytes(const T& value) {
  const std::vector<uint8_t> bytes = ipc::encode(value);
  return ipc::Bytes::of(std::string(bytes.begin(), bytes.end()));
}

ipc::CacheAnswer reply(uint32_t request, ipc::CacheError error) {
  ipc::CacheAnswer a;
  a.request = request;
  a.error = error;
  return a;
}

// The caches a call looks in: the one it names, or the one with this name, or all of them in order.
std::vector<std::shared_ptr<StoredCache>> scopeOf(const CacheStore& store, const std::shared_ptr<StoredCache>& cache,
                                                  bool named, const std::string& name) {
  std::vector<std::shared_ptr<StoredCache>> out;
  if (cache) {
    out.push_back(cache);
  } else if (named) {
    if (auto found = store.find(name)) out.push_back(std::move(found));
  } else {
    for (const std::string& n : store.names()) out.push_back(store.find(n));
  }
  return out;
}

}  // namespace

// Drops the origins that nobody uses, when a call is over.
struct CacheStorage::Prune {
  CacheStorage& storage;
  ~Prune() { storage.prune(); }
};

CacheStorage::CacheStorage(Host& host, std::string directory, CacheLimits limits)
    : host_(host),
      directory_(std::move(directory)),
      limits_(limits),
      budget_(directory_.empty() ? std::make_shared<MemoryBudget>(MemoryBudget{limits.memorySession, 0}) : nullptr) {}

uint64_t CacheStorage::byteLimit() const { return directory_.empty() ? limits_.memoryOrigin : limits_.diskOrigin; }

bool CacheStorage::checkOrigin(uint32_t process, const std::string& origin) {
  return !origin.empty() && origin.size() <= ipc::kMaxCacheOrigin && host_.mayUseCaches(process, origin);
}

std::shared_ptr<CacheStore> CacheStorage::storeOf(const std::string& origin) {
  OriginState& state = origins_[origin];
  if (!state.store) {
    state.store = std::make_shared<CacheStore>(directory_, SiteStorage::fileNameFor(origin), byteLimit(), budget_);
  }
  return state.store;
}

// An origin in memory keeps its caches until the session ends, as they are kept nowhere else.
void CacheStorage::prune() {
  for (auto it = origins_.begin(); it != origins_.end();) {
    const OriginState& state = it->second;
    const bool inMemory = state.store && !state.store->persistent() && !state.store->names().empty();
    if (state.users == 0 && !inMemory) {
      it = origins_.erase(it);
    } else {
      ++it;
    }
  }
}

void CacheStorage::hold(uint32_t process, ipc::CacheId id, const std::string& origin,
                        std::shared_ptr<StoredCache> cache) {
  ++holders_[cache.get()];
  ++origins_[origin].users;
  processes_[process].held[id] = Held{std::move(cache), origin};
}

void CacheStorage::unhold(const Held& held) {
  const auto holders = holders_.find(held.cache.get());
  if (holders != holders_.end() && --holders->second == 0) {
    holders_.erase(holders);
    // Only a cache that was deleted is released; a named one stays.
    origins_[held.origin].store->release(held.cache);
  }
  --origins_[held.origin].users;
}

void CacheStorage::answer(uint32_t process, ipc::CacheAnswer a) {
  host_.send(process, ipc::BrowserToRenderer(std::move(a)));
}

bool CacheStorage::receive(uint32_t process, ipc::RendererToBrowser m) {
  return std::visit(
      [this, process](auto&& message) -> bool {
        using T = std::decay_t<decltype(message)>;
        if constexpr (std::is_same_v<T, ipc::CacheCall>) {
          return call(process, message);
        } else if constexpr (std::is_same_v<T, ipc::CachePut>) {
          return put(process, message);
        } else if constexpr (std::is_same_v<T, ipc::MoreCached>) {
          return moreCached(process, message);
        } else if constexpr (std::is_same_v<T, ipc::ReleaseCache>) {
          return release(process, message);
        } else {
          return false;
        }
      },
      m);
}

bool CacheStorage::call(uint32_t process, const ipc::CacheCall& m) {
  Prune guard{*this};
  if (!checkOrigin(process, m.origin)) return false;
  if (m.name.size() > 1 || m.query.size() > 1) return false;
  if (static_cast<uint8_t>(m.op) > static_cast<uint8_t>(ipc::CacheOp::kLast)) return false;
  const bool named = !m.name.empty();
  const bool queried = !m.query.empty();
  std::string name;
  if (named) {
    auto taken = m.name[0].take(ipc::kMaxCacheName);
    if (!taken || taken->size() % 2 != 0) return false;  // UTF-16
    name = std::move(*taken);
  }
  // Which fields each operation takes; any other shape breaks the contract.
  using Op = ipc::CacheOp;
  bool shaped = false;
  switch (m.op) {
    case Op::Open:
    case Op::Has:
    case Op::Delete: shaped = m.cache == 0 && named && !queried; break;
    case Op::Names: shaped = m.cache == 0 && !named && !queried; break;
    case Op::Match: shaped = queried && (m.cache == 0 || !named); break;
    case Op::MatchAll:
    case Op::Keys: shaped = !named; break;
    case Op::Remove: shaped = m.cache != 0 && !named && queried; break;
  }
  if (!shaped) return false;
  std::optional<ipc::CacheQuery> query;
  if (queried) {
    query = decodeBytes<ipc::CacheQuery>(m.query[0], ipc::kMaxCacheHead);
    if (!query) return false;
  }
  ProcessState& ps = processes_[process];
  const uint32_t request = m.request;
  std::shared_ptr<StoredCache> cache;
  if (m.cache != 0) {
    const auto held = ps.held.find(m.cache);
    if (held == ps.held.end() || held->second.origin != m.origin) return false;
    cache = held->second.cache;
  }
  const auto store = storeOf(m.origin);
  if (!store->usable()) {
    answer(process, reply(request, ipc::CacheError::Failed));
    return true;
  }
  if (cache && !store->isCurrent(*cache)) {
    answer(process, reply(request, ipc::CacheError::Gone));
    return true;
  }
  switch (m.op) {
    case Op::Open: {
      if (ps.held.size() >= limits_.held) return false;
      std::shared_ptr<StoredCache> opened;
      const auto error = store->open(name, opened);
      if (error != ipc::CacheError::None) {
        answer(process, reply(request, error));
        return true;
      }
      const ipc::CacheId id = nextId_++;
      hold(process, id, m.origin, std::move(opened));
      ipc::CacheAnswer a = reply(request, ipc::CacheError::None);
      a.cache = id;
      answer(process, std::move(a));
      return true;
    }
    case Op::Has: {
      ipc::CacheAnswer a = reply(request, ipc::CacheError::None);
      a.value = store->find(name) != nullptr;
      answer(process, std::move(a));
      return true;
    }
    case Op::Delete: {
      std::shared_ptr<StoredCache> erased;
      const auto error = store->erase(name, erased);
      if (error != ipc::CacheError::None) {
        answer(process, reply(request, error));
        return true;
      }
      if (erased && !holders_.contains(erased.get())) store->release(erased);
      ipc::CacheAnswer a = reply(request, ipc::CacheError::None);
      a.value = erased != nullptr;
      answer(process, std::move(a));
      return true;
    }
    case Op::Names: {
      const auto names = store->names();
      std::vector<uint8_t> encoded = ipc::encode(names);
      if (encoded.size() > ipc::kMaxCacheList) {
        answer(process, reply(request, ipc::CacheError::Failed));
        return true;
      }
      ipc::CacheAnswer a = reply(request, ipc::CacheError::None);
      a.names = encodeBytes(names);
      answer(process, std::move(a));
      return true;
    }
    case Op::Match:
    case Op::MatchAll:
    case Op::Keys: {
      if (ps.results.contains(request) || ps.puts.contains(request)) return false;
      if (ps.results.size() >= limits_.results) return false;
      // A process that does not read what it has is not given bodies to read.
      if (host_.queued(process) > limits_.queued) {
        answer(process, reply(request, ipc::CacheError::Failed));
        return true;
      }
      Results r;
      r.origin = m.origin;
      r.store = store;
      r.keys = m.op == Op::Keys;
      for (const auto& c : scopeOf(*store, cache, named, name)) {
        for (const auto& [seq, entry] : c->entries) {
          if (query && !cacheMatches(entry->head, *query)) continue;
          r.items.push_back(Item{c, entry});
          if (m.op == Op::Match) break;  // only the first
        }
        if (m.op == Op::Match && !r.items.empty()) break;
      }
      ++origins_[m.origin].users;  // a waiting result keeps the origin in memory
      ps.results[request] = std::move(r);
      sendResults(process, request);
      return true;
    }
    case Op::Remove: {
      std::vector<uint64_t> seqs;
      for (const auto& [seq, entry] : cache->entries) {
        if (cacheMatches(entry->head, *query)) seqs.push_back(seq);
      }
      const auto error = store->drop(cache, seqs);
      if (error != ipc::CacheError::None) {
        answer(process, reply(request, error));
        return true;
      }
      ipc::CacheAnswer a = reply(request, ipc::CacheError::None);
      a.value = !seqs.empty();
      answer(process, std::move(a));
      return true;
    }
  }
  return false;
}

// Sends the next batch of a result: at most kCacheBatch, then it waits for MoreCached if more is to come. An entry
// removed since the result was made is still sent; only one whose file is gone or damaged is dropped.
void CacheStorage::sendResults(uint32_t process, uint32_t request) {
  ProcessState& ps = processes_[process];
  const auto it = ps.results.find(request);
  if (it == ps.results.end()) return;
  Results& r = it->second;
  r.awaiting = false;
  size_t sent = 0;
  while (r.next < r.items.size() && sent < ipc::kCacheBatch) {
    const Item item = r.items[r.next++];
    ipc::CacheFound found;
    found.request = request;
    found.head = encodeBytes(item.entry->head);
    if (!r.keys && item.entry->body) {
      auto body = r.store->readBody(*item.entry);
      if (!body) {
        r.store->drop(item.cache, {item.entry->seq});
        continue;
      }
      found.body.push_back(ipc::Bytes::of(std::move(*body)));
    }
    host_.send(process, ipc::BrowserToRenderer(std::move(found)));
    ++sent;
  }
  if (r.next < r.items.size()) {
    r.awaiting = true;
    return;
  }
  finish(process, request, ipc::CacheError::None);
}

// Ends a result with an answer, and lets its origin go when nothing else uses it.
void CacheStorage::finish(uint32_t process, uint32_t request, ipc::CacheError error) {
  ProcessState& ps = processes_[process];
  const auto it = ps.results.find(request);
  if (it == ps.results.end()) return;
  const std::string origin = it->second.origin;
  ps.results.erase(it);
  answer(process, reply(request, error));
  --origins_[origin].users;
}

void CacheStorage::failPut(ProcessState& ps, PendingPut& p) {
  ps.putBytes -= p.bytes;
  p.bytes = 0;
  p.entries.clear();
  p.failed = ipc::CacheError::Quota;  // nothing more is kept; the rest of the request is only counted
}

bool CacheStorage::put(uint32_t process, const ipc::CachePut& m) {
  Prune guard{*this};
  if (!checkOrigin(process, m.origin)) return false;
  if (m.count < 1 || m.count > ipc::kMaxCachePut || m.body.size() > 1) return false;
  ProcessState& ps = processes_[process];
  auto found = ps.puts.find(m.request);
  if (found == ps.puts.end()) {
    if (ps.results.contains(m.request)) return false;
    if (ps.puts.size() >= limits_.puts) return false;
    const auto held = ps.held.find(m.cache);
    if (m.cache == 0 || held == ps.held.end() || held->second.origin != m.origin) return false;
    PendingPut p;
    p.origin = m.origin;
    p.store = origins_[m.origin].store;
    p.cache = held->second.cache;
    p.id = m.cache;
    p.count = m.count;
    // A cache made before a clear is gone: the entries are counted, and the answer says so.
    if (!p.store->isCurrent(*p.cache)) p.failed = ipc::CacheError::Gone;
    found = ps.puts.emplace(m.request, std::move(p)).first;
  }
  PendingPut& p = found->second;
  if (m.origin != p.origin || m.cache != p.id || m.count != p.count || !ps.held.contains(m.cache)) return false;
  auto head = decodeBytes<ipc::CachedHead>(m.head, ipc::kMaxCacheHead);
  if (!head || head->method != "GET") return false;  // only GET is put
  std::vector<std::string> varyNames;
  if (!parseVary(head->vary, varyNames)) return false;
  std::optional<std::string> body;
  if (!m.body.empty()) {
    body = m.body[0].take(ipc::kMaxCacheBody);
    if (!body) return false;
  }
  ++p.received;
  if (p.failed == ipc::CacheError::None) {
    const uint64_t size = (body ? body->size() : 0) + head->url.size() + head->details.size();
    // The unfinished puts of a process together are held to the limit of an origin.
    if (ps.putBytes + size > byteLimit()) {
      failPut(ps, p);
    } else {
      p.bytes += size;
      ps.putBytes += size;
      p.entries.push_back(PutEntry{std::move(*head), std::move(body)});
    }
  }
  if (p.received < p.count) return true;
  ipc::CacheError error = p.failed;
  if (error == ipc::CacheError::None) error = p.store->put(p.cache, std::move(p.entries));
  ps.putBytes -= p.bytes;
  ps.puts.erase(m.request);
  answer(process, reply(m.request, error));
  return true;
}

bool CacheStorage::moreCached(uint32_t process, const ipc::MoreCached& m) {
  Prune guard{*this};
  const auto ps = processes_.find(process);
  if (ps == processes_.end()) return false;
  const auto r = ps->second.results.find(m.request);
  if (r == ps->second.results.end() || !r->second.awaiting) return false;
  if (host_.queued(process) > limits_.queued) {
    finish(process, m.request, ipc::CacheError::Failed);
    return true;
  }
  sendResults(process, m.request);
  return true;
}

bool CacheStorage::release(uint32_t process, const ipc::ReleaseCache& m) {
  Prune guard{*this};
  const auto ps = processes_.find(process);
  if (ps == processes_.end()) return false;
  const auto held = ps->second.held.find(m.cache);
  if (held == ps->second.held.end()) return false;
  Held h = std::move(held->second);
  ps->second.held.erase(held);
  unhold(h);
  return true;
}

void CacheStorage::processGone(uint32_t process) {
  Prune guard{*this};
  const auto it = processes_.find(process);
  if (it == processes_.end()) return;
  ProcessState ps = std::move(it->second);
  processes_.erase(it);
  for (const auto& [request, r] : ps.results) --origins_[r.origin].users;
  for (const auto& [id, held] : ps.held) unhold(held);
}

void CacheStorage::clearAll() {
  Prune guard{*this};
  for (auto& [origin, state] : origins_) {
    if (state.store) state.store->clear();
  }
  // Origins that are not in memory have files too; the directory holds nothing else.
  if (directory_.empty()) return;
  std::vector<std::filesystem::path> paths;
  std::error_code error;
  for (const auto& e : std::filesystem::directory_iterator(directory_, error)) paths.push_back(e.path());
  for (const auto& path : paths) std::filesystem::remove_all(path, error);
}

}  // namespace twb::browser
