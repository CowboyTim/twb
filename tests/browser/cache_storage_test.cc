#include <filesystem>
#include <map>
#include <set>

#include "base/log.h"
#include "browser/cache_storage.h"
#include "browser/site_storage.h"
#include "ipc/serialize.h"
#include "test.h"

using namespace twb;
using namespace twb::browser;

namespace {

struct Directory {
  std::string path;
  Directory() {
    std::string name = (std::filesystem::temp_directory_path() / "twb-cache-storage-XXXXXX").string();
    TWB_CHECK(::mkdtemp(name.data()));
    path = name;
  }
  ~Directory() { std::filesystem::remove_all(path); }
};

std::map<std::string, std::pair<uintmax_t, std::filesystem::file_time_type>> listing(const std::string& dir) {
  std::map<std::string, std::pair<uintmax_t, std::filesystem::file_time_type>> out;
  for (const auto& e : std::filesystem::directory_iterator(dir)) out[e.path().filename().string()] = {e.file_size(), e.last_write_time()};
  return out;
}

struct FakeHost : CacheStorage::Host {
  std::set<std::string> allowed;
  size_t queuedValue = 0;
  size_t queued(uint32_t) override { return queuedValue; }
  std::vector<std::pair<uint32_t, ipc::BrowserToRenderer>> sent;
  bool mayUseCaches(uint32_t, const std::string& origin) override { return allowed.contains(origin); }
  void send(uint32_t process, ipc::BrowserToRenderer message) override { sent.emplace_back(process, std::move(message)); }

  std::vector<const ipc::CacheAnswer*> answers() const {
    std::vector<const ipc::CacheAnswer*> out;
    for (const auto& [p, m] : sent) {
      if (const auto* a = std::get_if<ipc::CacheAnswer>(&m)) out.push_back(a);
    }
    return out;
  }
  std::vector<const ipc::CacheFound*> found() const {
    std::vector<const ipc::CacheFound*> out;
    for (const auto& [p, m] : sent) {
      if (const auto* f = std::get_if<ipc::CacheFound>(&m)) out.push_back(f);
    }
    return out;
  }
  const ipc::CacheAnswer& lastAnswer() const { return *answers().back(); }
};

// Names as the renderer sends them: UTF-16, here for ASCII.
std::string u16(const std::string& s) {
  std::string out;
  for (char c : s) {
    out.push_back(c);
    out.push_back('\0');
  }
  return out;
}

template <typename T> ipc::Bytes encodeOf(const T& value) {
  const std::vector<uint8_t> bytes = ipc::encode(value);
  return ipc::Bytes::of(std::string(bytes.begin(), bytes.end()));
}

ipc::CachedHead headOf(const std::string& url, const std::string& vary = "", std::vector<ipc::CachedHeader> headers = {},
                       const std::string& method = "GET") {
  ipc::CachedHead h;
  h.url = url;
  h.method = method;
  h.vary = vary;
  h.headers = std::move(headers);
  h.details = "details";
  return h;
}

ipc::CacheQuery queryOf(const std::string& url, bool ignoresSearch = false, std::vector<ipc::CachedHeader> headers = {}) {
  ipc::CacheQuery q;
  q.url = url;
  q.method = "GET";
  q.headers = std::move(headers);
  q.ignoresSearch = ignoresSearch;
  return q;
}

ipc::CacheCall callOf(uint32_t request, const std::string& origin, ipc::CacheOp op, ipc::CacheId cache = 0,
                      std::optional<std::string> name = std::nullopt, std::optional<ipc::CacheQuery> query = {}) {
  ipc::CacheCall c;
  c.request = request;
  c.origin = origin;
  c.op = op;
  c.cache = cache;
  if (name) c.name.push_back(ipc::Bytes::of(*name));  // already UTF-16, as u16() makes it
  if (query) c.query.push_back(encodeOf(*query));
  return c;
}

ipc::CachePut putOf(uint32_t request, const std::string& origin, ipc::CacheId cache, uint32_t count,
                    const ipc::CachedHead& head, std::optional<std::string> body = std::string("body")) {
  ipc::CachePut p;
  p.request = request;
  p.origin = origin;
  p.cache = cache;
  p.count = count;
  p.head = encodeOf(head);
  if (body) p.body.push_back(ipc::Bytes::of(*body));
  return p;
}

ipc::CacheId openCache(CacheStorage& cs, FakeHost& host, uint32_t process, const std::string& origin,
                       const std::string& name) {
  cs.call(process, callOf(1000, origin, ipc::CacheOp::Open, 0, u16(name)));
  return host.lastAnswer().cache;
}

// Puts one entry for each URL, in one request.
void putAll(CacheStorage& cs, uint32_t process, uint32_t request, const std::string& origin, ipc::CacheId cache,
            const std::vector<std::string>& urls) {
  for (const std::string& url : urls) {
    EXPECT(cs.put(process, putOf(request, origin, cache, static_cast<uint32_t>(urls.size()), headOf(url))));
  }
}

std::vector<std::string> pagesOf(size_t n) {
  std::vector<std::string> urls;
  for (size_t i = 0; i < n; ++i) urls.push_back("https://a.test/p?" + std::to_string(i));
  return urls;
}

const std::string kOrigin = "https://a.test";

const ipc::CacheAnswer* answerFor(const FakeHost& host, uint32_t request) {
  for (const ipc::CacheAnswer* a : host.answers()) {
    if (a->request == request) return a;
  }
  return nullptr;
}

}  // namespace

