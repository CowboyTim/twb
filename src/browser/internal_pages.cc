#include "browser/internal_pages.h"

#include <algorithm>
#include <charconv>
#include <ctime>

namespace twb::browser {
namespace {

constexpr size_t kPerPage = 200;

std::string escaped(std::string_view text) {
  std::string out;
  for (const char c : text) {
    switch (c) {
      case '&': out += "&amp;"; break;
      case '<': out += "&lt;"; break;
      case '>': out += "&gt;"; break;
      case '"': out += "&quot;"; break;
      case '\'': out += "&#39;"; break;
      default: out += c;
    }
  }
  return out;
}

std::string link(const std::string& url, const std::string& text, const std::string& cssClass = "") {
  return "<a href=\"" + escaped(url) + "\"" + (cssClass.empty() ? "" : " class=" + cssClass) + ">" + escaped(text) + "</a>";
}

std::string action(const std::string& what, const std::string& name, const std::string& value) {
  return "twb:do?what=" + what + "&" + name + "=" + percentEncode(value);
}

std::string document(const std::string& title, const std::string& body, bool incognito) {
  const std::string colors =
      incognito ? "body{background:#2f3339;color:#e8eaed}a{color:#8ab4f8}.dim{color:#9aa3ad}.item{border-color:#454b53}"
                  ".button{background:#454b53;color:#e8eaed}.on{background:#8ab4f8;color:#202327}"
                : "body{background:#fff;color:#1f2933}a{color:#2458b8}.dim{color:#6b7785}.item{border-color:#e3e7ec}"
                  ".button{background:#e9edf2;color:#1f2933}.on{background:#2f6fde;color:#fff}";
  return "<!DOCTYPE html><html lang=en><meta charset=utf-8><title>" + escaped(title) + "</title><style>"
         "body{font:15px/1.5 sans-serif;margin:0 auto;max-width:760px;padding:24px}h1{font-size:26px;margin:0 0 16px}"
         "h2{font-size:18px;margin:28px 0 8px}a{text-decoration:none}a:hover{text-decoration:underline}"
         ".item{padding:6px 0;border-bottom:1px solid;overflow:hidden}.item .dim{font-size:13px}"
         ".url{white-space:nowrap;overflow:hidden}.tools{float:right;margin-left:16px;font-size:13px}.tools a{margin-left:10px}"
         ".button{display:inline-block;padding:3px 12px;border-radius:4px;margin:0 6px 6px 0}"
         ".folder{padding-left:24px}" + colors + "</style><h1>" +
         escaped(title) + "</h1>" + body;
}

std::string dayOf(int64_t time) {
  const std::time_t t = time;
  std::tm tm{};
  ::localtime_r(&t, &tm);
  char out[64];
  return {out, std::strftime(out, sizeof out, "%A %e %B %Y", &tm)};
}
std::string clockOf(int64_t time) {
  const std::time_t t = time;
  std::tm tm{};
  ::localtime_r(&t, &tm);
  char out[16];
  return {out, std::strftime(out, sizeof out, "%H:%M", &tm)};
}

std::string titleOr(const std::string& title, const std::string& url) { return title.empty() ? url : title; }

std::string entry(const std::string& title, const std::string& url, const std::string& tools) {
  return "<div class=item><div class=tools>" + tools + "</div>" + link(url, titleOr(title, url)) +
         "<div class='dim url'>" + escaped(url) + "</div></div>";
}

std::string newTab(const PageSources& s, int64_t now) {
  std::string body;
  if (s.incognito) {
    return document("Incognito",
                    "<p>TWB keeps no history, cookies or cache of what you do in incognito windows. All of it is gone "
                    "once you close the last one.<p>Bookmarks that you add and files that you download are kept.<p>This does not hide what you do "
                    "from the sites you visit, from your employer or school, or from your internet provider.",
                    true);
  }
  if (!s.bookmarks.items().empty()) {
    body += "<h2>Bookmarks</h2>";
    size_t shown = 0;
    for (const Bookmark& b : s.bookmarks.items()) {
      if (b.isFolder() || ++shown > 12) continue;
      body += "<div class=item>" + link(b.url, titleOr(b.title, b.url)) + "</div>";
    }
    body += "<p>" + link("twb:bookmarks", "All bookmarks");
  }
  auto recent = s.history.find("", 0, 500);
  std::stable_sort(recent.begin(), recent.end(), [&](const HistoryItem& a, const HistoryItem& b) {
    const auto score = [&](const HistoryItem& i) {
      return i.visited.count / (1 + static_cast<double>(now - i.visited.last) / 86400 / 7);
    };
    return score(a) > score(b);
  });
  if (recent.size() > 8) recent.resize(8);
  if (!recent.empty()) {
    body += "<h2>Visited often</h2>";
    for (const HistoryItem& i : recent) {
      body += "<div class=item>" + link(i.url, titleOr(i.visited.title, i.url)) + "</div>";
    }
    body += "<p>" + link("twb:history", "All history");
  }
  if (body.empty()) body = "<p>Type an address above.";
  return document("New tab", body, false);
}

std::string historyPage(const InternalUrl& url, const PageSources& s) {
  size_t page = 0;
  const std::string p = url.get("page"), query = url.get("q");
  std::from_chars(p.data(), p.data() + p.size(), page);
  page = std::min(page, History::kMaxItems / kPerPage);
  const auto items = s.history.find(query, page * kPerPage, kPerPage + 1);
  std::string body = "<p>" + link("twb:settings?ask=history", "Clear history", "button");
  if (items.empty()) body += "<p>There is nothing here.";
  std::string day;
  for (size_t i = 0; i < std::min(items.size(), kPerPage); ++i) {
    const HistoryItem& item = items[i];
    if (std::string d = dayOf(item.visited.last); d != day) body += "<h2>" + escaped(day = std::move(d)) + "</h2>";
    body += entry(item.visited.title, item.url,
                  "<span class=dim>" + clockOf(item.visited.last) + "</span>" +
                      link(action("forget", "url", item.url), "Remove"));
  }
  const auto pageLink = [&](size_t n, const char* text) {
    return link("twb:history?q=" + percentEncode(query) + "&page=" + std::to_string(n), text, "button");
  };
  body += "<p>";
  if (page > 0) body += pageLink(page - 1, "Newer");
  if (items.size() > kPerPage) body += pageLink(page + 1, "Older");
  return document("History", body, s.incognito);
}

std::string bookmarkList(const std::vector<Bookmark>& items, bool isTop) {
  std::string body;
  for (size_t i = 0; i < items.size(); ++i) {
    const Bookmark& b = items[i];
    const std::string id = std::to_string(b.id);
    std::string tools;
    if (i > 0) tools += link(action("up", "id", id), "Up");
    if (i + 1 < items.size()) tools += link(action("down", "id", id), "Down");
    if (i > 0 && items[i - 1].isFolder()) tools += link(action("in", "id", id), "Into folder");
    if (!isTop) tools += link(action("out", "id", id), "Out of folder");
    tools += link(action("rename", "id", id), "Rename") + link(action("remove", "id", id), "Remove");
    if (b.isFolder()) {
      body += "<div class=item><div class=tools>" + tools + "</div><b>" + escaped(b.title) + "</b></div><div class=folder>" +
              bookmarkList(b.children, false) + "</div>";
    } else {
      body += entry(b.title, b.url, tools);
    }
  }
  return body;
}

std::string bookmarksPage(const PageSources& s) {
  std::string body = "<p>" + link("twb:do?what=folder", "New folder", "button");
  body += s.bookmarks.items().empty() ? "<p>There are no bookmarks yet. The star next to the address adds the page you are on."
                                      : bookmarkList(s.bookmarks.items(), true);
  return document("Bookmarks", body, s.incognito);
}

std::string settingsPage(const InternalUrl& url, const PageSources& s) {
  std::string body;
  const std::string ask = url.get("ask");
  if (ask == "history" || ask == "cookies" || ask == "cache") {
    const std::string what = ask == "history" ? "all history" : ask == "cookies" ? "all cookies" : "the cache";
    body = "<p>Delete " + what + "? This cannot be undone." +
           (ask == "cookies" ? " You will have to sign in to sites again, and what they keep here is gone, too." : "") + "<p>" +
           link(action("clear", "data", ask), "Delete", "'button on'") + link("twb:settings", "Cancel", "button");
    return document("Settings", body, s.incognito);
  }
  const auto choice = [](const std::string& name, const std::string& value, const std::string& text, bool isOn) {
    return link("twb:do?what=set&name=" + name + "&value=" + value, text, isOn ? "'button on'" : "button");
  };
  body += "<h2>Address bar</h2><p class=dim>What is not an address can go to a search engine.<p>";
  for (const SearchEngine& e : kSearchEngines) {
    body += choice("searchEngine", e.id, e.name, &e == &s.settings.searchEngine());
  }
  const bool suggests = s.settings.suggestsPages();
  body += "<p class=dim>Pages from your history and bookmarks that match what you type.<p>" +
          choice("suggestPages", "yes", "Suggest", suggests) + choice("suggestPages", "no", "Do not suggest", !suggests);
  const bool cookies = s.settings.allowsThirdPartyCookies(), history = s.settings.keepsHistory();
  body += "<h2>Third-party cookies</h2><p class=dim>Cookies of other sites than the one you are on. They are mostly "
          "used to follow what you do across sites. Some embedded content needs them.<p>" +
          choice("allowThirdPartyCookies", "no", "Block", !cookies) +
          choice("allowThirdPartyCookies", "yes", "Allow", cookies);
  body += "<h2>History</h2><p>" + choice("keepHistory", "yes", "Remember pages", history) +
          choice("keepHistory", "no", "Do not remember", !history);
  const bool bar = s.settings.showsBookmarksBar();
  body += "<h2>Bookmarks bar</h2><p>" + choice("showBookmarksBar", "yes", "Show", bar) +
          choice("showBookmarksBar", "no", "Hide", !bar);
  const bool scripts = s.settings.runsScripts();
  body += "<h2>JavaScript</h2><p class=dim>Many sites do not work without it. Pages that are open already "
          "stay as they are.<p>" +
          choice("runScripts", "yes", "Run scripts", scripts) + choice("runScripts", "no", "Do not run", !scripts);
  body += "<h2>Delete data</h2><p>" + link("twb:settings?ask=history", "History", "button") +
          link("twb:settings?ask=cookies", "Cookies", "button") + link("twb:settings?ask=cache", "Cache", "button");
  return document("Settings", body, s.incognito);
}

}  // namespace

std::optional<std::string> internalPage(const InternalUrl& url, const PageSources& sources, int64_t now) {
  if (url.page == "newtab") return newTab(sources, now);
  if (url.page == "history") return historyPage(url, sources);
  if (url.page == "bookmarks") return bookmarksPage(sources);
  if (url.page == "settings") return settingsPage(url, sources);
  return std::nullopt;
}

}  // namespace twb::browser
