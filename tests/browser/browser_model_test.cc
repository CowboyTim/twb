#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>

#include <algorithm>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <thread>

#include "browser/address.h"
#include "browser/bookmarks.h"
#include "browser/display.h"
#include "browser/history.h"
#include "browser/icons.h"
#include "browser/internal_pages.h"
#include "browser/settings.h"
#include "browser/site_storage.h"
#include "browser/text_field.h"
#include "browser/ui_text.h"
#include "test.h"

using namespace twb;
using namespace twb::browser;

namespace {

struct TempDir {
  TempDir() {
    char name[] = "/tmp/twb-model-XXXXXX";
    path = ::mkdtemp(name);
  }
  ~TempDir() { std::filesystem::remove_all(path); }
  std::string file(const char* name) const { return path + "/" + name; }
  std::string path;
};

std::string contents(const std::string& path) {
  std::ifstream in(path, std::ios::binary);
  return {std::istreambuf_iterator<char>(in), {}};
}
void write(const std::string& path, const std::string& text) { std::ofstream(path, std::ios::binary) << text; }

const std::string kSearch = "https://search.test/?q=";
std::string opened(std::string_view typed, const std::string& search = kSearch) {
  const Address a = interpretAddress(typed, search);
  return (a.kind == Address::Kind::Unsupported ? "unsupported " : a.isGuess ? "guess " : "") + a.url;
}

ipc::KeyPressed key(ipc::Key k, bool ctrl = false, bool shift = false) {
  ipc::KeyPressed m;
  m.key = k;
  m.ctrl = ctrl;
  m.shift = shift;
  return m;
}

std::string titles(const std::vector<Bookmark>& items) {
  std::string out;
  for (const Bookmark& b : items) out += b.title + (b.isFolder() ? "(" + titles(b.children) + ")" : "") + " ";
  return out;
}

InternalUrl internal(const std::string& url) { return *parseInternal(*url::Url::parse(url)); }

}  // namespace

TEST(field_moves_and_edits) {
  TextField f;
  f.setText("one two");
  EXPECT_EQ(f.cursor(), 7u);
  EXPECT(f.onKey(key(ipc::Key::Left, true)));
  EXPECT_EQ(f.cursor(), 4u);
  f.insert("and\r\n");
  EXPECT_EQ(f.text(), "one andtwo");
  f.onKey(key(ipc::Key::Home, false, true));
  EXPECT_EQ(f.selectedText(), "one and");
  f.onKey(key(ipc::Key::Backspace));
  EXPECT_EQ(f.text(), "two");
  f.onKey(key(ipc::Key::Delete, true));
  EXPECT_EQ(f.text(), "");
  f.onKey(key(ipc::Key::Backspace));
  f.onKey(key(ipc::Key::Delete));
  EXPECT(!f.onKey(key(ipc::Key::Enter)));
  f.setText("example.com/path");
  f.selectWord(2);
  EXPECT_EQ(f.selectedText(), "example");
}