TEST(cache_storage_open_has_names_and_delete) {
  FakeHost host;
  host.allowed.insert(kOrigin);
  CacheStorage cs(host, "");
  const ipc::CacheId one = openCache(cs, host, 1, kOrigin, "one");
  EXPECT(one != 0);
  EXPECT_EQ(openCache(cs, host, 1, kOrigin, "one"), one + 1);  // each open gives a new id
  cs.call(1, callOf(2, kOrigin, ipc::CacheOp::Has, 0, u16("one")));
  EXPECT(host.lastAnswer().value);
  cs.call(1, callOf(3, kOrigin, ipc::CacheOp::Has, 0, u16("two")));
  EXPECT(!host.lastAnswer().value);
  cs.call(1, callOf(4, kOrigin, ipc::CacheOp::Names));
  const auto names = ipc::decode<std::vector<std::string>>(
      std::span(reinterpret_cast<const uint8_t*>(host.lastAnswer().names.small.data()), host.lastAnswer().names.small.size()));
  EXPECT(names && names->size() == 1 && (*names)[0] == u16("one"));
  cs.call(1, callOf(5, kOrigin, ipc::CacheOp::Delete, 0, u16("one")));
  EXPECT(host.lastAnswer().value);
  cs.call(1, callOf(6, kOrigin, ipc::CacheOp::Delete, 0, u16("one")));
  EXPECT(!host.lastAnswer().value);
}

TEST(cache_storage_match_uses_the_options_and_the_order_of_caches) {
  FakeHost host;
  host.allowed.insert(kOrigin);
  CacheStorage cs(host, "");
  const ipc::CacheId first = openCache(cs, host, 1, kOrigin, "first");
  const ipc::CacheId second = openCache(cs, host, 1, kOrigin, "second");
  EXPECT(cs.put(1, putOf(10, kOrigin, second, 1, headOf("https://a.test/x?1", "", {}))));
  EXPECT(cs.put(1, putOf(11, kOrigin, first, 1, headOf("https://a.test/x?2"))));
  // Without a name, all caches in order: the one made first answers.
  cs.call(1, callOf(12, kOrigin, ipc::CacheOp::Match, 0, std::nullopt, queryOf("https://a.test/x?3", true)));
  EXPECT_EQ(host.found().size(), size_t{1});
  EXPECT(host.found()[0]->request == 12);
  EXPECT(ipc::decode<ipc::CachedHead>(std::span(reinterpret_cast<const uint8_t*>(host.found()[0]->head.small.data()),
                                                host.found()[0]->head.small.size()))
             ->url == "https://a.test/x?2");
  host.sent.clear();
  cs.call(1, callOf(13, kOrigin, ipc::CacheOp::Match, 0, u16("second"), queryOf("https://a.test/x?3")));
  EXPECT(host.found().empty());  // the query has no options: nothing in second matches
  EXPECT(host.lastAnswer().request == 13);
  host.sent.clear();
  cs.call(1, callOf(14, kOrigin, ipc::CacheOp::Match, first, std::nullopt, queryOf("https://a.test/x?1", false)));
  EXPECT(host.found().empty());
}

