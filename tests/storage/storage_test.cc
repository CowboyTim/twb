#include <sys/resource.h>

#include <csignal>
#include <filesystem>
#include <fstream>
#include <map>

#include "base/log.h"
#include "storage/file.h"
#include "storage/json.h"
#include "storage/record_log.h"
#include "test.h"

using namespace twb;
using namespace twb::storage;

namespace {

struct Directory {
  std::string path;
  Directory() {
    char name[] = "/tmp/twb-storage-test-XXXXXX";
    TWB_CHECK(::mkdtemp(name));
    path = name;
  }
  ~Directory() { std::filesystem::remove_all(path); }
};

struct Map {
  std::map<std::string, std::string> data;
  std::unique_ptr<RecordLog> log;
  explicit Map(const std::string& path) {
    log = RecordLog::open(
        path,
        [this](std::string_view k, std::optional<std::string_view> v) {
          data.erase(std::string(k));
          if (v) data.emplace(k, *v);
        },
        [this](const RecordLog::Put& put) {
          for (const auto& [k, v] : data) put(k, v);
        });
  }
  void put(const std::string& k, const std::string& v) {
    data[k] = v;
    log->put(k, v);
  }
  void erase(const std::string& k) {
    data.erase(k);
    log->erase(k);
  }
};

std::string normal(std::string_view text) {
  const auto v = Json::parse(text);
  return v ? v->toString() : "INVALID";
}

}  // namespace

TEST(json_round_trip) {
  EXPECT_EQ(normal(R"( {"a": [1, -2.5e3, true, false, null, "x"], "b": {}} )"),
            R"({"a":[1,-2500,true,false,null,"x"],"b":{}})");
  EXPECT_EQ(normal(R"("\u00e9\ud83d\ude00\n\"\\")"), "\"\u00e9\U0001F600\\u000a\\\"\\\\\"");
  const auto v = Json::parse(R"({"a":{"b":"c"}})");
  EXPECT_EQ(*v->find("a")->find("b")->asString(), "c");
  EXPECT(!v->find("x") && !v->asArray());
  EXPECT_EQ(v->toString(true), "{\n  \"a\": {\n    \"b\": \"c\"\n  }\n}\n");
}

TEST(json_rejects_what_is_not) {
  for (const std::string_view bad :
       {"", "{", "[1,]", "{\"a\"}", "{a:1}", "01", "1.", "1e", "+1", "tru", "\"", "\"\\x\"", "\"\n\"",
        "\"\\ud800\"", "\"\\udc00\"", "1 2", "[1}", "'a'", "NaN", "\"\\u12\""}) {
    EXPECT_EQ(normal(bad), "INVALID");
  }
  EXPECT_EQ(normal(std::string(100000, '[')), "INVALID");
}

TEST(files_are_replaced_whole) {
  const Directory d;
  const std::string path = d.path + "/a/b/file";
  EXPECT(makeDirectory(d.path + "/a/b"));
  EXPECT(!readFile(path));
  EXPECT(replaceFile(path, "one"));
  EXPECT(replaceFile(path, "two"));
  EXPECT_EQ(*readFile(path), "two");
  EXPECT_EQ(std::filesystem::file_size(path), 3u);
  EXPECT((std::filesystem::status(path).permissions() & std::filesystem::perms::others_all) ==
         std::filesystem::perms::none);
  EXPECT(!replaceFile("/proc/nowhere/file", "x"));
}

TEST(lock_excludes_others) {
  const Directory d;
  UniqueFd first = lockFile(d.path + "/lock");
  EXPECT(first);
  EXPECT(!lockFile(d.path + "/lock"));
  first.reset();
  EXPECT(lockFile(d.path + "/lock"));
}

TEST(log_keeps_changes) {
  const Directory d;
  const std::string path = d.path + "/log";
  std::map<std::string, std::string> expected;
  {
    Map m(path);
    m.put("a", "1");
    m.put("b", std::string("\0\n", 2));
    m.put("a", "2");
    m.put("c", "");
    m.erase("b");
    expected = m.data;
  }
  EXPECT(Map(path).data == expected);
  EXPECT_EQ(expected.size(), 2u);
}

TEST(log_survives_damage) {
  const Directory d;
  const std::string path = d.path + "/log";
  {
    Map m(path);
    for (int i = 0; i < 5; ++i) m.put("key" + std::to_string(i), "value");
  }
  const std::string whole = *readFile(path);
  size_t previous = 0;
  // Cut anywhere, what is left is a valid beginning, and can be added to.
  for (size_t size = 10; size <= whole.size(); ++size) {
    std::ofstream(path, std::ios::binary | std::ios::trunc) << whole.substr(0, size);
    {
      Map m(path);
      EXPECT(m.data.size() >= previous && m.data.size() <= 5);
      previous = m.data.size();
      m.put("new", "x");
    }
    const Map again(path);
    EXPECT_EQ(again.data.size(), previous + 1);
  }
  EXPECT_EQ(previous, 5u);
  std::string flipped = whole;
  flipped[whole.size() / 2] ^= 1;
  std::ofstream(path, std::ios::binary | std::ios::trunc) << flipped;
  EXPECT(Map(path).data.size() < 5);
}

TEST(log_keeps_unknown_files) {
  const Directory d;
  const std::string path = d.path + "/log";
  std::ofstream(path) << "TWB log 9\nfrom the future";
  EXPECT(Map(path).data.empty());
  EXPECT_EQ(*readFile(path + ".unknown"), "TWB log 9\nfrom the future");
}

TEST(log_stays_small) {
  const Directory d;
  const std::string path = d.path + "/log";
  Map m(path);
  for (int i = 0; i < 20000; ++i) m.put("key" + std::to_string(i % 10), std::string(100, 'x'));
  EXPECT(std::filesystem::file_size(path) < 300 * 1024);
  EXPECT(Map(path).data == m.data);
  m.put("secret", "hunter2");
  m.erase("secret");
  m.log->compact();
  EXPECT(readFile(path)->find("hunter2") == std::string::npos);
}

TEST(log_recovers_from_a_full_disk) {
  const Directory d;
  const std::string path = d.path + "/log";
  Map m(path);
  m.put("a", "1");
  // A limit on the size of files stands in for the disk.
  std::signal(SIGXFSZ, SIG_IGN);
  rlimit old{};
  ::getrlimit(RLIMIT_FSIZE, &old);
  const rlimit small{200, old.rlim_max};
  ::setrlimit(RLIMIT_FSIZE, &small);
  m.put("b", std::string(1000, 'x'));
  ::setrlimit(RLIMIT_FSIZE, &old);
  m.put("c", "3");
  const Map again(path);
  EXPECT_EQ(again.data.size(), 2u);
  EXPECT(again.data.contains("a") && again.data.contains("c"));
}
