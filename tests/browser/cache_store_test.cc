#include <sys/resource.h>

#include <csignal>
#include <filesystem>
#include <fstream>
#include <map>

#include "base/log.h"
#include "browser/cache_store.h"
#include "test.h"

using namespace twb;
using namespace twb::browser;

namespace {

struct Directory {
  std::string path;
  Directory() {
    std::string name = (std::filesystem::temp_directory_path() / "twb-cache-store-XXXXXX").string();
    TWB_CHECK(::mkdtemp(name.data()));
    path = name;
  }
  ~Directory() { std::filesystem::remove_all(path); }
};

// The files of a directory, with their sizes and times, so that a test can see whether anything was written.
std::map<std::string, std::pair<uintmax_t, std::filesystem::file_time_type>> listing(const std::string& dir) {
  std::map<std::string, std::pair<uintmax_t, std::filesystem::file_time_type>> out;
  for (const auto& e : std::filesystem::directory_iterator(dir)) {
    out[e.path().filename().string()] = {e.file_size(), e.last_write_time()};
  }
  return out;
}

ipc::CachedHead headOf(const std::string& url) {
  ipc::CachedHead h;
  h.url = url;
  h.method = "GET";
  h.details = "details";
  return h;
}

PutEntry entryOf(const std::string& url, std::optional<std::string> body = std::string("body")) {
  return PutEntry{headOf(url), std::move(body)};
}

std::shared_ptr<StoredCache> eraseName(CacheStore& store, const std::string& name) {
  std::shared_ptr<StoredCache> out;
  EXPECT(store.erase(name, out) == ipc::CacheError::None);
  return out;
}

// Makes files stop growing at `bytes`: a log that is at its limit cannot take a record, as on a full disk. New
// files that are smaller still get written.
struct FileSizeLimit {
  rlimit saved{};
  explicit FileSizeLimit(uint64_t bytes) {
    ::getrlimit(RLIMIT_FSIZE, &saved);
    std::signal(SIGXFSZ, SIG_IGN);  // the write fails instead of ending the test
    rlimit r = saved;
    r.rlim_cur = bytes;
    ::setrlimit(RLIMIT_FSIZE, &r);
  }
  ~FileSizeLimit() { ::setrlimit(RLIMIT_FSIZE, &saved); }
};

constexpr const char* kFile = "https_443_a.test";
constexpr uint64_t kLimit = uint64_t{1} << 30;

}  // namespace

TEST(cache_store_open_makes_caches_in_order_and_finds_them) {
  CacheStore store("", "", kLimit);
  std::shared_ptr<StoredCache> b, a, again;
  EXPECT(store.open("b", b) == ipc::CacheError::None);
  EXPECT(store.open("a", a) == ipc::CacheError::None);
  EXPECT(store.open("a", again) == ipc::CacheError::None);
  EXPECT(again == a);
  EXPECT(store.names() == (std::vector<std::string>{"b", "a"}));
  EXPECT(store.find("a") == a);
  EXPECT(!store.find("c"));
}

TEST(cache_store_a_put_replaces_what_it_matches) {
  CacheStore store("", "", kLimit);
  std::shared_ptr<StoredCache> cache;
  EXPECT(store.open("c", cache) == ipc::CacheError::None);
  EXPECT(store.put(cache, {entryOf("https://a.test/x#1", "one")}) == ipc::CacheError::None);
  EXPECT(store.put(cache, {entryOf("https://a.test/x", "two")}) == ipc::CacheError::None);
  EXPECT_EQ(store.entryCount(), size_t{1});
  const auto& only = *cache->entries.begin()->second;
  EXPECT(store.readBody(only) == std::optional<std::string>("two"));
  EXPECT_EQ(store.bytes(), uint64_t{3 + kCacheEntryOverhead});
}

TEST(cache_store_two_entries_of_one_put_that_match_are_invalid_and_nothing_is_kept) {
  CacheStore store("", "", kLimit);
  std::shared_ptr<StoredCache> cache;
  EXPECT(store.open("c", cache) == ipc::CacheError::None);
  EXPECT(store.put(cache, {entryOf("https://a.test/x"), entryOf("https://a.test/x#2")}) == ipc::CacheError::Invalid);
  EXPECT_EQ(store.entryCount(), size_t{0});
  EXPECT_EQ(store.bytes(), uint64_t{0});
  EXPECT(store.put(cache, {entryOf("https://a.test/x"), entryOf("https://a.test/y")}) == ipc::CacheError::None);
  EXPECT_EQ(store.entryCount(), size_t{2});
}

