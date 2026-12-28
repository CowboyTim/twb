#include "browser/cache_match.h"
#include "test.h"

using namespace twb;
using namespace twb::browser;

namespace {

ipc::CachedHead headOf(const std::string& url, const std::string& vary = "",
                       std::vector<ipc::CachedHeader> headers = {}) {
  ipc::CachedHead h;
  h.url = url;
  h.method = "GET";
  h.vary = vary;
  h.headers = std::move(headers);
  return h;
}

ipc::CacheQuery queryOf(const std::string& url, std::string method = "GET",
                        std::vector<ipc::CachedHeader> headers = {}) {
  ipc::CacheQuery q;
  q.url = url;
  q.method = std::move(method);
  q.headers = std::move(headers);
  return q;
}

}  // namespace

TEST(cache_match_only_get_matches_unless_the_method_is_ignored) {
  const ipc::CachedHead entry = headOf("https://a.test/x");
  EXPECT(cacheMatches(entry, queryOf("https://a.test/x", "GET")));
  EXPECT(!cacheMatches(entry, queryOf("https://a.test/x", "HEAD")));
  EXPECT(!cacheMatches(entry, queryOf("https://a.test/x", "POST")));
  ipc::CacheQuery ignoring = queryOf("https://a.test/x", "POST");
  ignoring.ignoresMethod = true;
  EXPECT(cacheMatches(entry, ignoring));
}

TEST(cache_match_fragments_are_not_part_of_the_url) {
  EXPECT(cacheMatches(headOf("https://a.test/x#top"), queryOf("https://a.test/x")));
  EXPECT(cacheMatches(headOf("https://a.test/x"), queryOf("https://a.test/x#other")));
  EXPECT(!cacheMatches(headOf("https://a.test/x"), queryOf("https://a.test/y#x")));
}

TEST(cache_match_ignores_search_only_when_asked) {
  const ipc::CachedHead entry = headOf("https://a.test/x?a=1");
  EXPECT(!cacheMatches(entry, queryOf("https://a.test/x?b=2")));
  ipc::CacheQuery ignoring = queryOf("https://a.test/x?b=2");
  ignoring.ignoresSearch = true;
  EXPECT(cacheMatches(entry, ignoring));
  ipc::CacheQuery other = queryOf("https://a.test/y?b=2");
  other.ignoresSearch = true;
  EXPECT(!cacheMatches(entry, other));
}

TEST(cache_match_vary_names_compare_header_values_without_case) {
  const ipc::CachedHead entry =
      headOf("https://a.test/x", "Accept, X-Lang", {{"accept", "text"}, {"x-lang", "en"}});
  EXPECT(cacheMatches(entry, queryOf("https://a.test/x", "GET", {{"ACCEPT", "text"}, {"X-LANG", "en"}})));
  EXPECT(!cacheMatches(entry, queryOf("https://a.test/x", "GET", {{"accept", "text"}, {"x-lang", "fr"}})));
  EXPECT(!cacheMatches(entry, queryOf("https://a.test/x", "GET", {{"accept", "text"}})));
}

TEST(cache_match_every_vary_name_must_match) {
  const ipc::CachedHead entry = headOf("https://a.test/x", "accept-language, accept-encoding",
                                       {{"accept-language", "en"}, {"accept-encoding", "gzip"}});
  EXPECT(!cacheMatches(entry, queryOf("https://a.test/x", "GET",
                                      {{"accept-language", "en"}, {"accept-encoding", "br"}})));
  EXPECT(cacheMatches(entry, queryOf("https://a.test/x", "GET",
                                     {{"accept-language", "en"}, {"accept-encoding", "gzip"}})));
}

TEST(cache_match_ignores_vary_when_asked) {
  const ipc::CachedHead entry = headOf("https://a.test/x", "accept", {{"accept", "text"}});
  ipc::CacheQuery ignoring = queryOf("https://a.test/x", "GET", {{"accept", "image"}});
  ignoring.ignoresVary = true;
  EXPECT(cacheMatches(entry, ignoring));
}

TEST(cache_match_vary_star_matches_nothing) {
  EXPECT(!cacheMatches(headOf("https://a.test/x", "*"), queryOf("https://a.test/x")));
  std::vector<std::string> names;
  EXPECT(!parseVary("accept, *", names));
}

TEST(cache_match_parse_vary_splits_trims_and_lowers) {
  std::vector<std::string> names;
  EXPECT(parseVary(" Accept ,, X-Y\t,Accept-Language", names));
  EXPECT_EQ(names.size(), size_t{3});
  EXPECT(names[0] == "accept");
  EXPECT(names[1] == "x-y");
  EXPECT(names[2] == "accept-language");
  EXPECT(parseVary("", names));
  EXPECT(names.empty());
}

TEST(cache_match_several_values_of_a_header_are_joined) {
  const ipc::CachedHead entry = headOf("https://a.test/x", "x-a", {{"x-a", "1"}, {"x-a", "2"}});
  EXPECT(cacheMatches(entry, queryOf("https://a.test/x", "GET", {{"x-a", "1"}, {"x-a", "2"}})));
  EXPECT(!cacheMatches(entry, queryOf("https://a.test/x", "GET", {{"x-a", "1"}})));
}

TEST(cache_match_a_header_missing_on_both_sides_matches) {
  EXPECT(cacheMatches(headOf("https://a.test/x", "x-z"), queryOf("https://a.test/x")));
  EXPECT(!cacheMatches(headOf("https://a.test/x", "x-z"), queryOf("https://a.test/x", "GET", {{"x-z", ""}})));
}

TEST(cache_match_query_of_a_head_has_no_options) {
  const ipc::CacheQuery q = cacheQueryOf(headOf("https://a.test/x?q", "accept", {{"accept", "text"}}));
  EXPECT(q.url == "https://a.test/x?q");
  EXPECT(q.method == "GET");
  EXPECT(!q.ignoresSearch && !q.ignoresMethod && !q.ignoresVary);
  EXPECT_EQ(q.headers.size(), size_t{1});
}