TEST(field_keeps_characters_whole) {
  TextField f;
  f.setText("a\u00E9\u20AC");
  f.onKey(key(ipc::Key::Left));
  EXPECT_EQ(f.cursor(), 3u);
  f.onKey(key(ipc::Key::Backspace));
  EXPECT_EQ(f.text(), "a\u20AC");
  f.moveTo(2, false);  // in the middle of a character
  EXPECT_EQ(f.cursor(), 1u);
  f.insert(std::string(100'000, 'x'));
  EXPECT_EQ(f.text().size(), TextField::kMaxSize);
}

TEST(typed_text_becomes_an_address_or_a_search) {
  EXPECT_EQ(opened("example.com"), "guess https://example.com/");
  EXPECT_EQ(opened("  http://example.com/a b "), "http://example.com/a%20b");
  EXPECT_EQ(opened("localhost:8080/x"), "http://localhost:8080/x");
  EXPECT_EQ(opened("127.0.0.1"), "http://127.0.0.1/");
  EXPECT_EQ(opened("example.com:8443"), "guess https://example.com:8443/");
  EXPECT_EQ(opened("weather"), kSearch + "weather");
  EXPECT_EQ(opened("what is 1+1?"), kSearch + "what%20is%201%2B1%3F");
  EXPECT_EQ(opened("me@example.com"), kSearch + "me%40example.com");
  EXPECT_EQ(opened("std::vector"), "unsupported std::vector");
  EXPECT_EQ(opened("javascript:alert(1)"), "unsupported javascript:alert(1)");
  EXPECT_EQ(opened("file:///etc/passwd"), "unsupported file:///etc/passwd");
  EXPECT_EQ(opened(""), "unsupported ");
  EXPECT_EQ(opened("weather", ""), "guess https://weather/");
}

TEST(typed_internal_addresses_cannot_cause_anything) {
  EXPECT_EQ(opened("twb:settings"), "twb:settings");
  EXPECT_EQ(opened("twb:do?what=clear&data=history"), "twb:do");
}

TEST(internal_urls_have_parameters) {
  const InternalUrl u = internal("twb:history?page=2&q=a%26b%20c&x");
  EXPECT_EQ(u.page, "history");
  EXPECT_EQ(u.get("page"), "2");
  EXPECT_EQ(u.get("q"), "a&b c");
  EXPECT_EQ(u.get("missing"), "");
  EXPECT(!parseInternal(*url::Url::parse("https://example.com/")));
}

TEST(history_is_kept_and_forgotten) {
  TempDir dir;
  const int64_t now = 1'700'000'000;
  {
    History h(dir.file("history"), now);
    h.add("https://a.test/", "First", false, now - 50);
    h.add("https://secret.test/", "Hidden thing", false, now - 40);
    h.add("https://b.test/", "", false, now - 30);
    h.setTitle("https://b.test/", "Second");
    h.add("https://old.test/", "Old", false, now - History::kMaxAge - 1);
  }
  {
    History h(dir.file("history"), now);
    EXPECT_EQ(h.size(), 3u);
    const auto all = h.find("", 0, 10);
    EXPECT(all.size() == 3 && all[0].url == "https://b.test/" && all[0].visited.title == "Second");
    EXPECT_EQ(h.find("FIRST a.test", 0, 10).size(), 1u);
    EXPECT_EQ(h.find("first b.test", 0, 10).size(), 0u);
    h.remove("https://secret.test/");
  }
  EXPECT(contents(dir.file("history")).find("secret") == std::string::npos);
  EXPECT(contents(dir.file("history")).find("a.test") != std::string::npos);
  {
    History h(dir.file("history"), now);
    EXPECT_EQ(h.size(), 2u);
    h.clear();
  }
  EXPECT(contents(dir.file("history")).find("a.test") == std::string::npos);
}

TEST(history_has_a_limit) {
  History h("", 0);
  for (size_t i = 0; i <= History::kMaxItems; ++i) {
    h.add("https://a.test/" + std::to_string(i), "", false, 1000 + static_cast<int64_t>(i));
  }
  EXPECT(h.size() <= History::kMaxItems);
  EXPECT_EQ(h.find("", 0, 1)[0].url, "https://a.test/" + std::to_string(History::kMaxItems));
}

TEST(suggestions_prefer_what_was_typed) {
  History h("", 0);
  for (int i = 0; i < 20; ++i) h.add("https://news.test/about-example", "", false, 1000);
  h.add("https://www.example.com/", "Example", true, 1000);
  const auto found = h.suggest("exam", 5, 1000);
  EXPECT(found.size() == 2 && found[0].url == "https://www.example.com/");
  EXPECT(h.suggest(" ", 5, 1000).empty());
}

TEST(bookmarks_are_arranged_and_kept) {
  TempDir dir;
  {
    Bookmarks b(dir.file("bookmarks.json"));
    b.add("one", "https://1.test/");
    const uint32_t folder = b.addFolder("folder");
    const uint32_t two = b.add("two", "https://2.test/");
    b.move(two, Bookmarks::Move::In);
    EXPECT_EQ(titles(b.items()), "one folder(two ) ");
    b.move(folder, Bookmarks::Move::Up);
    EXPECT_EQ(titles(b.items()), "folder(two ) one ");
    b.move(two, Bookmarks::Move::Out);
    EXPECT_EQ(titles(b.items()), "folder() two one ");
    b.move(two, Bookmarks::Move::In);
    b.move(two, Bookmarks::Move::Up);  // is the only one there
    b.rename(two, "2");
    EXPECT(b.findUrl("https://2.test/") && b.findUrl("https://2.test/")->id == two);
    EXPECT(!b.findUrl(""));
  }
  Bookmarks b(dir.file("bookmarks.json"));
  EXPECT_EQ(titles(b.items()), "folder(2 ) one ");
  b.remove(b.items()[0].id);
  EXPECT_EQ(titles(b.items()), "one ");
}

TEST(bookmark_folders_cannot_get_too_deep_to_read) {
  TempDir dir;
  {
    Bookmarks b(dir.file("bookmarks.json"));
    for (int i = 0; i < 40; ++i) {
      b.addFolder("f");
      const uint32_t outer = b.addFolder("g");
      b.move(b.items()[0].id, Bookmarks::Move::Down);
      b.move(b.items()[0].id == outer ? b.items()[1].id : outer, Bookmarks::Move::In);
    }
  }
  Bookmarks b(dir.file("bookmarks.json"));
  EXPECT(!b.items().empty());
  EXPECT(!std::filesystem::exists(dir.file("bookmarks.json.unknown")));
}

TEST(unreadable_bookmarks_are_not_overwritten) {
  TempDir dir;
  write(dir.file("bookmarks.json"), "{\"version\": 99, \"items\": \"?\"}");
  Bookmarks b(dir.file("bookmarks.json"));
  b.add("one", "https://1.test/");
  EXPECT_EQ(contents(dir.file("bookmarks.json.unknown")), "{\"version\": 99, \"items\": \"?\"}");
}

TEST(settings_have_safe_defaults_and_are_kept) {
  TempDir dir;
  const std::string path = dir.file("settings.json");
  {
    Settings s(path);
    EXPECT(!s.allowsThirdPartyCookies());
    EXPECT(s.keepsHistory());
    EXPECT(s.runsScripts());
    EXPECT(s.showsBookmarksBar());
    EXPECT(s.suggestsPages());
    EXPECT_EQ(std::string(s.searchEngine().prefix), "");  // nothing typed leaves by itself
    EXPECT(!std::filesystem::exists(path));
    EXPECT(s.set("allowThirdPartyCookies", "yes"));
    EXPECT(s.set("searchEngine", "wikipedia"));
    EXPECT(!s.set("searchEngine", "nonsense"));
    EXPECT(!s.set("nonsense", "yes"));
  }
  Settings s(path);
  EXPECT(s.allowsThirdPartyCookies());
  EXPECT_EQ(std::string(s.searchEngine().id), "wikipedia");
}

TEST(unknown_settings_survive) {
  TempDir dir;
  const std::string path = dir.file("settings.json");
  write(path, "{\"version\": 1, \"future\": [1, 2], \"allowThirdPartyCookies\": \"maybe\"}");
  Settings s(path);
  EXPECT(!s.allowsThirdPartyCookies());
  s.set("keepHistory", "no");
  EXPECT(contents(path).find("future") != std::string::npos);
  EXPECT(!Settings(path).keepsHistory());
}

TEST(internal_pages_escape_what_sites_say) {
  History h("", 0);
  Bookmarks b("");
  Settings s("");
  const std::string bad = "</a><script>x</script>\"'&";
  h.add("https://a.test/?\"<b>", bad, false, 1000);
  b.add(bad, "https://a.test/?\"<b>");
  b.addFolder(bad);
  for (const char* url : {"twb:newtab", "twb:history", "twb:bookmarks", "twb:settings", "twb:history?q=%22%3Cscript%3E"}) {
    const auto html = internalPage(internal(url), {h, b, s}, 1000);
    EXPECT(html && html->find("<script") == std::string::npos && html->find("<b>\"") == std::string::npos);
  }
  EXPECT(!internalPage(internal("twb:do?what=clear"), {h, b, s}, 1000));
}

TEST(history_page_has_pages) {
  History h("", 0);
  Bookmarks b("");
  Settings s("");
  for (int i = 0; i < 250; ++i) h.add("https://a.test/" + std::to_string(i), "", false, 1000 + i);
  const auto first = *internalPage(internal("twb:history"), {h, b, s}, 2000);
  const auto second = *internalPage(internal("twb:history?page=1"), {h, b, s}, 2000);
  EXPECT(first.find("Older") != std::string::npos && first.find("Newer") == std::string::npos);
  EXPECT(second.find("Older") == std::string::npos && second.find("Newer") != std::string::npos);
  EXPECT(internalPage(internal("twb:history?page=99999999999999999999"), {h, b, s}, 2000).has_value());
  EXPECT(internalPage(internal("twb:history?page=-1"), {h, b, s}, 2000).has_value());
}

TEST(deleting_data_needs_a_second_click) {
  History h("", 0);
  Bookmarks b("");
  Settings s("");
  EXPECT(internalPage(internal("twb:settings"), {h, b, s}, 0)->find("what=clear") == std::string::npos);
  EXPECT(internalPage(internal("twb:settings?ask=cookies"), {h, b, s}, 0)->find("what=clear&amp;data=cookies") !=
         std::string::npos);
}

TEST(icons_have_something_in_them) {
  for (size_t i = 0; i < kIconCount; ++i) {
    const auto pixels = drawIcon(static_cast<Icon>(i), 16, gfx::Color::rgb(0xFF8000));
    EXPECT_EQ(pixels.size(), 16u * 16 * 4);
    size_t solid = 0;
    for (size_t p = 0; p < pixels.size(); p += 4) {
      solid += pixels[p + 3] >= 180;
      EXPECT(pixels[p] <= pixels[p + 3]);  // premultiplied
    }
    EXPECT(solid > 5 && solid < 200);
  }
}

TEST(ui_text_maps_positions) {
  gfx::FontMatcher matcher;
  UiFonts fonts(matcher);
  const std::string text = "ab \u00E9\u6F22 c";
  const auto line = fonts.shape(text, 14);
  if (line.runs.empty()) return;  // no fonts here
  EXPECT_EQ(line.xOf(0), 0.f);
  EXPECT_EQ(line.xOf(text.size()), line.width);
  for (const size_t at : {0, 1, 2, 3, 5, 8, 9, 10}) EXPECT_EQ(line.offsetAt(line.xOf(at) + 0.1f, text), at);
  EXPECT(fonts.shape("", 14).width == 0);
}

TEST(site_storage_is_kept) {
  const TempDir dir;
  const std::string origin = "https://a.test";
  const std::string file = dir.file("https_443_a.test.log");
  {
    SiteStorage all(dir.path);
    const auto area = all.area(origin);
    EXPECT(all.area(origin) == area);
    area->remove("x");
    EXPECT(!std::filesystem::exists(file));  // looking leaves no trace
    EXPECT(area->set("x", "1"));
    EXPECT(area->set("x", "2"));
    EXPECT(area->set("gone", ""));
    area->remove("gone");
    EXPECT(std::filesystem::exists(file));
    EXPECT(all.area("http://a.test")->items().empty());
    EXPECT(all.area("https://a.test:444")->items().empty());
  }
  SiteStorage all(dir.path);
  {
    const auto area = all.area(origin);
    EXPECT_EQ(area->items().size(), size_t{1});
    EXPECT(area->find("x") && *area->find("x") == "2");
    all.clear();
    EXPECT(area->items().empty());
    EXPECT(!std::filesystem::exists(file));
    EXPECT(area->set("y", "3"));  // still works, in a new file
  }
  EXPECT_EQ(all.area(origin)->items().size(), size_t{1});
  all.clear();  // while nobody has it open
  EXPECT(std::filesystem::is_empty(dir.path));
}

TEST(site_storage_without_a_profile_is_in_memory) {
  SiteStorage all("");
  EXPECT(all.area("https://a.test")->set("x", "1"));
  EXPECT_EQ(all.area("https://a.test")->items().size(), size_t{1});  // though nobody held it
  all.clear();
  EXPECT(all.area("https://a.test")->items().empty());
}

TEST(site_storage_has_a_limit) {
  const TempDir dir;
  StorageArea area(dir.file("a.log"));
  const std::string half(ipc::kMaxStorage / 2, 'x');
  EXPECT(area.set("a", half.substr(1)));
  EXPECT(area.set("b", half.substr(1)));
  EXPECT(!area.set("c", ""));
  EXPECT(!area.find("c"));
  EXPECT(area.set("a", half.substr(2)));  // the old value makes room
  EXPECT(area.set("c", ""));
  area.remove("b");
  EXPECT(area.set("d", half.substr(1)));
}

TEST(site_storage_file_names) {
  EXPECT_EQ(SiteStorage::fileNameFor("https://a.test"), std::string("https_443_a.test.log"));
  EXPECT_EQ(SiteStorage::fileNameFor("http://a.test:81"), std::string("http_81_a.test.log"));
  for (const char* origin : {"", "null", "file:///etc/passwd", "twb:settings", "http://a/../b"}) {
    const std::string name = SiteStorage::fileNameFor(origin);
    EXPECT(name.find('/') == std::string::npos);
    EXPECT(name.empty() || name.starts_with("http_80_"));
  }
  EXPECT_EQ(SiteStorage::fileNameFor("https://" + std::string(300, 'a')), std::string());
}

namespace {
// A Wayland server that has these interfaces, for one client.
struct WaylandServer {
  WaylandServer(const std::string& path, std::vector<std::string> interfaces, bool finishes = true)
      : socket(::socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0)) {
    sockaddr_un a{};
    a.sun_family = AF_UNIX;
    path.copy(a.sun_path, sizeof a.sun_path - 1);
    EXPECT(::bind(socket.get(), reinterpret_cast<const sockaddr*>(&a), sizeof a) == 0 && ::listen(socket.get(), 1) == 0);
    thread = std::thread([this, interfaces = std::move(interfaces), finishes] {
      const UniqueFd client(::accept(socket.get(), nullptr, nullptr));
      uint32_t request[6];
      EXPECT_EQ(::recv(client.get(), request, sizeof request, MSG_WAITALL), ssize_t{sizeof request});
      std::vector<uint32_t> out;
      for (const std::string& name : interfaces) {
        const auto words = static_cast<uint32_t>(name.size() / 4 + 1);
        out.insert(out.end(), {request[2], (8 + 4 + 4 + words * 4 + 4) << 16, 1, static_cast<uint32_t>(name.size() + 1)});
        out.resize(out.size() + words);
        name.copy(reinterpret_cast<char*>(&out[out.size() - words]), name.size());
        out.push_back(1);
      }
      if (finishes) out.insert(out.end(), {request[5], 12u << 16, 0});
      EXPECT(::send(client.get(), out.data(), out.size() * 4, MSG_NOSIGNAL) > 0);
    });
  }
  ~WaylandServer() { thread.join(); }
  UniqueFd socket;
  std::thread thread;
};
}  // namespace

TEST(display_is_wayland_if_it_draws_title_bars) {
  const TempDir dir;
  const std::vector<std::string> plain = {"wl_compositor", "wl_shm", "abc"};
  std::vector<std::string> decorating = plain;
  decorating.push_back("zxdg_decoration_manager_v1");
  ::unsetenv("SDL_VIDEO_DRIVER");
  ::setenv("DISPLAY", ":0", 1);
  ::setenv("XDG_RUNTIME_DIR", dir.path.c_str(), 1);
  ::unsetenv("WAYLAND_DISPLAY");
  EXPECT(chooseDisplay() == Display::X11);
  ::setenv("WAYLAND_DISPLAY", "missing", 1);
  EXPECT(chooseDisplay() == Display::X11);
  {
    const WaylandServer server(dir.file("one"), plain);
    EXPECT(waylandInterfaces(dir.file("one")) == plain);
  }
  {
    const WaylandServer server(dir.file("two"), decorating);
    ::setenv("WAYLAND_DISPLAY", "two", 1);
    EXPECT(chooseDisplay() == Display::Wayland);
  }
  {
    const WaylandServer server(dir.file("three"), plain);
    ::setenv("WAYLAND_DISPLAY", dir.file("three").c_str(), 1);
    EXPECT(chooseDisplay() == Display::X11);
  }
  {
    const WaylandServer server(dir.file("four"), decorating, false);
    ::setenv("WAYLAND_DISPLAY", "four", 1);
    EXPECT(chooseDisplay() == Display::X11);  // it broke off
  }
  ::unsetenv("DISPLAY");
  {
    const WaylandServer server(dir.file("five"), plain);
    ::setenv("WAYLAND_DISPLAY", "five", 1);
    EXPECT(chooseDisplay() == Display::Wayland);  // better than nothing
  }
  ::setenv("SDL_VIDEO_DRIVER", "x11", 1);
  EXPECT(chooseDisplay() == Display::X11);
  ::setenv("SDL_VIDEO_DRIVER", "wayland", 1);
  EXPECT(chooseDisplay() == Display::Wayland);

  ::setenv("DISPLAY", ":0", 1);
  useDisplay(Display::Wayland);
  EXPECT(!std::getenv("DISPLAY") && std::getenv("WAYLAND_DISPLAY"));
  ::setenv("DISPLAY", ":0", 1);
  useDisplay(Display::X11);
  EXPECT(std::getenv("DISPLAY") && !std::getenv("WAYLAND_DISPLAY"));
  useNoDisplay();
  EXPECT(!std::getenv("DISPLAY"));
}