// A later entry may match an earlier one, but not the other way round: a request with its own Vary can miss an
// entry that has no Vary, and the entry with Vary "accept" misses the request that has no Accept header.
TEST(cache_store_a_batch_is_checked_only_against_the_entries_before_each_one) {
  CacheStore store("", "", kLimit);
  PutEntry varied = entryOf("https://a.test/x", "varied");
  varied.head.vary = "accept";
  varied.head.headers.push_back(ipc::CachedHeader{"accept", "text/plain"});
  const PutEntry plain = entryOf("https://a.test/x", "plain");
  std::shared_ptr<StoredCache> first, second;
  EXPECT(store.open("first", first) == ipc::CacheError::None);
  EXPECT(store.open("second", second) == ipc::CacheError::None);
  EXPECT(store.put(first, {varied, plain}) == ipc::CacheError::None);
  EXPECT(store.put(second, {plain, varied}) == ipc::CacheError::Invalid);
  EXPECT_EQ(store.entryCount(), size_t{2});  // only the first batch is kept
}

TEST(cache_store_a_batch_over_the_byte_limit_keeps_nothing) {
  CacheStore store("", "", 3000);
  std::shared_ptr<StoredCache> cache;
  EXPECT(store.open("c", cache) == ipc::CacheError::None);
  EXPECT(store.put(cache, {entryOf("https://a.test/1", std::string(1000, 'x'))}) == ipc::CacheError::None);
  EXPECT(store.put(cache, {entryOf("https://a.test/2", std::string(1000, 'x')),
                           entryOf("https://a.test/3", std::string(1000, 'x'))}) == ipc::CacheError::Quota);
  EXPECT_EQ(store.entryCount(), size_t{1});
  EXPECT_EQ(store.bytes(), uint64_t{1000 + kCacheEntryOverhead});
}

TEST(cache_store_too_many_names_are_quota) {
  CacheStore store("", "", kLimit);
  std::shared_ptr<StoredCache> cache;
  for (size_t i = 0; i < kMaxCacheNames; ++i) {
    EXPECT(store.open("n" + std::to_string(i), cache) == ipc::CacheError::None);
  }
  EXPECT(store.open("one more", cache) == ipc::CacheError::Quota);
  EXPECT_EQ(store.names().size(), kMaxCacheNames);
}

TEST(cache_store_too_many_entries_are_quota) {
  CacheStore store("", "", kLimit);
  std::shared_ptr<StoredCache> cache;
  EXPECT(store.open("c", cache) == ipc::CacheError::None);
  for (size_t batch = 0; batch < kMaxCacheEntries / 1000; ++batch) {
    std::vector<PutEntry> entries;
    for (size_t i = 0; i < 1000; ++i) entries.push_back(entryOf("https://a.test/" + std::to_string(batch * 1000 + i), std::nullopt));
    EXPECT(store.put(cache, std::move(entries)) == ipc::CacheError::None);
  }
  EXPECT_EQ(store.entryCount(), kMaxCacheEntries);
  EXPECT(store.put(cache, {entryOf("https://a.test/more", std::nullopt)}) == ipc::CacheError::Quota);
  EXPECT_EQ(store.entryCount(), kMaxCacheEntries);
}

TEST(cache_store_a_deleted_cache_keeps_its_bodies_until_it_is_released) {
  Directory d;
  CacheStore store(d.path, kFile, kLimit);
  std::shared_ptr<StoredCache> cache;
  EXPECT(store.open("c", cache) == ipc::CacheError::None);
  EXPECT(store.put(cache, {entryOf("https://a.test/x", "payload")}) == ipc::CacheError::None);
  EXPECT_EQ(listing(d.path).size(), size_t{2});  // the log and the body
  const std::shared_ptr<StoredCache> held = eraseName(store, "c");
  EXPECT(held == cache);
  EXPECT(!store.find("c"));
  EXPECT(store.names().empty());
  EXPECT(store.readBody(*held->entries.begin()->second) == std::optional<std::string>("payload"));
  store.release(held);
  EXPECT_EQ(listing(d.path).size(), size_t{1});
  EXPECT_EQ(store.bytes(), uint64_t{0});
  EXPECT_EQ(store.entryCount(), size_t{0});
}

