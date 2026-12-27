#include <fcntl.h>
#include <stdlib.h>
#include <unistd.h>

#include <algorithm>
#include <filesystem>
#include <fstream>
#include <sstream>

#include "files/desktop.h"
#include "files/folder.h"
#include "files/names.h"
#include "files/user_dirs.h"
#include "test.h"

using namespace twb;
using namespace twb::files;

TEST(safe_names) {
  EXPECT_EQ(safeFileName("a b.txt"), "a b.txt");
  EXPECT_EQ(safeFileName("../../.bashrc"), "bashrc");
  EXPECT_EQ(safeFileName("C:\\dir\\file.exe"), "file.exe");
  EXPECT_EQ(safeFileName("/etc/"), "download");
  for (const char* s : {"", ".", "..", " . ", "/", "...", "\u200b"}) EXPECT_EQ(safeFileName(s), "download");
  EXPECT_EQ(safeFileName("a\nb\x01.txt"), "a b .txt");
  // This would look like "invoice_exe.pdf".
  EXPECT_EQ(safeFileName("invoice_\u202efdp.exe"), "invoice_fdp.exe");
  EXPECT_EQ(safeFileName("a:b?.txt"), "a_b_.txt");
  EXPECT_EQ(safeFileName("\u20ac.txt"), "\u20ac.txt");
  std::string many;
  for (int i = 0; i < 300; ++i) many += "\u20ac";
  const std::string cut = safeFileName(many + ".tar.gz");
  EXPECT(cut.size() <= 200 && cut.size() > 190 && cut.ends_with("\u20ac.tar.gz"));
  EXPECT(safeFileName("a." + std::string(5000, 'x')).size() <= 200);
}

TEST(download_names) {
  EXPECT_EQ(downloadName("x.zip", "https://a.org/y", "text/plain"), "x.zip");
  EXPECT_EQ(downloadName("", "https://a.org/dir/a%20b.pdf?q=1", "application/pdf"), "a b.pdf");
  EXPECT_EQ(downloadName("", "https://a.org/dir/", "application/zip"), "dir.zip");
  EXPECT_EQ(downloadName("", "https://a.org/", "application/zip"), "a.org.zip");
  EXPECT_EQ(downloadName("", "https://a.org/..%2f..%2fx", ""), "x");
  EXPECT_EQ(downloadName("", "", "application/json"), "download.json");
  EXPECT_EQ(downloadName("report", "", "application/x-unknown"), "report");
  // The server's word against that of the name: nobody wants "a.csv.txt".
  EXPECT_EQ(downloadName("a.csv", "", "text/plain"), "a.csv");
  EXPECT_EQ(downloadName("setup.run", "", "text/plain"), "setup.run");
}

TEST(numbered_names) {
  EXPECT_EQ(numbered("a.txt", 0), "a.txt");
  EXPECT_EQ(numbered("a.txt", 2), "a (2).txt");
  EXPECT_EQ(numbered("a.tar.gz", 1), "a (1).tar.gz");
  EXPECT_EQ(numbered("v1.2.txt", 1), "v1.2 (1).txt");
  EXPECT_EQ(numbered("noending", 1), "noending (1)");
  EXPECT_EQ(typeOfFile("A.JPG"), "image/jpeg");
  EXPECT_EQ(typeOfFile("jpg"), "");
}

namespace {
struct Directory {
  Directory() { EXPECT(::mkdtemp(path) != nullptr); }
  ~Directory() { std::filesystem::remove_all(path); }
  std::string list() const {
    std::vector<std::string> names;
    for (const auto& e : std::filesystem::directory_iterator(path)) names.push_back(e.path().filename());
    std::sort(names.begin(), names.end());
    std::string out;
    for (const std::string& n : names) out += (out.empty() ? "" : "|") + n;
    return out;
  }
  std::string read(const std::string& name) const {
    std::ostringstream out;
    out << std::ifstream(std::string(path) + "/" + name).rdbuf();
    return out.str();
  }
  char path[30] = "/tmp/twb-files-XXXXXX";
};
std::span<const uint8_t> bytes(std::string_view s) { return {reinterpret_cast<const uint8_t*>(s.data()), s.size()}; }
}  // namespace