TEST(cache_storage_keys_and_match_all_send_at_most_a_batch) {
  for (const size_t n : {size_t{0}, size_t{1}, size_t{16}, size_t{17}, size_t{40}}) {
    FakeHost host;
    host.allowed.insert(kOrigin);
    CacheStorage cs(host, "");
    const ipc::CacheId cache = openCache(cs, host, 1, kOrigin, "c");
    putAll(cs, 1, 2, kOrigin, cache, pagesOf(n));
    host.sent.clear();
    EXPECT(cs.call(1, callOf(3, kOrigin, ipc::CacheOp::MatchAll, cache)));
    const size_t first = std::min(n, ipc::kCacheBatch);
    EXPECT_EQ(host.found().size(), first);
    // A batch of exactly kCacheBatch with nothing left is answered at once; otherwise the browser waits.
    EXPECT_EQ(host.answers().size(), n <= ipc::kCacheBatch ? size_t{1} : size_t{0});
    size_t received = first;
    while (received < n) {
      EXPECT(cs.moreCached(1, ipc::MoreCached{3}));
      received = std::min(n, received + ipc::kCacheBatch);
      EXPECT_EQ(host.found().size(), received);
    }
    EXPECT(!cs.moreCached(1, ipc::MoreCached{3}));  // nothing waits any more
    EXPECT_EQ(host.answers().size(), size_t{1});
    EXPECT(host.lastAnswer().request == 3);
    EXPECT(host.lastAnswer().error == ipc::CacheError::None);
  }
}

TEST(cache_storage_keys_send_no_bodies) {
  FakeHost host;
  host.allowed.insert(kOrigin);
  CacheStorage cs(host, "");
  const ipc::CacheId cache = openCache(cs, host, 1, kOrigin, "c");
  putAll(cs, 1, 2, kOrigin, cache, pagesOf(2));
  host.sent.clear();
  cs.call(1, callOf(3, kOrigin, ipc::CacheOp::Keys, cache));
  EXPECT_EQ(host.found().size(), size_t{2});
  EXPECT(host.found()[0]->body.empty());
}

TEST(cache_storage_a_result_still_delivers_entries_removed_while_it_waits) {
  FakeHost host;
  host.allowed.insert(kOrigin);
  CacheStorage cs(host, "");
  const ipc::CacheId cache = openCache(cs, host, 1, kOrigin, "c");
  putAll(cs, 1, 2, kOrigin, cache, pagesOf(17));
  host.sent.clear();
  cs.call(1, callOf(3, kOrigin, ipc::CacheOp::MatchAll, cache));
  EXPECT_EQ(host.found().size(), size_t{16});
  cs.call(1, callOf(4, kOrigin, ipc::CacheOp::Remove, cache, std::nullopt, queryOf("https://a.test/p?", true)));
  EXPECT(host.lastAnswer().value);
  cs.moreCached(1, ipc::MoreCached{3});
  EXPECT_EQ(host.found().size(), size_t{17});
  EXPECT(host.lastAnswer().request == 3);
}

TEST(cache_storage_a_put_of_two_entries_that_match_is_invalid) {
  FakeHost host;
  host.allowed.insert(kOrigin);
  CacheStorage cs(host, "");
  const ipc::CacheId cache = openCache(cs, host, 1, kOrigin, "c");
  EXPECT(cs.put(1, putOf(5, kOrigin, cache, 2, headOf("https://a.test/x#1"))));
  EXPECT(cs.put(1, putOf(5, kOrigin, cache, 2, headOf("https://a.test/x#2"))));
  EXPECT(host.lastAnswer().request == 5);
  EXPECT(host.lastAnswer().error == ipc::CacheError::Invalid);
  cs.call(1, callOf(6, kOrigin, ipc::CacheOp::Keys, cache));
  EXPECT(host.found().empty());
}

TEST(cache_storage_a_put_replaces_what_it_matches) {
  FakeHost host;
  host.allowed.insert(kOrigin);
  CacheStorage cs(host, "");
  const ipc::CacheId cache = openCache(cs, host, 1, kOrigin, "c");
  EXPECT(cs.put(1, putOf(5, kOrigin, cache, 1, headOf("https://a.test/x"), std::string("old"))));
  EXPECT(cs.put(1, putOf(6, kOrigin, cache, 1, headOf("https://a.test/x#f"), std::string("new"))));
  host.sent.clear();
  cs.call(1, callOf(7, kOrigin, ipc::CacheOp::MatchAll, cache));
  EXPECT_EQ(host.found().size(), size_t{1});
  EXPECT(host.found()[0]->body.size() == 1 && host.found()[0]->body[0].small == "new");
}