TEST(cache_store_opening_a_name_again_gives_an_empty_cache) {
  CacheStore store("", "", kLimit);
  std::shared_ptr<StoredCache> first, second;
  EXPECT(store.open("c", first) == ipc::CacheError::None);
  EXPECT(store.put(first, {entryOf("https://a.test/x")}) == ipc::CacheError::None);
  const auto gone = eraseName(store, "c");
  EXPECT(store.open("c", second) == ipc::CacheError::None);
  EXPECT(second != first);
  EXPECT_EQ(second->entries.size(), size_t{0});
  EXPECT(store.put(gone, {entryOf("https://a.test/y")}) == ipc::CacheError::None);  // the deleted one still works
  EXPECT_EQ(second->entries.size(), size_t{0});
  store.release(gone);
  EXPECT_EQ(store.entryCount(), size_t{0});
}

TEST(cache_store_a_store_in_memory_makes_no_files) {
  Directory d;
  CacheStore store("", "", kLimit);
  std::shared_ptr<StoredCache> cache;
  EXPECT(store.open("c", cache) == ipc::CacheError::None);
  EXPECT(store.put(cache, {entryOf("https://a.test/x", "bytes")}) == ipc::CacheError::None);
  EXPECT(listing(d.path).empty());
}

TEST(cache_store_reopening_keeps_entries_and_deleted_caches_stay_deleted) {
  Directory d;
  {
    CacheStore store(d.path, kFile, kLimit);
    std::shared_ptr<StoredCache> keep, drop;
    EXPECT(store.open("keep", keep) == ipc::CacheError::None);
    EXPECT(store.open("drop", drop) == ipc::CacheError::None);
    EXPECT(store.put(keep, {entryOf("https://a.test/x", "kept"), entryOf("https://a.test/y", std::nullopt)}) ==
           ipc::CacheError::None);
    EXPECT(store.put(drop, {entryOf("https://a.test/z", "gone")}) == ipc::CacheError::None);
    store.release(eraseName(store, "drop"));
  }
  CacheStore store(d.path, kFile, kLimit);
  EXPECT(store.usable());
  EXPECT(store.names() == (std::vector<std::string>{"keep"}));
  const auto keep = store.find("keep");
  EXPECT(keep);
  EXPECT_EQ(keep->entries.size(), size_t{2});
  EXPECT(store.readBody(*keep->entries.begin()->second) == std::optional<std::string>("kept"));
  EXPECT(!keep->entries.rbegin()->second->body);
  EXPECT_EQ(store.entryCount(), size_t{2});
}

TEST(cache_store_a_missing_body_is_dropped_when_the_store_is_read) {
  Directory d;
  {
    CacheStore store(d.path, kFile, kLimit);
    std::shared_ptr<StoredCache> cache;
    EXPECT(store.open("c", cache) == ipc::CacheError::None);
    EXPECT(store.put(cache, {entryOf("https://a.test/x", "lost"), entryOf("https://a.test/y", "kept")}) ==
           ipc::CacheError::None);
  }
  for (const auto& [name, info] : listing(d.path)) {
    if (name.find(".log") == std::string::npos && name != kFile) {
      std::filesystem::remove(d.path + "/" + name);
      break;
    }
  }
  CacheStore store(d.path, kFile, kLimit);
  EXPECT(store.usable());
  const auto cache = store.find("c");
  EXPECT(cache);
  EXPECT_EQ(cache->entries.size(), size_t{1});
  EXPECT(store.readBody(*cache->entries.begin()->second));
}

TEST(cache_store_a_wrong_size_body_is_not_read) {
  Directory d;
  std::string body;
  {
    CacheStore store(d.path, kFile, kLimit);
    std::shared_ptr<StoredCache> cache;
    EXPECT(store.open("c", cache) == ipc::CacheError::None);
    EXPECT(store.put(cache, {entryOf("https://a.test/x", "0123456789")}) == ipc::CacheError::None);
  }
  for (const auto& [name, info] : listing(d.path)) {
    if (name != kFile) {
      std::ofstream(d.path + "/" + name, std::ios::trunc) << "short";
      break;
    }
  }
  CacheStore store(d.path, kFile, kLimit);
  EXPECT_EQ(store.entryCount(), size_t{0});
}

