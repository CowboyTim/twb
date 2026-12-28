#pragma once

#include <cstdint>
#include <map>
#include <memory>
#include <string>

#include "browser/cache_store.h"
#include "ipc/cache_messages.h"
#include "ipc/messages.h"

namespace twb::browser {

// The Cache API of one session: the calls of the processes (ipc/cache_messages.h), checked and carried out on the
// caches of each origin. It decides what matches, and sends the answers through the Host. A process that breaks the
// contract is named by a false return, and the caller ends it.
//
// The Host must not call back synchronously: it only sends.
// The limits of the Cache API. The defaults are the ones the browser uses; tests make them smaller.
struct CacheLimits {
  uint64_t diskOrigin = uint64_t{1} << 30;      // of one origin on disk
  uint64_t memoryOrigin = uint64_t{256} << 20;  // of one origin in incognito
  uint64_t memorySession = uint64_t{512} << 20; // of all origins in one incognito session
  size_t puts = 1000;         // unfinished puts of one process; the bytes of all of them are limited to the origin's
  size_t results = 10000;     // waiting results of one process
  size_t held = 100000;       // caches held by one process
  size_t queued = 1000;       // messages waiting for a process: more and it gets no results
};

class CacheStorage {
 public:
  class Host {  // the process side; all calls are made from inside a CacheStorage method
   public:
    virtual ~Host() = default;
    // The messages waiting in the channel of a process; 0 if it is not there.
    virtual size_t queued(uint32_t process) = 0;
    // Whether the process may use the caches of this origin: a page of a secure context of its tab's site, or a
    // worker host of its own origin.
    virtual bool mayUseCaches(uint32_t process, const std::string& origin) = 0;
    // A CacheFound or a CacheAnswer for a process.
    virtual void send(uint32_t process, ipc::BrowserToRenderer message) = 0;
  };

  // An empty directory keeps everything in memory (incognito), with a smaller limit.
  CacheStorage(Host& host, std::string directory, CacheLimits limits = {});
  CacheStorage(const CacheStorage&) = delete;
  CacheStorage& operator=(const CacheStorage&) = delete;

  // Any of the four requests of the Cache API. False: the process broke the contract, or sent something else.
  bool receive(uint32_t process, ipc::RendererToBrowser m);
  bool call(uint32_t process, const ipc::CacheCall& m);
  bool put(uint32_t process, const ipc::CachePut& m);
  bool moreCached(uint32_t process, const ipc::MoreCached& m);
  bool release(uint32_t process, const ipc::ReleaseCache& m);
  // The process is gone: what it held is released, and what it waited for is dropped.
  void processGone(uint32_t process);
  // The site data of all origins: every cache is removed. The caches that were open are gone.
  void clearAll();

 private:
  struct Held {  // one cache opened by a process
    std::shared_ptr<StoredCache> cache;
    std::string origin;
  };
  struct Item {  // an entry in a result, with its cache
    std::shared_ptr<StoredCache> cache;
    std::shared_ptr<CacheEntry> entry;
  };
  struct Results {  // the answers to Match, MatchAll or Keys that wait for MoreCached
    std::string origin;
    std::shared_ptr<CacheStore> store;
    std::vector<Item> items;
    size_t next = 0;
    bool keys = false;     // no bodies
    bool awaiting = false; // a batch was sent, and more is to come
  };
  struct PendingPut {  // the entries of a put that are still coming
    std::string origin;
    std::shared_ptr<CacheStore> store;
    std::shared_ptr<StoredCache> cache;
    ipc::CacheId id = 0;  // of the cache, as the process named it
    uint32_t count = 0, received = 0;
    uint64_t bytes = 0;
    ipc::CacheError failed = ipc::CacheError::None;  // then the entries are not kept, only counted
    std::vector<PutEntry> entries;
  };
  struct ProcessState {
    std::map<ipc::CacheId, Held> held;
    std::map<uint32_t, Results> results;
    std::map<uint32_t, PendingPut> puts;
    uint64_t putBytes = 0;  // of all unfinished puts
  };
  struct OriginState {
    std::shared_ptr<CacheStore> store;
    size_t users = 0;  // holds and results that wait: while there are none, the origin is dropped from memory
  };
  struct Prune;

  bool checkOrigin(uint32_t process, const std::string& origin);
  std::shared_ptr<CacheStore> storeOf(const std::string& origin);
  uint64_t byteLimit() const;  // of one origin
  void prune();
  void finish(uint32_t process, uint32_t request, ipc::CacheError error);
  void hold(uint32_t process, ipc::CacheId id, const std::string& origin, std::shared_ptr<StoredCache> cache);
  void unhold(const Held& held);
  void sendResults(uint32_t process, uint32_t request);
  void answer(uint32_t process, ipc::CacheAnswer answer);
  void failPut(ProcessState& ps, PendingPut& p);

  Host& host_;
  const std::string directory_;
  const CacheLimits limits_;
  const std::shared_ptr<MemoryBudget> budget_;  // of an incognito session; null on disk
  ipc::CacheId nextId_ = 1;
  std::map<uint32_t, ProcessState> processes_;
  std::map<std::string, OriginState> origins_;
  std::map<const StoredCache*, size_t> holders_;  // how many holds each cache has
};

}  // namespace twb::browser
