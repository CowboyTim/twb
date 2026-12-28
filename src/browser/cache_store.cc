#include "browser/cache_store.h"

#include <algorithm>
#include <charconv>
#include <filesystem>
#include <span>
#include <unordered_map>
#include <unordered_set>
#include <utility>

#include "base/log.h"
#include "browser/cache_match.h"
#include "ipc/serialize.h"

namespace twb::browser {
namespace {

// The records of the log. "cache.<id>" makes a cache, and erasing it deletes the cache with its entries. "entry.<seq>"
// is an entry, as the log is written again. "put.<n>" changes the entries of one cache: all of it, or nothing.
struct CacheRecord {
  std::string name;
  template <typename V> void visit(V& v) { v(name); }
};
struct EntryRecord {
  uint64_t cache = 0, seq = 0, size = 0;
  bool hasBody = false;
  std::string body;  // the name of its file
  ipc::CachedHead head;
  template <typename V> void visit(V& v) { v(cache, seq, size, hasBody, body, head); }
};
struct PutRecord {
  uint64_t cache = 0;
  std::vector<uint64_t> removed;
  std::vector<EntryRecord> added;
  template <typename V> void visit(V& v) { v(cache, removed, added); }
};

template <typename T> std::string encodeRecord(const T& value) {
  const std::vector<uint8_t> bytes = ipc::encode(value);
  return std::string(bytes.begin(), bytes.end());
}

template <typename T> std::optional<T> decodeRecord(std::string_view record) {
  return ipc::decode<T>(std::span(reinterpret_cast<const uint8_t*>(record.data()), record.size()));
}

std::optional<uint64_t> parseNumber(std::string_view digits) {
  uint64_t value = 0;
  const char* end = digits.data() + digits.size();
  const auto [stop, error] = std::from_chars(digits.data(), end, value);
  if (digits.empty() || error != std::errc() || stop != end) return std::nullopt;
  return value;
}

std::string cacheKey(uint64_t id) { return "cache." + std::to_string(id); }
std::string entryKey(uint64_t seq) { return "entry." + std::to_string(seq); }
std::string putKey(uint64_t seq) { return "put." + std::to_string(seq); }

uint64_t costOf(const CacheEntry& e) { return (e.body ? e.body->size() : 0) + kCacheEntryOverhead; }

EntryRecord recordOf(uint64_t cache, const CacheEntry& e) {
  EntryRecord r;
  r.cache = cache;
  r.seq = e.seq;
  r.head = e.head;
  if (e.body) {
    r.hasBody = true;
    r.body = e.body->name();
    r.size = e.body->size();
  }
  return r;
}

}  // namespace

StoredBody::StoredBody(std::shared_ptr<storage::BodyFiles> files, std::string name, uint64_t size)
    : files_(std::move(files)), name_(std::move(name)), size_(size) {}

StoredBody::~StoredBody() {
  if (obsolete_) files_->remove(name_);
}

CacheStore::CacheStore(std::string directory, std::string file, uint64_t byteLimit,
                       std::shared_ptr<MemoryBudget> budget)
    : path_(directory.empty() || file.empty() ? std::string() : directory + "/" + file),
      bodies_(std::make_shared<storage::BodyFiles>(directory, file)),
      byteLimit_(byteLimit),
      budget_(std::move(budget)) {
  load();
}

CacheStore::~CacheStore() {
  if (budget_) budget_->used -= bytes_;
}

void CacheStore::charge(uint64_t bytes) {
  bytes_ += bytes;
  if (budget_) budget_->used += bytes;
}

void CacheStore::refund(uint64_t bytes) {
  bytes_ -= bytes;
  if (budget_) budget_->used -= bytes;
}

std::unique_ptr<storage::RecordLog> CacheStore::openLog() {
  return storage::RecordLog::open(
      path_,
      [this](std::string_view key, std::optional<std::string_view> value) { apply(key, value); },
      [this](const storage::RecordLog::Put& emit) { writeSnapshot(emit); });
}

// Reads what is there. A log that is not there is not made here: the first change makes it.
void CacheStore::load() {
  if (persistent() && std::filesystem::exists(path_)) {
    log_ = openLog();
    if (!log_) {
      TWB_LOG(Error) << "caches of " << path_ << " cannot be read";
      return;
    }
  }
  // Entries whose body is missing or of another size are dropped. Nothing is written for that: the log is
  // written again later without them.
  std::unordered_set<std::string> named;
  for (const auto& [id, cache] : byId_) {
    for (auto it = cache->entries.begin(); it != cache->entries.end();) {
      const CacheEntry& e = *it->second;
      if (e.body && bodies_->size(e.body->name()) != e.body->size()) {
        it = cache->entries.erase(it);
        continue;
      }
      if (e.body) named.insert(e.body->name());
      charge(costOf(e));
      ++count_;
      ++it;
    }
  }
  // Bodies that no record names are left over from a crash; they go.
  bodies_->sweep(named);
  usable_ = true;
}

bool CacheStore::ensureLog() {
  if (!persistent() || log_) return true;
  log_ = openLog();
  return log_ != nullptr;
}

void CacheStore::apply(std::string_view key, std::optional<std::string_view> value) {
  // Adds an entry read from the log to its cache.
  const auto insert = [this](StoredCache& cache, EntryRecord&& r) {
    auto e = std::make_shared<CacheEntry>();
    e->seq = r.seq;
    e->head = std::move(r.head);
    if (r.hasBody) e->body = std::make_shared<StoredBody>(bodies_, r.body, r.size);
    nextSeq_ = std::max(nextSeq_, r.seq + 1);
    cache.entries[r.seq] = std::move(e);
  };
  if (key.starts_with("cache.")) {
    const auto id = parseNumber(key.substr(6));
    if (!id) return;
    if (!value) {
      const auto it = byId_.find(*id);
      if (it != byId_.end()) {
        byName_.erase(it->second->name);
        byId_.erase(it);
      }
      return;
    }
    const auto record = decodeRecord<CacheRecord>(*value);
    if (!record || byId_.contains(*id) || byName_.contains(record->name)) return;
    auto cache = std::make_shared<StoredCache>();
    cache->id = *id;
    cache->name = record->name;
    cache->epoch = epoch_;
    byName_[cache->name] = cache;
    byId_[*id] = cache;
    nextId_ = std::max(nextId_, *id + 1);
  } else if (key.starts_with("entry.")) {
    if (!value) return;
    auto record = decodeRecord<EntryRecord>(*value);
    if (!record) return;
    const auto cache = byId_.find(record->cache);
    if (cache != byId_.end()) insert(*cache->second, std::move(*record));
  } else if (key.starts_with("put.")) {
    if (!value) return;
    auto record = decodeRecord<PutRecord>(*value);
    if (!record) return;
    const auto cache = byId_.find(record->cache);
    if (cache == byId_.end()) return;
    for (const uint64_t seq : record->removed) cache->second->entries.erase(seq);
    for (EntryRecord& e : record->added) insert(*cache->second, std::move(e));
  }
}

void CacheStore::writeSnapshot(const storage::RecordLog::Put& emit) const {
  for (const auto& [id, cache] : byId_) {
    emit(cacheKey(id), encodeRecord(CacheRecord{cache->name}));
    for (const auto& [seq, entry] : cache->entries) emit(entryKey(seq), encodeRecord(recordOf(id, *entry)));
  }
}

std::vector<std::string> CacheStore::names() const {
  std::vector<std::string> out;
  out.reserve(byId_.size());
  for (const auto& [id, cache] : byId_) out.push_back(cache->name);
  return out;
}

std::shared_ptr<StoredCache> CacheStore::find(const std::string& name) const {
  const auto it = byName_.find(name);
  return it == byName_.end() ? nullptr : it->second;
}

ipc::CacheError CacheStore::open(const std::string& name, std::shared_ptr<StoredCache>& out) {
  if (!usable_) return ipc::CacheError::Failed;
  if (const auto found = byName_.find(name); found != byName_.end()) {
    out = found->second;
    return ipc::CacheError::None;
  }
  if (byName_.size() >= kMaxCacheNames) return ipc::CacheError::Quota;
  if (!ensureLog()) return ipc::CacheError::Failed;
  auto cache = std::make_shared<StoredCache>();
  cache->id = nextId_++;
  cache->name = name;
  cache->epoch = epoch_;
  // The change is made in memory first: a log written again then has it in it.
  byId_[cache->id] = cache;
  byName_[name] = cache;
  if (log_ && !log_->put(cacheKey(cache->id), encodeRecord(CacheRecord{name}))) {
    byId_.erase(cache->id);
    byName_.erase(name);
    return ipc::CacheError::Failed;
  }
  out = std::move(cache);
  return ipc::CacheError::None;
}

ipc::CacheError CacheStore::erase(const std::string& name, std::shared_ptr<StoredCache>& out) {
  out = nullptr;
  if (!usable_) return ipc::CacheError::Failed;
  const auto found = byName_.find(name);
  if (found == byName_.end()) return ipc::CacheError::None;
  std::shared_ptr<StoredCache> cache = found->second;
  // Memory first, so that a log written again leaves this cache out. If the record cannot be written, the name stays.
  byName_.erase(found);
  byId_.erase(cache->id);
  cache->named = false;
  if (log_ && !log_->erase(cacheKey(cache->id))) {
    cache->named = true;
    byId_[cache->id] = cache;
    byName_[name] = cache;
    return ipc::CacheError::Failed;
  }
  out = std::move(cache);
  return ipc::CacheError::None;
}

void CacheStore::release(const std::shared_ptr<StoredCache>& cache) {
  if (cache->named) return;
  // A cache from before a clear was not counted after it: it has nothing to give back, and its files are gone.
  if (cache->epoch == epoch_) {
    for (const auto& [seq, entry] : cache->entries) {
      refund(costOf(*entry));
      --count_;
      if (entry->body) entry->body->markObsolete();
    }
  }
  cache->entries.clear();
}

std::shared_ptr<CacheEntry> CacheStore::takeEntry(StoredCache& cache, uint64_t seq) {
  const auto it = cache.entries.find(seq);
  if (it == cache.entries.end()) return nullptr;
  std::shared_ptr<CacheEntry> entry = std::move(it->second);
  cache.entries.erase(it);
  refund(costOf(*entry));
  --count_;
  return entry;
}

void CacheStore::giveEntry(StoredCache& cache, std::shared_ptr<CacheEntry> entry) {
  charge(costOf(*entry));
  ++count_;
  const uint64_t seq = entry->seq;
  cache.entries[seq] = std::move(entry);
}

ipc::CacheError CacheStore::put(const std::shared_ptr<StoredCache>& cache, std::vector<PutEntry> entries) {
  if (!usable_ || entries.empty()) return ipc::CacheError::Failed;
  if (cache->epoch != epoch_) return ipc::CacheError::Gone;
  const size_t n = entries.size();
  std::vector<ipc::CacheQuery> queries;
  std::unordered_map<std::string, std::vector<size_t>> byUrl;  // the new entries by URL, without fragment
  queries.reserve(n);
  for (size_t i = 0; i < n; ++i) {
    queries.push_back(cacheQueryOf(entries[i].head));
    byUrl[cacheUrlKey(entries[i].head.url, false)].push_back(i);
  }
  // Each new request is compared only with the entries added before it in the batch, as the standard says: the
  // order matters with Vary, so a later entry may match an earlier one but not the other way round.
  for (size_t j = 0; j < n; ++j) {
    for (size_t i = 0; i < j; ++i) {
      if (cacheUrlKey(entries[i].head.url, false) != cacheUrlKey(entries[j].head.url, false)) continue;
      if (cacheMatches(entries[i].head, queries[j])) return ipc::CacheError::Invalid;
    }
  }
  // The entries that the new ones replace.
  std::vector<uint64_t> removed;
  for (const auto& [seq, entry] : cache->entries) {
    const auto group = byUrl.find(cacheUrlKey(entry->head.url, false));
    if (group == byUrl.end()) continue;
    for (const size_t i : group->second) {
      if (!cacheMatches(entry->head, queries[i])) continue;
      removed.push_back(seq);
      break;
    }
  }
  uint64_t added = 0, gone = 0;
  for (const PutEntry& e : entries) added += (e.body ? e.body->size() : 0) + kCacheEntryOverhead;
  for (const uint64_t seq : removed) gone += costOf(*cache->entries.at(seq));
  if (bytes_ - gone + added > byteLimit_ || count_ - removed.size() + n > kMaxCacheEntries ||
      (budget_ && budget_->used - gone + added > budget_->limit)) {
    return ipc::CacheError::Quota;
  }
  // The bodies go to their files first, so that a record never names a missing one.
  std::vector<std::string> names(n);
  const auto discard = [&] {
    for (const std::string& name : names) {
      if (!name.empty()) bodies_->remove(name);
    }
  };
  for (size_t i = 0; i < n; ++i) {
    if (!entries[i].body) continue;
    names[i] = bodies_->write(*entries[i].body);
    if (names[i].empty()) {
      discard();
      return ipc::CacheError::Quota;
    }
  }
  if (cache->named && !ensureLog()) {
    discard();
    return ipc::CacheError::Failed;
  }
  PutRecord record;
  record.cache = cache->id;
  record.removed = removed;
  const uint64_t first = nextSeq_;
  std::vector<std::shared_ptr<CacheEntry>> made;
  for (size_t i = 0; i < n; ++i) {
    auto entry = std::make_shared<CacheEntry>();
    entry->seq = nextSeq_++;
    entry->head = entries[i].head;
    if (entries[i].body) entry->body = std::make_shared<StoredBody>(bodies_, names[i], entries[i].body->size());
    record.added.push_back(recordOf(cache->id, *entry));
    made.push_back(std::move(entry));
  }
  // The replaced entries are kept until their removal is recorded: were their files gone first, a crash between the
  // two would lose the old entry and the new one.
  std::vector<std::shared_ptr<CacheEntry>> replaced;
  for (const uint64_t seq : removed) replaced.push_back(takeEntry(*cache, seq));
  for (const auto& entry : made) giveEntry(*cache, entry);
  if (cache->named && log_ && !log_->put(putKey(first), encodeRecord(record))) {
    // The disk did not take it: the change is undone, and the new bodies go.
    for (const auto& entry : made) {
      takeEntry(*cache, entry->seq);
      if (entry->body) entry->body->markObsolete();
    }
    for (const auto& entry : replaced) giveEntry(*cache, entry);
    return ipc::CacheError::Quota;
  }
  for (const auto& entry : replaced) {
    if (entry->body) entry->body->markObsolete();
  }
  return ipc::CacheError::None;  // `replaced` goes now: their files with it
}

ipc::CacheError CacheStore::drop(const std::shared_ptr<StoredCache>& cache, const std::vector<uint64_t>& seqs) {
  if (cache->epoch != epoch_) return ipc::CacheError::Gone;
  PutRecord record;
  record.cache = cache->id;
  std::vector<std::shared_ptr<CacheEntry>> taken;
  for (const uint64_t seq : seqs) {
    auto entry = takeEntry(*cache, seq);
    if (!entry) continue;
    taken.push_back(std::move(entry));
    record.removed.push_back(seq);
  }
  if (record.removed.empty()) return ipc::CacheError::None;
  if (cache->named && log_ && !log_->put(putKey(record.removed.front()), encodeRecord(record))) {
    for (const auto& entry : taken) giveEntry(*cache, entry);
    return ipc::CacheError::Failed;
  }
  for (const auto& entry : taken) {
    if (entry->body) entry->body->markObsolete();
  }
  return ipc::CacheError::None;
}

std::optional<std::string> CacheStore::readBody(const CacheEntry& entry) const {
  if (!entry.body) return std::nullopt;
  auto body = bodies_->read(entry.body->name());
  if (!body || body->size() != entry.body->size()) return std::nullopt;
  return body;
}

void CacheStore::clear() {
  ++epoch_;  // caches made before this are not counted any more
  for (const auto& [id, cache] : byId_) {
    cache->named = false;
    cache->entries.clear();
  }
  byId_.clear();
  byName_.clear();
  refund(bytes_);
  count_ = 0;
  log_.reset();
  if (persistent()) {
    std::error_code error;
    std::filesystem::remove(path_, error);
  }
  bodies_->clear();
}

}  // namespace twb::browser