TEST(cache_store_damaged_log_tail_is_tolerated) {
  Directory d;
  {
    CacheStore store(d.path, kFile, kLimit);
    std::shared_ptr<StoredCache> cache;
    EXPECT(store.open("c", cache) == ipc::CacheError::None);
    EXPECT(store.put(cache, {entryOf("https://a.test/x", "bytes")}) == ipc::CacheError::None);
  }
  {
    std::ofstream log(d.path + "/" + kFile, std::ios::app | std::ios::binary);
    log << "\x01\x02 not a record";
  }
  CacheStore store(d.path, kFile, kLimit);
  EXPECT(store.usable());
  EXPECT_EQ(store.entryCount(), size_t{1});
}

TEST(cache_store_looking_at_an_origin_writes_nothing) {
  Directory d;
  const std::string dir = d.path + "/caches";
  std::filesystem::create_directory(dir);
  {
    CacheStore store(dir, kFile, kLimit);
    std::shared_ptr<StoredCache> cache;
    EXPECT(store.open("c", cache) == ipc::CacheError::None);
    EXPECT(store.put(cache, {entryOf("https://a.test/x", "bytes")}) == ipc::CacheError::None);
  }
  const auto before = listing(dir);
  EXPECT_EQ(before.size(), size_t{2});
  {
    CacheStore store(dir, kFile, kLimit);
    std::shared_ptr<StoredCache> cache;
    EXPECT(store.open("c", cache) == ipc::CacheError::None);
    EXPECT(store.find("c"));
    EXPECT(store.names() == (std::vector<std::string>{"c"}));
    EXPECT(store.readBody(*cache->entries.begin()->second));
  }
  EXPECT(listing(dir) == before);
}

TEST(cache_store_an_origin_that_is_only_looked_at_makes_no_file) {
  Directory d;
  // The directory is made by the profile, as it is in the browser; the store only makes the file.
  const std::string dir = d.path + "/caches";
  std::filesystem::create_directory(dir);
  CacheStore store(dir, kFile, kLimit);
  EXPECT(store.usable());
  EXPECT(store.names().empty());
  EXPECT(!store.find("c"));
  EXPECT(listing(dir).empty());
  std::shared_ptr<StoredCache> cache;
  EXPECT(store.open("c", cache) == ipc::CacheError::None);
  EXPECT(std::filesystem::exists(dir + "/" + kFile));
}

TEST(cache_store_without_its_directory_nothing_is_made) {
  Directory d;
  CacheStore store(d.path + "/missing", kFile, kLimit);
  EXPECT(store.usable());
  EXPECT(!std::filesystem::exists(d.path + "/missing"));
}

TEST(cache_store_clearing_removes_everything_and_held_caches_are_gone) {
  Directory d;
  CacheStore store(d.path, kFile, kLimit);
  std::shared_ptr<StoredCache> cache;
  EXPECT(store.open("c", cache) == ipc::CacheError::None);
  EXPECT(store.put(cache, {entryOf("https://a.test/x", "bytes")}) == ipc::CacheError::None);
  store.clear();
  EXPECT(listing(d.path).empty());
  EXPECT(store.names().empty());
  EXPECT_EQ(store.bytes(), uint64_t{0});
  EXPECT(store.put(cache, {entryOf("https://a.test/y")}) == ipc::CacheError::Gone);
  store.release(cache);
  EXPECT_EQ(store.bytes(), uint64_t{0});
  std::shared_ptr<StoredCache> again;
  EXPECT(store.open("c", again) == ipc::CacheError::None);
  EXPECT(store.put(again, {entryOf("https://a.test/z", "new")}) == ipc::CacheError::None);
  EXPECT_EQ(store.entryCount(), size_t{1});
}

TEST(cache_store_drop_removes_one_entry_and_keeps_it_removed) {
  Directory d;
  {
    CacheStore store(d.path, kFile, kLimit);
    std::shared_ptr<StoredCache> cache;
    EXPECT(store.open("c", cache) == ipc::CacheError::None);
    EXPECT(store.put(cache, {entryOf("https://a.test/x"), entryOf("https://a.test/y")}) == ipc::CacheError::None);
    store.drop(cache, {cache->entries.begin()->first});
    EXPECT_EQ(store.entryCount(), size_t{1});
  }
  CacheStore store(d.path, kFile, kLimit);
  EXPECT_EQ(store.entryCount(), size_t{1});
}