TEST(cache_storage_half_a_put_is_dropped_when_the_process_is_gone) {
  FakeHost host;
  host.allowed.insert(kOrigin);
  CacheStorage cs(host, "");
  const ipc::CacheId cache = openCache(cs, host, 1, kOrigin, "c");
  EXPECT(cs.put(1, putOf(5, kOrigin, cache, 2, headOf("https://a.test/x"))));
  cs.processGone(1);
  host.sent.clear();
  EXPECT(!cs.moreCached(1, ipc::MoreCached{5}));
  EXPECT(!cs.release(1, ipc::ReleaseCache{cache}));
  // Another process cannot see what was half put.
  const ipc::CacheId again = openCache(cs, host, 2, kOrigin, "c");
  cs.call(2, callOf(8, kOrigin, ipc::CacheOp::Keys, again));
  EXPECT(host.found().empty());
}

TEST(cache_storage_a_deleted_cache_still_works_for_who_holds_it) {
  Directory d;
  FakeHost host;
  host.allowed.insert(kOrigin);
  CacheStorage cs(host, d.path);
  const ipc::CacheId cache = openCache(cs, host, 1, kOrigin, "c");
  EXPECT(cs.put(1, putOf(5, kOrigin, cache, 1, headOf("https://a.test/x"), std::string("kept"))));
  cs.call(1, callOf(6, kOrigin, ipc::CacheOp::Delete, 0, u16("c")));
  EXPECT(host.lastAnswer().value);
  cs.call(1, callOf(7, kOrigin, ipc::CacheOp::Has, 0, u16("c")));
  EXPECT(!host.lastAnswer().value);
  host.sent.clear();
  cs.call(1, callOf(8, kOrigin, ipc::CacheOp::MatchAll, cache));
  EXPECT_EQ(host.found().size(), size_t{1});
  EXPECT(host.found()[0]->body.size() == 1 && host.found()[0]->body[0].small == "kept");
  EXPECT(cs.release(1, ipc::ReleaseCache{cache}));
  // The bodies go with the last holder.
  size_t bodies = 0;
  for (const auto& [name, info] : listing(d.path)) bodies += name != SiteStorage::fileNameFor(kOrigin) ? 1 : 0;
  EXPECT_EQ(bodies, size_t{0});
}

TEST(cache_storage_opening_writes_nothing_for_an_existing_cache) {
  Directory d;
  FakeHost host;
  host.allowed.insert(kOrigin);
  {
    CacheStorage cs(host, d.path);
    const ipc::CacheId cache = openCache(cs, host, 1, kOrigin, "c");
    EXPECT(cs.put(1, putOf(5, kOrigin, cache, 1, headOf("https://a.test/x"), std::string("body"))));
    cs.processGone(1);
  }
  const auto before = listing(d.path);
  EXPECT(!before.empty());
  CacheStorage cs(host, d.path);
  host.sent.clear();
  openCache(cs, host, 2, kOrigin, "c");
  cs.call(2, callOf(9, kOrigin, ipc::CacheOp::Has, 0, u16("c")));
  cs.call(2, callOf(10, kOrigin, ipc::CacheOp::Names));
  cs.call(2, callOf(11, kOrigin, ipc::CacheOp::MatchAll, host.lastAnswer().cache));
  cs.call(2, callOf(12, kOrigin, ipc::CacheOp::Keys));
  EXPECT(listing(d.path) == before);
}

TEST(cache_storage_a_missing_body_is_not_sent) {
  Directory d;
  FakeHost host;
  host.allowed.insert(kOrigin);
  {
    CacheStorage cs(host, d.path);
    const ipc::CacheId cache = openCache(cs, host, 1, kOrigin, "c");
    EXPECT(cs.put(1, putOf(5, kOrigin, cache, 2, headOf("https://a.test/x"), std::string("lost"))));
    EXPECT(cs.put(1, putOf(5, kOrigin, cache, 2, headOf("https://a.test/y"), std::string("kept"))));
  }
  const std::string logName = SiteStorage::fileNameFor(kOrigin);
  for (const auto& [name, info] : listing(d.path)) {
    if (name != logName) {
      std::filesystem::remove(d.path + "/" + name);
      break;
    }
  }
  CacheStorage cs(host, d.path);
  host.sent.clear();
  const ipc::CacheId cache = openCache(cs, host, 2, kOrigin, "c");
  cs.call(2, callOf(9, kOrigin, ipc::CacheOp::MatchAll, cache));
  EXPECT_EQ(host.found().size(), size_t{1});
  EXPECT(host.lastAnswer().error == ipc::CacheError::None);
}

