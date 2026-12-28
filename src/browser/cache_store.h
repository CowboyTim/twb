#pragma once

#include <cstdint>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <vector>

#include "ipc/cache_messages.h"
#include "storage/body_files.h"
#include "storage/record_log.h"

namespace twb::browser {

inline constexpr uint64_t kCacheEntryOverhead = 1024;  // counted for each entry, in addition to its body
inline constexpr size_t kMaxCacheEntries = 100000;     // of one origin
inline constexpr size_t kMaxCacheNames = 1000;         // of one origin

// The body of an entry, in a file or in memory. Once it is marked obsolete, its file goes with the last reference to
// it, so that a result that is still waiting can read it.
class StoredBody {
 public:
  StoredBody(std::shared_ptr<storage::BodyFiles> files, std::string name, uint64_t size);
  ~StoredBody();
  StoredBody(const StoredBody&) = delete;
  StoredBody& operator=(const StoredBody&) = delete;

  const std::string& name() const { return name_; }
  uint64_t size() const { return size_; }
  void markObsolete() { obsolete_ = true; }

 private:
  const std::shared_ptr<storage::BodyFiles> files_;
  const std::string name_;
  const uint64_t size_;
  bool obsolete_ = false;
};

// An entry of a cache: its head, and its body if the response has one.
struct CacheEntry {
  ipc::CachedHead head;
  std::shared_ptr<StoredBody> body;  // null if the response has none
  uint64_t seq = 0;                  // made in order within the origin
};

// A cache of an origin. Once it is deleted by name it is doomed: whoever holds it can still use it until it is released.
struct StoredCache {
  uint64_t id = 0;    // made in order; the key of its records
  std::string name;   // as the renderer sends it: UTF-16
  bool named = true;  // false once it is deleted
  uint64_t epoch = 0; // of the store's last clearing when it was made
  std::map<uint64_t, std::shared_ptr<CacheEntry>> entries;  // by seq, which is the order of insertion
};

// The bytes of all the in-memory origins of one incognito session, which together have a limit of their own.
struct MemoryBudget {
  uint64_t limit = 0;
  uint64_t used = 0;
};

// An entry to put, with its body if it has one.
struct PutEntry {
  ipc::CachedHead head;
  std::optional<std::string> body;
};

// The caches of one origin: their names and order, their entries, and the files of their bodies. Heads are kept in
// memory; bodies are read only when asked for. Changes go to a record log beside the bodies. Looking at an origin writes
// nothing, and the log is made at the first change. Without a directory or a file name, everything is in memory.
class CacheStore {
 public:
  // `budget` is shared by the in-memory origins of a session; null on disk.
  CacheStore(std::string directory, std::string file, uint64_t byteLimit, std::shared_ptr<MemoryBudget> budget = nullptr);
  ~CacheStore();
  CacheStore(const CacheStore&) = delete;
  CacheStore& operator=(const CacheStore&) = delete;

  // False if the records cannot be read. Then nothing can be read or changed.
  bool usable() const { return usable_; }
  bool persistent() const { return !path_.empty(); }
  // The names of the caches, in the order they were made.
  std::vector<std::string> names() const;
  // The cache with this name, or null.
  std::shared_ptr<StoredCache> find(const std::string& name) const;
  // Gives the cache with this name, making it if there is none. Quota if there are too many names; Failed if the
  // record cannot be written.
  ipc::CacheError open(const std::string& name, std::shared_ptr<StoredCache>& out);
  // Takes the name away from the cache, which is returned; null if there is none. It stays usable for whoever holds it.
  // Failed, with the name kept, if the record cannot be written.
  ipc::CacheError erase(const std::string& name, std::shared_ptr<StoredCache>& out);
  // Frees a deleted cache that nobody holds any more: its entries go, and so do their bodies.
  void release(const std::shared_ptr<StoredCache>& cache);
  // Puts entries into the cache, all of them or none. Each replaces the entries it matches. Invalid if two of them match
  // each other; Quota if a limit is reached or the disk is full; Gone if the store was cleared. The replaced bodies go
  // only after their removal is recorded.
  ipc::CacheError put(const std::shared_ptr<StoredCache>& cache, std::vector<PutEntry> entries);
  // Removes entries, by seq: the ones that cannot be read any more, or the ones that a remove takes. One record for all.
  // Failed, with the entries kept, if the record cannot be written.
  ipc::CacheError drop(const std::shared_ptr<StoredCache>& cache, const std::vector<uint64_t>& seqs);
  // The body of an entry, read now. Nothing if it is missing or not of the size it had.
  std::optional<std::string> readBody(const CacheEntry& entry) const;
  // False for a cache made before the last clear(): it is gone.
  bool isCurrent(const StoredCache& cache) const { return cache.epoch == epoch_; }
  // Removes everything in the store, its files included. Caches that are held are gone.
  void clear();

  uint64_t bytes() const { return bytes_; }
  size_t entryCount() const { return count_; }

 private:
  std::unique_ptr<storage::RecordLog> openLog();
  bool ensureLog();
  void load();
  void apply(std::string_view key, std::optional<std::string_view> value);
  void writeSnapshot(const storage::RecordLog::Put& emit) const;
  // Takes an entry out of its cache, and gives it back: the bytes are counted as they are held.
  std::shared_ptr<CacheEntry> takeEntry(StoredCache& cache, uint64_t seq);
  void giveEntry(StoredCache& cache, std::shared_ptr<CacheEntry> entry);
  void charge(uint64_t bytes);
  void refund(uint64_t bytes);

  const std::string path_;  // of the record log; empty in memory
  const std::shared_ptr<storage::BodyFiles> bodies_;
  const uint64_t byteLimit_;
  const std::shared_ptr<MemoryBudget> budget_;
  std::unique_ptr<storage::RecordLog> log_;
  bool usable_ = false;
  uint64_t epoch_ = 0, nextId_ = 1, nextSeq_ = 1;
  std::map<uint64_t, std::shared_ptr<StoredCache>> byId_;     // the named caches
  std::map<std::string, std::shared_ptr<StoredCache>> byName_;
  uint64_t bytes_ = 0;  // counted for all entries held, including those of deleted caches still held
  size_t count_ = 0;
};

}  // namespace twb::browser
