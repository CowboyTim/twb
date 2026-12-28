#include <filesystem>
#include <fstream>

#include "base/log.h"
#include "storage/body_files.h"
#include "test.h"

using namespace twb;
using namespace twb::storage;

namespace {

struct Directory {
  std::string path;
  Directory() {
    std::string name = (std::filesystem::temp_directory_path() / "twb-body-files-XXXXXX").string();
    TWB_CHECK(::mkdtemp(name.data()));
    path = name;
  }
  ~Directory() { std::filesystem::remove_all(path); }
};

size_t countFiles(const std::string& dir) {
  size_t n = 0;
  for (const auto& e : std::filesystem::directory_iterator(dir)) {
    (void)e;
    ++n;
  }
  return n;
}

}  // namespace

TEST(body_files_in_memory_without_a_directory_or_base) {
  BodyFiles files("", "https_443_a.test");
  EXPECT(files.inMemory());
  const std::string name = files.write("hello");
  EXPECT(!name.empty());
  EXPECT(files.read(name) == std::optional<std::string>("hello"));
  EXPECT(files.size(name) == std::optional<uint64_t>(5));
  files.remove(name);
  EXPECT(!files.read(name));
  EXPECT(BodyFiles(std::string("/nonexistent"), "").inMemory());
}

TEST(body_files_write_a_name_of_their_base_and_read_it_back) {
  Directory d;
  BodyFiles files(d.path, "https_443_a.test");
  EXPECT(!files.inMemory());
  const std::string name = files.write("some bytes");
  EXPECT(name.starts_with("https_443_a.test."));
  EXPECT_EQ(name.size(), std::string("https_443_a.test.").size() + 32);
  EXPECT(files.read(name) == std::optional<std::string>("some bytes"));
  EXPECT(files.size(name) == std::optional<uint64_t>(10));
  EXPECT_EQ(countFiles(d.path), size_t{1});
}

TEST(body_files_make_the_directory_only_when_writing) {
  Directory d;
  const std::string dir = d.path + "/caches";
  BodyFiles files(dir, "https_443_a.test");
  EXPECT(!files.read("https_443_a.test.00000000000000000000000000000000"));
  EXPECT(!std::filesystem::exists(dir));
  EXPECT(!files.size("https_443_a.test.00000000000000000000000000000000"));
  EXPECT(!std::filesystem::exists(dir));
  files.write("x");
  EXPECT(std::filesystem::is_directory(dir));
}

TEST(body_files_never_touch_or_read_names_of_another_base_or_shape) {
  Directory d;
  BodyFiles files(d.path, "https_443_a.test");
  std::ofstream(d.path + "/https_443_b.test.00000000000000000000000000000000") << "other";
  std::ofstream(d.path + "/https_443_a.test.zz") << "short";
  std::ofstream(d.path + "/https_443_a.test.00000000000000000000000000000000.x") << "long";
  EXPECT(!files.read("https_443_b.test.00000000000000000000000000000000"));
  EXPECT(!files.read("../https_443_a.test.00000000000000000000000000000000"));
  EXPECT(!files.read("https_443_a.test.zz"));
  files.remove("https_443_b.test.00000000000000000000000000000000");
  files.remove("https_443_a.test.zz");
  EXPECT_EQ(countFiles(d.path), size_t{3});
  files.clear();
  EXPECT_EQ(countFiles(d.path), size_t{3});  // none of them is a name of this base
}

TEST(body_files_sweep_removes_what_is_not_named) {
  Directory d;
  BodyFiles files(d.path, "https_443_a.test");
  const std::string keep = files.write("keep");
  const std::string orphan = files.write("orphan");
  files.sweep({keep});
  EXPECT(files.read(keep) == std::optional<std::string>("keep"));
  EXPECT(!files.read(orphan));
  EXPECT_EQ(countFiles(d.path), size_t{1});
}

TEST(body_files_sweep_of_a_missing_directory_does_nothing) {
  Directory d;
  BodyFiles files(d.path + "/missing", "https_443_a.test");
  files.sweep({});
  EXPECT(!std::filesystem::exists(d.path + "/missing"));
}

TEST(body_files_memory_sweep_and_clear) {
  BodyFiles files("", "");
  const std::string name = files.write("one");
  files.sweep({});  // nothing is on disk to sweep
  EXPECT(files.read(name) == std::optional<std::string>("one"));
  files.clear();
  EXPECT(!files.read(name));
}