TEST(cache_storage_two_origins_do_not_mix) {
  FakeHost host;
  host.allowed.insert(kOrigin);
  host.allowed.insert("https://b.test");
  CacheStorage cs(host, "");
  const ipc::CacheId a = openCache(cs, host, 1, kOrigin, "same");
  const ipc::CacheId b = openCache(cs, host, 1, "https://b.test", "same");
  EXPECT(cs.put(1, putOf(5, kOrigin, a, 1, headOf("https://a.test/x"))));
  host.sent.clear();
  cs.call(1, callOf(6, "https://b.test", ipc::CacheOp::Names));
  cs.call(1, callOf(7, "https://b.test", ipc::CacheOp::MatchAll, b));
  EXPECT(host.found().empty());
  // A cache of one origin cannot be used under another.
  EXPECT(!cs.call(1, callOf(8, kOrigin, ipc::CacheOp::MatchAll, b)));
}

TEST(cache_storage_clearing_removes_everything_and_held_caches_are_gone) {
  Directory d;
  FakeHost host;
  host.allowed.insert(kOrigin);
  CacheStorage cs(host, d.path);
  const ipc::CacheId cache = openCache(cs, host, 1, kOrigin, "c");
  EXPECT(cs.put(1, putOf(5, kOrigin, cache, 1, headOf("https://a.test/x"))));
  cs.clearAll();
  EXPECT(listing(d.path).empty());
  host.sent.clear();
  cs.call(1, callOf(6, kOrigin, ipc::CacheOp::MatchAll, cache));
  EXPECT(host.lastAnswer().error == ipc::CacheError::Gone);
  cs.call(1, callOf(7, kOrigin, ipc::CacheOp::Names));
  EXPECT(host.lastAnswer().error == ipc::CacheError::None);
}

TEST(cache_storage_incognito_writes_no_files) {
  Directory d;
  FakeHost host;
  host.allowed.insert(kOrigin);
  CacheStorage cs(host, "");
  const ipc::CacheId cache = openCache(cs, host, 1, kOrigin, "c");
  EXPECT(cs.put(1, putOf(5, kOrigin, cache, 1, headOf("https://a.test/x"))));
  EXPECT(listing(d.path).empty());
}

TEST(cache_storage_too_many_names_are_quota) {
  FakeHost host;
  host.allowed.insert(kOrigin);
  CacheStorage cs(host, "");
  for (size_t i = 0; i < kMaxCacheNames; ++i) openCache(cs, host, 1, kOrigin, "n" + std::to_string(i));
  cs.call(1, callOf(2, kOrigin, ipc::CacheOp::Open, 0, u16("one more")));
  EXPECT(host.lastAnswer().error == ipc::CacheError::Quota);
}

TEST(cache_storage_a_put_of_several_entries_counts_as_one_answer) {
  FakeHost host;
  host.allowed.insert(kOrigin);
  CacheStorage cs(host, "");
  const ipc::CacheId cache = openCache(cs, host, 1, kOrigin, "c");
  host.sent.clear();
  for (const std::string& url : pagesOf(3)) EXPECT(cs.put(1, putOf(9, kOrigin, cache, 3, headOf(url))));
  EXPECT_EQ(host.answers().size(), size_t{1});
  EXPECT(host.lastAnswer().error == ipc::CacheError::None);
}