TEST(saves_downloads) {
  Directory d;
  std::string name;
  {
    Folder folder(d.path);
    auto a = folder.create(1, "../a.txt");
    EXPECT_EQ(std::get<Folder::File>(a).name, "a.txt");
    EXPECT(std::holds_alternative<Folder::Problem>(folder.create(1, "b")));
    // What is under way already has its name to itself.
    auto b = folder.create(2, "a.txt");
    EXPECT_EQ(std::get<Folder::File>(b).name, "a (1).txt");
    EXPECT_EQ(d.list(), "a (1).txt.part|a.txt.part");
    EXPECT_EQ(::write(std::get<Folder::File>(a).fd.get(), "one", 3), ssize_t{3});
    EXPECT_EQ(folder.write(2, bytes("two")), "");
    EXPECT_EQ(folder.pathOf(1), "");
    // Someone else takes the name in the meantime, and keeps what is there.
    std::ofstream(std::string(d.path) + "/a.txt") << "other";
    EXPECT_EQ(folder.finish(1, name), "");
    EXPECT_EQ(name, "a (1).txt");
    EXPECT_EQ(folder.finish(2, name), "");
    EXPECT_EQ(name, "a (2).txt");
    EXPECT_EQ(folder.pathOf(2), std::string(d.path) + "/a (2).txt");
    EXPECT(!folder.finish(2, name).empty());
    folder.create(3, "x");
    folder.discard(3);
    folder.discard(2);  // too late
    folder.create(4, "never complete");
  }
  EXPECT_EQ(d.list(), "a (1).txt|a (2).txt|a.txt");
  EXPECT_EQ(d.read("a.txt") + d.read("a (1).txt") + d.read("a (2).txt"), "otheronetwo");
}

TEST(does_not_follow_links_of_others) {
  Directory d;
  const std::string target = std::string(d.path) + "/target";
  EXPECT_EQ(::symlink(target.c_str(), (std::string(d.path) + "/a.part").c_str()), 0);
  Folder folder(d.path);
  auto made = folder.create(1, "a");
  EXPECT_EQ(std::get<Folder::File>(made).name, "a (1)");
  EXPECT(!std::filesystem::exists(target));
}

TEST(folders_that_are_missing) {
  EXPECT(std::holds_alternative<Folder::Problem>(Folder("").create(1, "a")));
  EXPECT(std::holds_alternative<Folder::Problem>(Folder("/nonexistent/x").create(1, "a")));
}

TEST(user_directories) {
  EXPECT_EQ(downloadDirectoryIn("# x\nXDG_DESKTOP_DIR=\"$HOME/D\"\nXDG_DOWNLOAD_DIR=\"$HOME/My \\\"new\\\" files/\"\n", "/home/a"), "/home/a/My \"new\" files");
  EXPECT_EQ(downloadDirectoryIn("XDG_DOWNLOAD_DIR=\"/data\"", "/home/a"), "/data");
  EXPECT_EQ(downloadDirectoryIn("XDG_DOWNLOAD_DIR=\"$HOME\"", "/home/a"), "");
  EXPECT_EQ(downloadDirectoryIn("XDG_DOWNLOAD_DIR=\"relative\"\nXDG_DOWNLOAD_DIR=x", "/home/a"), "");
}

TEST(file_urls) {
  EXPECT_EQ(fileUrlOf("/a b/\u20ac#.txt"), "file:///a%20b/%E2%82%AC%23.txt");
  EXPECT_EQ(pathOfFileUrl("file:///a%20b/%E2%82%AC%23.txt").value_or("-"), "/a b/\u20ac#.txt");
  EXPECT_EQ(pathOfFileUrl("file://localhost/a").value_or("-"), "/a");
  for (const char* s : {"file://other/a", "/a", "http://a/b", "file:///a%00b", "file:///a%2", ""}) EXPECT(!pathOfFileUrl(s));
}

TEST(what_the_chooser_shows) {
  const auto f = filtersFor({".pdf", "image/*", "nonsense", ".", ".a*"});
  EXPECT_EQ(f.size(), size_t{3});
  EXPECT_EQ(f[0].text, "*.[pP][dD][fF]");
  EXPECT(!f[0].isType && f[1].isType);
  EXPECT_EQ(f[1].text, "image/*");
  EXPECT_EQ(f[2].text, "*.[aA]?");
}