TEST(cache_store_two_origins_in_one_directory_do_not_mix) {
  Directory d;
  CacheStore one(d.path, "https_443_a.test", kLimit);
  CacheStore two(d.path, "https_443_b.test", kLimit);
  std::shared_ptr<StoredCache> a, b;
  EXPECT(one.open("same", a) == ipc::CacheError::None);
  EXPECT(two.open("same", b) == ipc::CacheError::None);
  EXPECT(one.put(a, {entryOf("https://a.test/x", "one")}) == ipc::CacheError::None);
  EXPECT(two.put(b, {entryOf("https://b.test/x", "two")}) == ipc::CacheError::None);
  one.clear();
  EXPECT_EQ(two.entryCount(), size_t{1});
  EXPECT(two.readBody(*b->entries.begin()->second) == std::optional<std::string>("two"));
}

TEST(cache_store_a_clear_then_a_new_cache_makes_a_working_log) {
  Directory d;
  CacheStore store(d.path, kFile, kLimit);
  std::shared_ptr<StoredCache> first;
  EXPECT(store.open("c", first) == ipc::CacheError::None);
  EXPECT(store.put(first, {entryOf("https://a.test/x", "old")}) == ipc::CacheError::None);
  store.clear();
  EXPECT(listing(d.path).empty());
  std::shared_ptr<StoredCache> cache;
  EXPECT(store.open("c", cache) == ipc::CacheError::None);
  EXPECT(store.put(cache, {entryOf("https://a.test/y", "new")}) == ipc::CacheError::None);
  CacheStore again(d.path, kFile, kLimit);
  EXPECT(again.names() == (std::vector<std::string>{"c"}));
  const auto found = again.find("c");
  EXPECT(found && found->entries.size() == 1);
  EXPECT(found && again.readBody(*found->entries.begin()->second) == std::optional<std::string>("new"));
}

TEST(cache_store_a_doomed_cache_released_after_a_clear_changes_nothing) {
  Directory d;
  CacheStore store(d.path, kFile, kLimit);
  std::shared_ptr<StoredCache> old;
  EXPECT(store.open("c", old) == ipc::CacheError::None);
  EXPECT(store.put(old, {entryOf("https://a.test/x", "aaaa")}) == ipc::CacheError::None);
  const auto held = eraseName(store, "c");  // deleted by name, still held
  store.clear();
  std::shared_ptr<StoredCache> fresh;
  EXPECT(store.open("c", fresh) == ipc::CacheError::None);
  EXPECT(store.put(fresh, {entryOf("https://a.test/y", "bb")}) == ipc::CacheError::None);
  const uint64_t bytes = store.bytes();
  const size_t count = store.entryCount();
  const auto before = listing(d.path);
  store.release(held);
  EXPECT(store.bytes() == bytes);
  EXPECT(store.entryCount() == count);
  EXPECT(listing(d.path) == before);
  EXPECT(store.readBody(*fresh->entries.begin()->second) == std::optional<std::string>("bb"));
}

TEST(cache_store_a_change_the_log_cannot_record_is_undone) {
  Directory d;
  CacheStore store(d.path, kFile, kLimit);
  std::shared_ptr<StoredCache> cache;
  EXPECT(store.open("c", cache) == ipc::CacheError::None);
  EXPECT(store.put(cache, {entryOf("https://a.test/x", "old")}) == ipc::CacheError::None);
  const uint64_t bytes = store.bytes();
  const uintmax_t logSize = std::filesystem::file_size(d.path + "/" + kFile);
  const uint64_t seq = cache->entries.begin()->first;
  {
    FileSizeLimit limit(logSize);
    // A put replaces the old entry; its body is written, but the record is not.
    EXPECT(store.put(cache, {entryOf("https://a.test/x", "new")}) == ipc::CacheError::Quota);
    EXPECT(store.drop(cache, {seq}) == ipc::CacheError::Failed);
    std::shared_ptr<StoredCache> out;
    EXPECT(store.erase("c", out) == ipc::CacheError::Failed);
    EXPECT(!out);
  }
  EXPECT(store.find("c") == cache);
  EXPECT(store.entryCount() == 1);
  EXPECT(store.bytes() == bytes);
  EXPECT_EQ(listing(d.path).size(), size_t{2});  // the new body is gone again; the old one is kept
  EXPECT(store.readBody(*cache->entries.begin()->second) == std::optional<std::string>("old"));
  CacheStore again(d.path, kFile, kLimit);
  const auto reread = again.find("c");
  EXPECT(reread && reread->entries.size() == 1);
  EXPECT(reread && again.readBody(*reread->entries.begin()->second) == std::optional<std::string>("old"));
}