// What a renderer must not be allowed to do.
TEST(cache_storage_hostile_calls_break_the_contract) {
  FakeHost host;
  host.allowed.insert(kOrigin);
  CacheStorage cs(host, "");
  const ipc::CacheId cache = openCache(cs, host, 1, kOrigin, "c");
  // Origins: not allowed, too long, or empty.
  EXPECT(!cs.call(1, callOf(2, "https://evil.test", ipc::CacheOp::Names)));
  EXPECT(!cs.call(1, callOf(2, "", ipc::CacheOp::Names)));
  EXPECT(!cs.call(1, callOf(2, std::string(ipc::kMaxCacheOrigin + 1, 'a'), ipc::CacheOp::Names)));
  // Unknown or unheld cache, and a cache of the wrong origin.
  EXPECT(!cs.call(1, callOf(3, kOrigin, ipc::CacheOp::Keys, 999)));
  EXPECT(!cs.call(2, callOf(3, kOrigin, ipc::CacheOp::Keys, cache)));
  // Operations with the wrong fields.
  EXPECT(!cs.call(1, callOf(4, kOrigin, ipc::CacheOp::Open)));
  EXPECT(!cs.call(1, callOf(4, kOrigin, ipc::CacheOp::Match, cache, u16("c"), queryOf("https://a.test/x"))));
  EXPECT(!cs.call(1, callOf(4, kOrigin, ipc::CacheOp::Remove, 0, std::nullopt, queryOf("https://a.test/x"))));
  EXPECT(!cs.call(1, callOf(4, kOrigin, ipc::CacheOp::Match, cache, std::nullopt)));
  EXPECT(!cs.call(1, callOf(4, kOrigin, ipc::CacheOp::Names, cache)));
  // An odd-sized name is not UTF-16.
  ipc::CacheCall odd = callOf(5, kOrigin, ipc::CacheOp::Has);
  odd.name.push_back(ipc::Bytes::of("abc"));
  EXPECT(!cs.call(1, odd));
  // An op out of range.
  ipc::CacheCall bad = callOf(5, kOrigin, ipc::CacheOp::Names);
  bad.op = static_cast<ipc::CacheOp>(200);
  EXPECT(!cs.call(1, bad));
  // A query that is not a query.
  ipc::CacheCall junk = callOf(5, kOrigin, ipc::CacheOp::Keys, cache);
  junk.query.push_back(ipc::Bytes::of("\xff\xff\xff"));
  EXPECT(!cs.call(1, junk));
  // Puts: the count, the body, the method and Vary.
  EXPECT(!cs.put(1, putOf(6, kOrigin, cache, 0, headOf("https://a.test/x"))));
  EXPECT(!cs.put(1, putOf(6, kOrigin, cache, ipc::kMaxCachePut + 1, headOf("https://a.test/x"))));
  EXPECT(!cs.put(1, putOf(6, kOrigin, cache, 1, headOf("https://a.test/x", "", {}, "POST"))));
  EXPECT(!cs.put(1, putOf(6, kOrigin, cache, 1, headOf("https://a.test/x", "*"))));
  ipc::CachePut twoBodies = putOf(6, kOrigin, cache, 1, headOf("https://a.test/x"));
  twoBodies.body.push_back(ipc::Bytes::of("more"));
  EXPECT(!cs.put(1, twoBodies));
  EXPECT(!cs.put(2, putOf(6, kOrigin, cache, 1, headOf("https://a.test/x"))));  // not held by process 2
  // A put whose count changes within the request.
  EXPECT(cs.put(1, putOf(7, kOrigin, cache, 2, headOf("https://a.test/x"))));
  EXPECT(!cs.put(1, putOf(7, kOrigin, cache, 3, headOf("https://a.test/y"))));
  cs.processGone(1);
}

TEST(cache_storage_more_cached_and_release_without_a_request_break_the_contract) {
  FakeHost host;
  host.allowed.insert(kOrigin);
  CacheStorage cs(host, "");
  EXPECT(!cs.moreCached(1, ipc::MoreCached{3}));
  EXPECT(!cs.release(1, ipc::ReleaseCache{7}));
  const ipc::CacheId cache = openCache(cs, host, 1, kOrigin, "c");
  EXPECT(!cs.moreCached(1, ipc::MoreCached{3}));
  EXPECT(cs.release(1, ipc::ReleaseCache{cache}));
  EXPECT(!cs.release(1, ipc::ReleaseCache{cache}));
}

TEST(cache_storage_damaged_names_and_vary_are_refused) {
  FakeHost host;
  host.allowed.insert(kOrigin);
  CacheStorage cs(host, "");
  const ipc::CacheId cache = openCache(cs, host, 1, kOrigin, "c");
  // A header name in the query that is not lower case is compared without case: this still works.
  EXPECT(cs.put(1, putOf(8, kOrigin, cache, 1, headOf("https://a.test/x", "Accept", {{"accept", "text"}}))));
  host.sent.clear();
  cs.call(1, callOf(9, kOrigin, ipc::CacheOp::Match, 0, u16("c"),
                    queryOf("https://a.test/x", false, {{"ACCEPT", "text"}})));
  EXPECT_EQ(host.found().size(), size_t{1});
}

