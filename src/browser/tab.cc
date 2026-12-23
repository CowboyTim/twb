#include "browser/tab.h"

#include <algorithm>
#include <charconv>
#include <ctime>
#include <utility>

#include "base/log.h"
#include "base/strings.h"
#include "browser/browser.h"
#include "browser/internal_pages.h"
#include "browser/window.h"

namespace twb::browser {
namespace {

using namespace ipc;

constexpr size_t kMaxTitle = 300;
constexpr size_t kMaxEntries = 100;
// Two of them have to fit into a message.
constexpr size_t kMaxUrl = 16 * 1024;
constexpr size_t kMaxData = 32 * 1024;
// A page needs a few dozen. More would only tie up this process.
constexpr size_t kMaxFontRequests = 2000;

std::string withoutFragment(const std::string& url) { return url.substr(0, url.find('#')); }

}  // namespace

Tab::Tab(Browser& browser, Window& window) : browser_(browser), window_(window) {}

void Tab::close() {
  cancelPending();
  page_ = nullptr;
}

// ---- Going to pages ----

void Tab::cancelPending() {
  if (pending_) window_.network().cancel(pending_->id);
  pending_.reset();
  nextPage_ = nullptr;
}

void Tab::openTyped(const std::string& text) {
  const Address a = interpretAddress(text, browser_.profile().settings().searchEngine().prefix);
  Target target{.url = a.url, .isTyped = true, .isGuess = a.isGuess};
  if (a.kind == Address::Kind::Open) return open(std::move(target));
  cancelPending();
  fail(target, {"This address cannot be opened", text.substr(0, kMaxTitle), "", ""});
  browser_.onEvent("failed " + text + ": unsupported address");
}

void Tab::open(Target target) {
  cancelPending();
  const auto parsed = url::Url::parse(target.url);
  if (parsed && parsed->scheme() == "twb") return openInternal(std::move(target));
  if (!parsed || !parsed->isHttp() || target.url.size() > kMaxUrl) {
    const std::string shown = target.url.substr(0, kMaxTitle);
    fail(target, {"This address cannot be opened", shown, "", ""});
    return browser_.onEvent("failed " + shown + ": unsupported address");
  }
  Navigate request{.url = target.url, .initiator = target.initiator, .cacheMode = target.cacheMode};
  pending_ = Pending{0, std::move(target), {}};
  pending_->id = window_.network().navigate(
      std::move(request), {[this](NavigationReady m) { onReady(std::move(m)); },
                           [this](NavigationFailed m) { onFailed(std::move(m)); }});
  window_.onTabChanged(*this);
}

void Tab::openInternal(Target target) {
  if (window_.pageViewport().width == 0) {
    pending_ = Pending{0, std::move(target), {}};  // until onResized()
    return;
  }
  const auto url = parseInternal(*url::Url::parse(target.url));
  Profile& profile = browser_.profile();
  auto html = internalPage(*url, {profile.history(), profile.bookmarks(), profile.settings(), window_.isIncognito()},
                           std::time(nullptr));
  if (!html) {
    fail(target, {"There is no such page", target.url.substr(0, kMaxTitle), "", ""});
    return browser_.onEvent("failed " + target.url + ": no such page");
  }
  createPage(std::move(target), 200, std::move(html));
  window_.onTabChanged(*this);
}

void Tab::onReady(NavigationReady m) {
  if (window_.pageViewport().width == 0) {
    pending_->ready = std::move(m);
    return;
  }
  if (m.url.size() > kMaxUrl) {
    window_.network().cancel(m.navigation);
    return onFailed({m.navigation, m.url.substr(0, kMaxUrl), "the address is too long", ""});
  }
  Target target = std::move(pending_->target);
  pending_.reset();
  target.url = m.url;
  createPage(std::move(target), m.status, {});
  if (nextPage_) window_.network().deliver(m.navigation, nextPage_->id);
}

void Tab::onFailed(NavigationFailed m) {
  Target target = std::move(pending_->target);
  pending_.reset();
  const std::string asked = target.url;
  if (!m.url.empty()) target.url = m.url;
  TWB_LOG(Info) << target.url << ": " << m.error << ": " << m.detail;
  Notice notice{"This page could not be loaded", m.error, "", ""};
  // Never after a certificate error: that may be someone in between.
  if (target.isGuess && asked.starts_with("https:") && m.error.find("certificate") == std::string::npos) {
    notice.button = "Try without encryption";
    notice.buttonUrl = "http:" + asked.substr(6);
  }
  const std::string url = target.url;
  fail(target, std::move(notice));
  browser_.onEvent("failed " + url + ": " + m.error);
}

void Tab::fail(const Target& target, Notice notice) {
  page_ = nullptr;
  notice_ = std::move(notice);
  commit(target, "", 0);
}

void Tab::commit(const Target& target, const std::string& title, uint32_t page) {
  const Entry entry{target.url, title, target.scrollX, target.scrollY, page};
  if (target.entry && *target.entry < entries_.size()) {
    index_ = *target.entry;
    entries_[index_] = entry;
  } else {
    if (!entries_.empty()) entries_.resize(index_ + 1);
    entries_.push_back(entry);
    if (entries_.size() > kMaxEntries) entries_.erase(entries_.begin());
    index_ = entries_.size() - 1;
  }
  window_.onTabChanged(*this);
}

void Tab::reload(bool bypassCache) {
  if (entries_.empty()) return;
  const Entry& e = entries_[index_];
  open({.url = e.url,
        .cacheMode = bypassCache ? CacheMode::Bypass : CacheMode::Validate,
        .entry = index_,
        .scrollX = e.scrollX,
        .scrollY = e.scrollY});
}

void Tab::stop() {
  if (!isLoading()) return;
  cancelPending();
  window_.onTabChanged(*this);
}

bool Tab::canGo(int offset) const {
  const auto to = static_cast<std::ptrdiff_t>(index_) + offset;
  return to >= 0 && to < static_cast<std::ptrdiff_t>(entries_.size());
}

void Tab::go(int offset) {
  if (!canGo(offset)) return;
  const size_t to = index_ + static_cast<size_t>(offset);
  const Entry& e = entries_[to];
  if (page_ && e.page == page_->id) {
    // Only another part of the same document.
    cancelPending();
    index_ = to;
    page_->target.url = e.url;
    page_->channel->send(ReturnTo{e.url, e.scrollX, e.scrollY});
    return window_.onTabChanged(*this);
  }
  open({.url = e.url, .cacheMode = CacheMode::PreferCache, .entry = to, .scrollX = e.scrollX, .scrollY = e.scrollY});
}

std::string Tab::shownUrl() const {
  if (pending_ && pending_->target.isTyped) return pending_->target.url;
  if (nextPage_ && nextPage_->target.isTyped) return nextPage_->target.url;
  return url();
}

std::string Tab::title() const {
  if (entries_.empty()) return isLoading() ? "Loading" : "New tab";
  const Entry& e = entries_[index_];
  if (!e.title.empty()) return e.title;
  return notice_ ? notice_->title : e.url;
}

// ---- Page processes ----

// A page of the browser itself comes with its HTML. Others get theirs from the
// network process.
void Tab::createPage(Target target, int32_t status, std::optional<std::string> html) {
  auto [ours, theirs] = createSocketPair();
  auto [networkEnd, rendererNetworkEnd] = createSocketPair();
  auto [decoderEnd, rendererDecoderEnd] = createSocketPair();
  auto p = std::make_unique<Page>();
  const uint32_t id = p->id = browser_.newId();
  p->target = std::move(target);
  p->status = status;
  p->process = browser_.launch("twb-renderer", Browser::Isolation::Full, {}, std::move(theirs),
                               [this, id](const std::string& how) { onPageGone(id, how); });
  // Without its decoder a page still works, only without images.
  p->decoder = browser_.launch("twb-decoder", Browser::Isolation::Full, {}, std::move(decoderEnd),
                               [](const std::string& how) { TWB_LOG(Info) << "a decoder ended with " << how; });
  if (!p->process || !p->decoder) return browser_.quit(1);
  p->channel = std::make_unique<Channel<RendererToBrowser, BrowserToRenderer>>(
      browser_.loop(), std::move(ours),
      [this, id](RendererToBrowser m) {
        std::visit(
            [&](auto&& message) {
              if (Page* page = findPage(id)) on(*page, std::move(message));
            },
            std::move(m));
      },
      [this, id](std::string_view reason) { onPageGone(id, std::string(reason)); });
  if (html) {
    p->source = std::make_unique<Channel<RendererToNetwork, NetworkToRenderer>>(
        browser_.loop(), std::move(networkEnd),
        [this, id](RendererToNetwork m) {
          const auto* fetch = std::get_if<StartFetch>(&m);
          Page* page = findPage(id);
          if (fetch && page) page->source->send(ResponseEnd{fetch->fetch, "not allowed here"});
        },
        [](std::string_view) {});
    p->source->send(ResponseStart{0, p->target.url, 200, "text/html", "utf-8"});
    for (size_t at = 0; at < html->size(); at += kMaxData) {
      const std::string_view part = std::string_view(*html).substr(at, kMaxData);
      p->source->send(ResponseData{0, {part.begin(), part.end()}});
    }
    p->source->send(ResponseEnd{0, ""});
  } else {
    window_.network().addClient(id, std::move(networkEnd));
  }
  p->channel->send(Start{window_.pageViewport(), window_.addSurface(id), std::move(rendererNetworkEnd),
                         std::move(rendererDecoderEnd), p->target.scrollX, p->target.scrollY});
  nextPage_ = std::move(p);
}

Tab::Page* Tab::findPage(uint32_t id) {
  if (page_ && page_->id == id) return page_.get();
  if (nextPage_ && nextPage_->id == id) return nextPage_.get();
  return nullptr;
}

bool Tab::onPageMisbehaved(uint32_t id, const std::string& reason) {
  if (!findPage(id)) return false;
  onPageGone(id, reason);
  return true;
}

void Tab::onPageGone(uint32_t id, const std::string& reason) {
  const Page* page = findPage(id);
  if (!page) return;  // both its channel and its exit report this
  TWB_LOG(Info) << "renderer " << page->process->pid() << " is gone: " << reason;
  const Notice notice{"This page has crashed", "Press F5 to load it again", "", ""};
  if (page == nextPage_.get()) {
    const Target target = nextPage_->target;
    nextPage_ = nullptr;
    fail(target, notice);
  } else {
    // If something else is being loaded already, that goes on.
    page_ = nullptr;
    notice_ = notice;
    window_.onTabChanged(*this);
  }
  browser_.onEvent("crashed");
}

void Tab::on(Page& page, Painted m) {
  page.scrollX = m.scrollX;
  page.scrollY = m.scrollY;
  if (&page == nextPage_.get()) {
    page_ = std::move(nextPage_);
    notice_.reset();
    commit(page_->target, page_->title, page_->id);
    const bool isGood = page_->status < 400 && !page_->isInternal();
    if (isGood && !window_.isIncognito() && browser_.profile().settings().keepsHistory()) {
      // Going back or reloading is no new visit.
      if (!page_->target.entry) {
        browser_.profile().history().add(page_->target.url, page_->title, page_->target.isTyped, std::time(nullptr));
      }
    }
  } else if (entries_[index_].page == page.id) {
    entries_[index_].scrollX = m.scrollX;
    entries_[index_].scrollY = m.scrollY;
  }
  if (window_.activeTab() == this) {
    browser_.onEvent("painted " + std::to_string(m.width) + "x" + std::to_string(m.height));
  }
}

void Tab::on(Page& page, Loaded) { browser_.onEvent("loaded " + page.target.url); }

void Tab::on(Page& page, TitleChanged m) {
  // One line of readable text, whatever the page says.
  page.title = cleanText(m.title, kMaxTitle);
  browser_.onEvent("title " + page.title);
  if (&page != page_.get()) return;
  for (Entry& e : entries_) {
    if (e.page == page.id) e.title = page.title;
  }
  // This has no effect on pages that are not in there.
  if (!window_.isIncognito() && !page.isInternal() && page.status < 400) {
    browser_.profile().history().setTitle(page.target.url, page.title);
  }
  window_.onTabChanged(*this);
}

void Tab::on(Page& page, FollowLink m) {
  if (&page != page_.get()) return;
  const auto parsed = url::Url::parse(m.url);
  const bool isInternal = parsed && parsed->scheme() == "twb" && page.isInternal();
  if (!parsed || (!parsed->isHttp() && !isInternal)) return onPageGone(page.id, "forbidden link");
  if (isInternal) {
    if (const auto url = parseInternal(*parsed); url->page == "do") return runAction(*url);
  }
  Target target{.url = parsed->href()};
  if (!page.isInternal()) target.initiator = page.target.url;
  if (m.target == LinkTarget::Current) return open(std::move(target));
  if (!std::exchange(page.mayOpenTab, false)) return;
  window_.openTab(std::move(target), m.target == LinkTarget::BackgroundTab);
}

void Tab::on(Page& page, WentToPart m) {
  if (&page != page_.get()) return;
  const auto parsed = url::Url::parse(m.url);
  if (!parsed || m.url.size() > kMaxUrl || withoutFragment(parsed->href()) != withoutFragment(page.target.url)) {
    return onPageGone(page.id, "forbidden address");
  }
  page.target.url = parsed->href();
  commit({.url = page.target.url, .scrollX = page.scrollX, .scrollY = page.scrollY}, page.title, page.id);
}

void Tab::on(Page& page, SetCursor m) {
  page.cursor = m.cursor;
  if (&page == page_.get()) window_.onCursorChanged(*this);
}

void Tab::on(Page& page, RequestFont m) {
  if (++page.fontRequests > kMaxFontRequests) return page.channel->send(FontMissing{m.request});
  gfx::FontMatcher& matcher = browser_.fontMatcher();
  const uint16_t weight = std::clamp<uint16_t>(m.weight, 1, 1000);
  std::optional<gfx::FontFile> f;
  if (m.codepoint != 0) {
    f = matcher.fallbackFor(m.codepoint, weight, m.italic);
  } else {
    for (const std::string& family : m.families) {
      if ((f = matcher.match(family, weight, m.italic))) break;
    }
    if (!f) f = matcher.match("serif", weight, m.italic);
  }
  if (!f) return page.channel->send(FontMissing{m.request});
  page.channel->send(FontFound{m.request, std::move(f->fd), f->faceIndex, f->syntheticBold, f->syntheticItalic});
}

// ---- What the links in the browser's own pages do ----

void Tab::runAction(const InternalUrl& url) {
  Profile& profile = browser_.profile();
  Bookmarks& bookmarks = profile.bookmarks();
  const std::string what = url.get("what"), idText = url.get("id");
  uint32_t id = 0;
  std::from_chars(idText.data(), idText.data() + idText.size(), id);
  const auto refresh = [this] { reload(); };

  if (what == "set") {
    profile.settings().set(url.get("name"), url.get("value"));
    browser_.onSettingsChanged();
  } else if (what == "clear") {
    const std::string data = url.get("data");
    if (data == "history") profile.history().clear();
    if (data == "cookies" || data == "cache") browser_.clearNetworkData(data == "cookies", data == "cache");
    return open({.url = "twb:settings", .entry = index_});
  } else if (what == "forget") {
    profile.history().remove(url.get("url"));
  } else if (what == "folder") {
    return window_.prompt("Name of the folder", "", [refresh, &bookmarks](const std::string& name) {
      bookmarks.addFolder(name);
      refresh();
    });
  } else if (const Bookmark* b = bookmarks.find(id)) {
    if (what == "rename") {
      return window_.prompt("New name", b->title, [refresh, id, &bookmarks](const std::string& name) {
        bookmarks.rename(id, name);
        refresh();
      });
    }
    if (what == "up") bookmarks.move(id, Bookmarks::Move::Up);
    if (what == "down") bookmarks.move(id, Bookmarks::Move::Down);
    if (what == "in") bookmarks.move(id, Bookmarks::Move::In);
    if (what == "out") bookmarks.move(id, Bookmarks::Move::Out);
    if (what == "remove") bookmarks.remove(id);
    browser_.onBookmarksChanged();
  }
  refresh();
}

// ---- Input ----

void Tab::onInput(const PointerEvent& m) {
  if (!page_) return;
  if (m.action == PointerAction::Press || m.action == PointerAction::Release) page_->mayOpenTab = true;
  page_->channel->send(m);
}

void Tab::onInput(const WheelEvent& m) {
  if (page_) page_->channel->send(m);
}

void Tab::onInput(const KeyPressed& m) {
  if (page_) page_->channel->send(m);
}

void Tab::onResized() {
  for (Page* p : {page_.get(), nextPage_.get()}) {
    if (p) p->channel->send(Resize{window_.pageViewport()});
  }
  if (!pending_ || window_.pageViewport().width == 0) return;
  if (pending_->ready) {
    onReady(*std::exchange(pending_->ready, {}));
  } else if (pending_->id == 0) {
    openInternal(std::exchange(pending_, {})->target);
  }
}

void Tab::onGpuReplaced() {
  for (Page* p : {page_.get(), nextPage_.get()}) {
    if (p) p->channel->send(ReplaceGpu{window_.addSurface(p->id)});
  }
}

}  // namespace twb::browser