TEST(cache_storage_an_origin_in_memory_keeps_its_caches_until_the_session_ends) {
  FakeHost host;
  host.allowed.insert(kOrigin);
  CacheStorage cs(host, "");
  const ipc::CacheId cache = openCache(cs, host, 1, kOrigin, "c");
  EXPECT(cs.put(1, putOf(5, kOrigin, cache, 1, headOf("https://a.test/x"))));
  cs.processGone(1);  // nobody uses the origin now
  cs.call(2, callOf(6, kOrigin, ipc::CacheOp::Has, 0, u16("c")));
  EXPECT(host.lastAnswer().value);
  const ipc::CacheId again = openCache(cs, host, 2, kOrigin, "c");
  host.sent.clear();
  cs.call(2, callOf(7, kOrigin, ipc::CacheOp::Keys, again));
  EXPECT_EQ(host.found().size(), size_t{1});
}

TEST(cache_storage_incognito_sessions_share_one_limit_for_their_origins) {
  FakeHost host;
  host.allowed.insert(kOrigin);
  host.allowed.insert("https://b.test");
  CacheLimits limits;
  limits.memoryOrigin = uint64_t{1} << 20;
  limits.memorySession = 3000;  // one entry of 1000 bytes fits; two do not
  CacheStorage cs(host, "", limits);
  const ipc::CacheId a = openCache(cs, host, 1, kOrigin, "c");
  const ipc::CacheId b = openCache(cs, host, 1, "https://b.test", "c");
  EXPECT(cs.put(1, putOf(5, kOrigin, a, 1, headOf("https://a.test/x"), std::string(1000, 'x'))));
  EXPECT(host.lastAnswer().error == ipc::CacheError::None);
  EXPECT(cs.put(1, putOf(6, "https://b.test", b, 1, headOf("https://b.test/x"), std::string(1000, 'x'))));
  EXPECT(host.lastAnswer().request == 6);
  EXPECT(host.lastAnswer().error == ipc::CacheError::Quota);
}

TEST(cache_storage_a_process_has_a_limit_of_unfinished_puts) {
  FakeHost host;
  host.allowed.insert(kOrigin);
  CacheLimits limits;
  limits.puts = 2;
  CacheStorage cs(host, "", limits);
  const ipc::CacheId cache = openCache(cs, host, 1, kOrigin, "c");
  EXPECT(cs.put(1, putOf(10, kOrigin, cache, 2, headOf("https://a.test/x"), std::string("a"))));
  EXPECT(cs.put(1, putOf(11, kOrigin, cache, 2, headOf("https://a.test/y"), std::string("a"))));
  EXPECT(!cs.put(1, putOf(12, kOrigin, cache, 2, headOf("https://a.test/z"), std::string("a"))));
  EXPECT(cs.put(2, putOf(12, kOrigin, cache, 2, headOf("https://a.test/z"), std::string("a"))) == false);  // not its cache
}

TEST(cache_storage_the_unfinished_puts_of_a_process_share_the_byte_limit) {
  FakeHost host;
  host.allowed.insert(kOrigin);
  CacheLimits limits;
  limits.memoryOrigin = 4000;  // for the unfinished puts together, and for one origin
  CacheStorage cs(host, "", limits);
  const ipc::CacheId cache = openCache(cs, host, 1, kOrigin, "c");
  // Four puts of 923 bytes each are unfinished: 3692 bytes. The fifth does not fit, and gets Quota when it is done.
  for (uint32_t r = 30; r < 34; ++r) {
    EXPECT(cs.put(1, putOf(r, kOrigin, cache, 2, headOf("https://a.test/r" + std::to_string(r)), std::string(900, 'x'))));
  }
  EXPECT(cs.put(1, putOf(34, kOrigin, cache, 2, headOf("https://a.test/r34"), std::string(900, 'x'))));
  EXPECT(cs.put(1, putOf(34, kOrigin, cache, 2, headOf("https://a.test/z"), std::nullopt)));
  EXPECT(answerFor(host, 34) && answerFor(host, 34)->error == ipc::CacheError::Quota);
  // Request 30 completes: its entries fit, and the process's bytes were released.
  EXPECT(cs.put(1, putOf(30, kOrigin, cache, 2, headOf("https://a.test/last"), std::nullopt)));
  EXPECT(answerFor(host, 30) && answerFor(host, 30)->error == ipc::CacheError::None);
}

TEST(cache_storage_a_process_has_a_limit_of_waiting_results_and_of_held_caches) {
  FakeHost host;
  host.allowed.insert(kOrigin);
  CacheLimits limits;
  limits.results = 1;
  limits.held = 1;
  CacheStorage cs(host, "", limits);
  const ipc::CacheId cache = openCache(cs, host, 1, kOrigin, "c");
  EXPECT(!cs.call(1, callOf(2, kOrigin, ipc::CacheOp::Open, 0, u16("d"))));  // a second held cache
  putAll(cs, 1, 5, kOrigin, cache, pagesOf(17));
  host.sent.clear();
  EXPECT(cs.call(1, callOf(6, kOrigin, ipc::CacheOp::MatchAll, cache)));  // waits after 16
  EXPECT(!cs.call(1, callOf(7, kOrigin, ipc::CacheOp::MatchAll, cache)));  // a second waiting result
  EXPECT(cs.moreCached(1, ipc::MoreCached{6}));
  EXPECT(answerFor(host, 6) && answerFor(host, 6)->error == ipc::CacheError::None);
}

TEST(cache_storage_a_process_that_leaves_its_messages_unread_gets_no_bodies) {
  FakeHost host;
  host.allowed.insert(kOrigin);
  CacheStorage cs(host, "");
  const ipc::CacheId cache = openCache(cs, host, 1, kOrigin, "c");
  putAll(cs, 1, 5, kOrigin, cache, pagesOf(17));
  host.sent.clear();
  host.queuedValue = 5000;
  EXPECT(cs.call(1, callOf(6, kOrigin, ipc::CacheOp::MatchAll, cache)));
  EXPECT(host.found().empty());
  EXPECT(answerFor(host, 6) && answerFor(host, 6)->error == ipc::CacheError::Failed);
  host.queuedValue = 0;
  host.sent.clear();
  EXPECT(cs.call(1, callOf(7, kOrigin, ipc::CacheOp::MatchAll, cache)));  // 17 results: 16 wait
  EXPECT_EQ(host.found().size(), size_t{16});
  host.queuedValue = 5000;
  host.sent.clear();
  EXPECT(cs.moreCached(1, ipc::MoreCached{7}));
  EXPECT(host.found().empty());
  EXPECT(answerFor(host, 7) && answerFor(host, 7)->error == ipc::CacheError::Failed);
}

TEST(cache_storage_after_a_clear_a_new_put_makes_a_working_log) {
  Directory d;
  FakeHost host;
  host.allowed.insert(kOrigin);
  {
    CacheStorage cs(host, d.path);
    const ipc::CacheId cache = openCache(cs, host, 1, kOrigin, "c");
    EXPECT(cs.put(1, putOf(5, kOrigin, cache, 1, headOf("https://a.test/x"), std::string("old"))));
    cs.clearAll();
    EXPECT(listing(d.path).empty());
    const ipc::CacheId fresh = openCache(cs, host, 1, kOrigin, "c");
    EXPECT(cs.put(1, putOf(6, kOrigin, fresh, 1, headOf("https://a.test/y"), std::string("new"))));
    EXPECT(host.lastAnswer().error == ipc::CacheError::None);
  }
  CacheStorage reopened(host, d.path);
  host.sent.clear();
  const ipc::CacheId again = openCache(reopened, host, 2, kOrigin, "c");
  reopened.call(2, callOf(7, kOrigin, ipc::CacheOp::MatchAll, again));
  EXPECT_EQ(host.found().size(), size_t{1});
  EXPECT(host.found()[0]->body.size() == 1 && host.found()[0]->body[0].small == "new");
}

TEST(cache_storage_a_held_cache_deleted_before_a_clear_releases_without_touching_new_files) {
  Directory d;
  FakeHost host;
  host.allowed.insert(kOrigin);
  CacheStorage cs(host, d.path);
  const ipc::CacheId old = openCache(cs, host, 1, kOrigin, "c");
  EXPECT(cs.put(1, putOf(5, kOrigin, old, 1, headOf("https://a.test/x"), std::string("aaaa"))));
  cs.call(1, callOf(6, kOrigin, ipc::CacheOp::Delete, 0, u16("c")));  // doomed: still held by id `old`
  cs.clearAll();
  const ipc::CacheId fresh = openCache(cs, host, 1, kOrigin, "d");
  EXPECT(cs.put(1, putOf(7, kOrigin, fresh, 1, headOf("https://a.test/y"), std::string("bb"))));
  const auto before = listing(d.path);
  EXPECT(cs.release(1, ipc::ReleaseCache{old}));
  EXPECT(listing(d.path) == before);
  host.sent.clear();
  cs.call(1, callOf(8, kOrigin, ipc::CacheOp::MatchAll, fresh));
  EXPECT_EQ(host.found().size(), size_t{1});
  EXPECT(host.found()[0]->body.size() == 1 && host.found()[0]->body[0].small == "bb");
}
