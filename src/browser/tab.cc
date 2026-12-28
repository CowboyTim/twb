#include "browser/tab.h"

#include <algorithm>
#include <charconv>
#include <cmath>
#include <ctime>
#include <type_traits>
#include <utility>

#include "base/log.h"
#include "base/strings.h"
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
constexpr size_t kMaxClipboardText = kMaxMessageSize / 2;  // as the GPU process reads it
// A page needs a few dozen. More would only tie up this process.
constexpr size_t kMaxFontRequests = 2000;

// Marks that a page's own navigation is being handled, for as long as it is.
struct PageCall {
  bool& flag;
  bool was;
  explicit PageCall(bool& f) : flag(f), was(std::exchange(f, true)) {}
  ~PageCall() { flag = was; }
};

// As one line for whoever reads the output.
std::string oneLine(std::string text) {
  for (char& c : text) {
    if (static_cast<unsigned char>(c) < 0x20) c = ' ';
  }
  return text;
}

// The three that forms have.
bool isFormType(const std::string& type) {
  if (type.size() > 200 || !std::all_of(type.begin(), type.end(), [](char c) { return c >= 0x20 && c < 0x7F; })) {
    return false;
  }
  return type == "application/x-www-form-urlencoded" || type == "text/plain" ||
         type.starts_with("multipart/form-data; boundary=");
}

std::vector<Bytes> optionalBytes(const std::optional<std::string>& s) {
  std::vector<Bytes> out;
  if (s) out.push_back(Bytes::of(*s));
  return out;
}

// A page that is busy with a script can catch up with this many messages later.
constexpr size_t kMaxWaiting = 1000;

// That a page may start for one thing that the user does.
constexpr int kMaxDownloadsAtOnce = 20;

std::string withoutFragment(const std::string& url) { return url.substr(0, url.find('#')); }

// Without the bidi embedding, override and isolate controls (U+202A..U+202E, U+2066..U+2069), which would
// turn the rest of the text around.
std::string withoutBidi(std::string_view s) {
  std::string out;
  for (size_t i = 0; i < s.size(); ++i) {
    if (static_cast<unsigned char>(s[i]) == 0xE2 && i + 2 < s.size()) {
      const auto b1 = static_cast<unsigned char>(s[i + 1]), b2 = static_cast<unsigned char>(s[i + 2]);
      if ((b1 == 0x80 && b2 >= 0xAA && b2 <= 0xAE) || (b1 == 0x81 && b2 >= 0xA6 && b2 <= 0xA9)) {
        i += 2;
        continue;
      }
    }
    out += s[i];
  }
  return out;
}

// What the user may see of a question of a page: its text, shortened. Its line breaks are kept; other
// control characters are spaces.
std::string visibleText(std::string_view text, size_t maxBytes) {
  std::string out;
  bool isFirst = true;
  for (size_t at = 0; at <= text.size() && out.size() < maxBytes;) {
    const size_t end = std::min(text.find('\n', at), text.size());
    if (!isFirst) out += '\n';
    isFirst = false;
    out += cleanText(withoutBidi(text.substr(at, end - at)), maxBytes - out.size());
    at = end + 1;
  }
  return out;
}

// The host of an address, and its port unless that is the default.
std::string hostAndPort(const std::string& address) {
  const auto parsed = url::Url::parse(address);
  if (!parsed || !parsed->hasHost()) return "";
  return parsed->port() ? parsed->host() + ":" + std::to_string(*parsed->port()) : parsed->host();
}

// Pages that take longer than this to say whether they may be left, or to unload, are left anyway.
constexpr auto kLeaveWait = std::chrono::milliseconds(1000);
constexpr auto kUnloadWait = std::chrono::milliseconds(500);

}  // namespace

Tab::Tab(Browser& browser, Window& window) : browser_(browser), window_(window) {}

void Tab::close() {
  auto dropped = std::exchange(leave_, std::nullopt);  // its callback is not called any more
  cancelPending();
  questions_.clear();
  if (page_) leftPage(page_->id);
  page_ = nullptr;
}

// ---- Going to pages ----

void Tab::cancelPending() {
  ++generation_;
  if (pending_ && pending_->id) window_.session().network.cancel(pending_->id);
  if (navigationFetch_) window_.session().serviceWorkers.removeTabAsker(std::exchange(navigationFetch_, 0));
  pending_.reset();
  if (nextPage_) {
    dropQuestions(nextPage_->id);
    leftPage(nextPage_->id);
  }
  nextPage_ = nullptr;
}

void Tab::openTyped(const std::string& text) {
  const Address a = interpretAddress(text, browser_.profile().settings().searchEngine().prefix);
  Target target{.url = a.url, .isTyped = true, .isGuess = a.isGuess};
  if (a.kind == Address::Kind::Open) return open(std::move(target));
  cancelPending();
  askToLeave([weak = weak_from_this(), text, target](bool isAllowed) {
    const auto tab = weak.lock();
    if (!tab || !isAllowed) return;
    tab->failAfterUnload(target, {"This address cannot be opened", text.substr(0, kMaxTitle), "", ""},
                         "failed " + text + ": unsupported address");
  });
}

void Tab::open(Target target) {
  cancelPending();
  // Whatever the page says, the navigation goes on only if it may be left.
  askToLeave([weak = weak_from_this(), target = std::move(target)](bool isAllowed) mutable {
    const auto tab = weak.lock();
    if (!tab) return;
    if (isAllowed) return tab->startOpen(std::move(target));
    tab->window_.onTabChanged(*tab);  // the address bar shows the page again
  });
}

void Tab::startOpen(Target target) {
  const auto parsed = url::Url::parse(target.url);
  if (parsed && parsed->scheme() == "twb") return openInternal(std::move(target));
  if (!parsed || !parsed->isHttp() || target.url.size() > kMaxUrl) {
    const std::string shown = target.url.substr(0, kMaxTitle);
    return failAfterUnload(target, {"This address cannot be opened", shown, "", ""},
                           "failed " + shown + ": unsupported address");
  }
  pending_ = Pending{0, std::move(target), {}};
  // A service worker of the address answers first; otherwise, or if it cannot, the network loads it.
  if (!askServiceWorker()) navigate({});
  window_.onTabChanged(*this);
}

// The head of the document request, as the loader sends it to a document (network/loader.cc).
bool Tab::askServiceWorker() {
  const Target& target = pending_->target;
  const auto parsed = url::Url::parse(target.url);
  if (!parsed || target.cacheMode == ipc::CacheMode::Bypass || !runsScripts()) return false;
  ipc::ServiceFetchHead head;
  head.method = target.post ? "POST" : "GET";
  head.headers = {{"Accept", "text/html,application/xhtml+xml,application/xml;q=0.9,*/*;q=0.8"}, {"Upgrade-Insecure-Requests", "1"}};
  if (target.post && !target.post->contentType.empty()) head.headers.push_back({"Content-Type", target.post->contentType});
  head.mode = ipc::ServiceFetchMode::Navigate;
  head.credentials = ipc::Credentials::Include;
  head.redirect = ipc::RedirectMode::Manual;
  head.cacheMode = target.cacheMode;
  head.referrerPolicy = target.referrerPolicy;
  if (const auto from = url::Url::parse(target.initiator)) head.referrer = url::referrerFor(*from, *parsed, target.referrerPolicy);
  head.destination = "document";
  head.isReload = target.isReload;
  head.isHistory = target.isHistory;
  std::vector<ipc::RequestBody> body;
  if (target.post) {
    auto made = ipc::RequestBody::of(target.post->body);
    if (!made) return false;  // too large: the network says so
    body.push_back(std::move(*made));
  }
  ServiceWorkers& workers = window_.session().serviceWorkers;
  const uint32_t asker = browser_.newId();
  workers.addTabAsker(asker, [weak = weak_from_this(), generation = generation_](ServiceFetches::ToAsker message) {
    if (const auto tab = weak.lock()) tab->onWorkerAnswer(generation, std::move(message));
  });
  // Set before the call: the answer may come during it, and it must find the asker of this navigation.
  navigationFetch_ = asker;
  const unsigned generation = generation_;
  const std::string url = target.url;  // the call may end the pending navigation
  const std::optional<uint32_t> replaced = page_ ? std::optional<uint32_t>(page_->id) : std::nullopt;
  std::string resultingClient;
  const bool isGiven = workers.startNavigationFetch(asker, url, head, std::move(body), replaced, resultingClient, currentTime());
  if (generation == generation_ && pending_) pending_->target.resultingClient = std::move(resultingClient);
  if (!isGiven) {
    navigationFetch_ = 0;
    workers.removeTabAsker(asker);
    return false;
  }
  window_.session().scheduleServiceWorkers();  // the answer may time out
  return true;
}

// Loads the navigation of pending_ by the network. The answer of a worker, if there is one, is its response.
ipc::NavigationId Tab::navigate(std::vector<ipc::Bytes> answer) {
  Target& target = pending_->target;
  Navigate request{.url = target.url, .initiator = target.initiator, .cacheMode = target.cacheMode, .referrerPolicy = target.referrerPolicy};
  if (const auto post = std::exchange(target.post, nullptr)) {
    // A new body of the form: the network takes its own, as a worker has its own.
    auto made = ipc::RequestBody::of(post->body);
    if (!made) {
      onFailed({0, target.url, "the form is too large", ""});
      return 0;
    }
    request.post.push_back(std::move(*made));
    request.contentType = post->contentType;
  }
  request.answer = std::move(answer);
  pending_->id = window_.session().network.navigate(
      std::move(request), {[this](NavigationReady m) { onReady(std::move(m)); },
                           [this](NavigationFailed m) { onFailed(std::move(m)); }});
  return pending_->id;
}

// The answer of a worker to the navigation of one generation. A navigation that has moved on gets none of it. Only the
// head comes here: the body goes to the session's NavigationAnswers, which outlives the pending navigation.
void Tab::onWorkerAnswer(unsigned generation, ServiceFetches::ToAsker message) {
  if (generation != generation_ || !pending_) return;
  auto* answer = std::get_if<ipc::ServiceFetchAnswer>(&message);
  if (!answer) return;
  Session& session = window_.session();
  ServiceWorkers& workers = session.serviceWorkers;
  const uint32_t asker = navigationFetch_;
  navigationFetch_ = 0;
  if (answer->result == ipc::ServiceFetchResult::Response) {
    // Moved, not copied: an initializer list would copy the head.
    std::vector<ipc::Bytes> head;
    head.push_back(std::move(answer->head));
    const ipc::NavigationId navigation = navigate(std::move(head));
    if (!navigation) return workers.removeTabAsker(asker);
    // The body is relayed from here on, whatever the tab does next: the network's answer is its navigation's.
    session.navigationAnswers.start(navigation, asker);
    workers.addTabAsker(asker, session.navigationAnswers.receiver(asker));
    return;
  }
  // Nothing follows a network answer or a failure, so the worker is not needed any more.
  workers.endTabAsker(asker);
  if (answer->result == ipc::ServiceFetchResult::Network) return (void)navigate({});
  onFailed({0, pending_->target.url, "the service worker of the site failed", ""});
}

bool Tab::runsScripts() const {
  return browser_.options().javascript && browser_.profile().settings().runsScripts();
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
    return failAfterUnload(target, {"There is no such page", target.url.substr(0, kMaxTitle), "", ""},
                           "failed " + target.url + ": no such page");
  }
  afterUnload([target, html = std::move(*html)](Tab& tab) mutable {
    tab.createPage(std::move(target), 200, std::move(html));
    tab.window_.onTabChanged(tab);
  });
}

void Tab::onReady(NavigationReady m) {
  if (window_.pageViewport().width == 0) {
    pending_->ready = std::move(m);
    return;
  }
  if (m.isDownload) return onDownload(std::move(m));
  if (m.url.size() > kMaxUrl) {
    window_.session().network.cancel(m.navigation);
    return onFailed({m.navigation, m.url.substr(0, kMaxUrl), "the address is too long", ""});
  }
  // The old page is told first, so that what it has stored is there for the new one.
  afterUnload([ready = std::move(m)](Tab& tab) { tab.finishReady(ready); });
}

void Tab::finishReady(const NavigationReady& ready) {
  if (!pending_) return;
  Target target = std::move(pending_->target);
  pending_.reset();
  target.url = ready.url;
  createPage(std::move(target), ready.status, {});
  if (nextPage_) {
    window_.session().network.deliver(ready.navigation, nextPage_->id);
    window_.session().navigationAnswers.delivered(ready.navigation, nextPage_->id);
  }
}

// The page stays, or if there is none, the tab goes.
void Tab::onDownload(NavigationReady m) {
  const Target target = std::move(pending_->target);
  pending_.reset();
  if (target.mayDownload && (target.initiator.empty() || !page_ || mayDownload(*page_))) {
    browser_.downloads().save(window_.sharedSession(), window_.isIncognito(), std::move(m));
  } else {
    TWB_LOG(Info) << m.url << ": a download that nobody asked for";
    window_.session().network.cancel(m.navigation);
  }
  if (entries_.empty() && !page_ && !notice_) return window_.onNothingToShow(*this);
  window_.onTabChanged(*this);
}

bool Tab::mayDownload(Page& page) {
  if (page.downloadsLeft == 0) return false;
  --page.downloadsLeft;
  return true;
}

bool Tab::onDownloadFound(uint32_t id, const NavigationReady& ready) {
  Page* const page = findPage(id);
  if (!page || !mayDownload(*page)) return false;
  browser_.downloads().save(window_.sharedSession(), window_.isIncognito(), ready);
  return true;
}

void Tab::on(Page& page, SaveBytes m) {
  if (page.isUnloaded) return;
  if (page.isInternal() || m.bytes.size() != 1 || m.bytes[0].size > kMaxSavedBytes) return onPageGone(page.id, "forbidden download");
  if (mayDownload(page)) browser_.downloads().saveBytes(window_.sharedSession(), window_.isIncognito(), m.fileName, m.type, std::move(m.bytes));
}

void Tab::on(Page& page, AskForFiles m) {
  if (page.isUnloaded) return;
  if (page.isInternal()) return onPageGone(page.id, "forbidden question for files");
  // It was to check this itself.
  if (&page != page_.get() || !page.isUsed()) return filesGiven(page.id, m.request, true);
  browser_.uploads().ask(shared_from_this(), page.id, std::move(m));
}

void Tab::giveFile(uint32_t id, GiveFile m) {
  if (Page* const page = findPage(id)) page->channel->send(std::move(m));
}

void Tab::filesGiven(uint32_t id, uint32_t request, bool isCancelled) {
  if (Page* const page = findPage(id)) page->channel->send(FilesGiven{request, isCancelled});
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
  failAfterUnload(std::move(target), std::move(notice), "failed " + url + ": " + m.error);
}

void Tab::fail(const Target& target, Notice notice) {
  if (page_) dropQuestions(page_->id);
  page_ = nullptr;
  notice_ = std::move(notice);
  commit(target, "", 0);
}

void Tab::failAfterUnload(Target target, Notice notice, std::string event) {
  afterUnload([target = std::move(target), notice = std::move(notice), event = std::move(event)](Tab& tab) {
    tab.fail(target, notice);
    tab.browser_.onEvent(event);
  });
}

void Tab::afterUnload(std::function<void(Tab&)> then) {
  unload([weak = weak_from_this(), generation = generation_, then = std::move(then)] {
    const auto tab = weak.lock();
    if (tab && tab->generation_ == generation) then(*tab);
  });
}

void Tab::commit(const Target& target, const std::string& title, uint32_t page) {
  const Entry entry{target.url, title, target.scrollX, target.scrollY, page, target.state};
  if (target.entry && *target.entry < entries_.size()) {
    index_ = *target.entry;
    entries_[index_] = entry;
  } else {
    if (!entries_.empty()) entries_.resize(index_ + 1);
    entries_.push_back(entry);
    if (entries_.size() > kMaxEntries) entries_.erase(entries_.begin());
    index_ = entries_.size() - 1;
  }
  if (const auto length = static_cast<uint32_t>(entries_.size()); page_ && page_->historyLength != length) {
    page_->historyLength = length;
    page_->channel->send(HistoryChanged{length});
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
        .scrollY = e.scrollY,
        .state = e.state,
        .isReload = true});
}

void Tab::stop() {
  if (!isLoading() && !leave_) return;
  cancelPending();
  cancelLeave();
  // A page that was told it is over, and is still here, must work again: its links were not followed.
  if (page_) page_->isUnloaded = false;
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
    page_->channel->send(ReturnTo{e.url, e.scrollX, e.scrollY, Bytes::of(e.state)});
    return window_.onTabChanged(*this);
  }
  open({.url = e.url,
        .cacheMode = CacheMode::PreferCache,
        .entry = to,
        .scrollX = e.scrollX,
        .scrollY = e.scrollY,
        .state = e.state,
        .isHistory = true});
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
  // The document of the navigation has the id that its fetch named, if the URL is still the one it was asked for.
  if (!p->target.resultingClient.empty()) {
    if (const auto u = url::Url::parse(p->target.url); u && u->isHttp()) {
      window_.session().serviceWorkers.reserveClient(id, 0, u->origin(), p->target.resultingClient);
    }
  }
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
    window_.session().network.addClient(id, std::move(networkEnd));
  }
  const auto url = url::Url::parse(p->target.url);
  const auto from = url::Url::parse(p->target.initiator);
  p->origin = url ? url->origin() : "";
  p->hasScripts = browser_.options().javascript && browser_.profile().settings().runsScripts() && url && url->isHttp();
  const size_t others = p->target.entry ? entries_.size() - 1 : entries_.empty() ? 0 : index_ + 1;
  p->historyLength = static_cast<uint32_t>(std::min(others + 1, kMaxEntries));
  p->channel->send(Start{.viewport = window_.pageViewport(),
                         .gpu = window_.addSurface(id),
                         .network = std::move(rendererNetworkEnd),
                         .decoder = std::move(rendererDecoderEnd),
                         .scrollX = p->target.scrollX,
                         .scrollY = p->target.scrollY,
                         .javascript = p->hasScripts,
                         .historyLength = p->historyLength,
                         .state = Bytes::of(p->target.state),
                         .referrer = url && from ? url::referrerFor(*from, *url, p->target.referrerPolicy) : ""});
  // A page in a tab that is not shown is not visible either.
  if (window_.activeTab() != this) p->channel->send(VisibilityChanged{false});
  if (nextPage_) {
    dropQuestions(nextPage_->id);
    leftPage(nextPage_->id);
  }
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
  dropQuestions(id);
  leftPage(id);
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
    if (page_) {
      dropQuestions(page_->id);
      leftPage(page_->id);
    }
    page_ = std::move(nextPage_);
    notice_.reset();
    commit(page_->target, page_->title, page_->id);
    const bool isGood = page_->status < 400 && !page_->isInternal();
    if (isGood && !window_.isIncognito() && browser_.profile().settings().keepsHistory()) {
      // Going back or reloading is no new visit.
      if (!page_->target.entry || page_->target.replaces) {
        browser_.profile().history().add(page_->target.url, page_->title, page_->target.isTyped, std::time(nullptr));
      }
    }
    // Each of these may end the page.
    const uint32_t id = page_->id;
    for (auto& change : std::exchange(page_->historyChanges, {})) {
      if (!page_ || page_->id != id) return;
      std::visit([&](auto&& c) { on(*page_, std::move(c)); }, std::move(change));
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
  // Earlier entries of the same document may have had another.
  entries_[index_].title = page.title;
  // This has no effect on pages that are not in there.
  if (!window_.isIncognito() && !page.isInternal() && page.status < 400) {
    browser_.profile().history().setTitle(page.target.url, page.title);
  }
  window_.onTabChanged(*this);
}

void Tab::on(Page& page, FollowLink m) {
  if (page.isUnloaded) return;
  const PageCall call(handlingPage_);
  const bool isNext = &page == nextPage_.get();  // which a script leaves before it is there
  const auto parsed = url::Url::parse(m.url);
  const bool isInternal = parsed && parsed->scheme() == "twb" && page.isInternal();
  if (!parsed || (!parsed->isHttp() && !isInternal)) return onPageGone(page.id, "forbidden link");
  if (!m.post.empty() && (isInternal || !isFormType(m.contentType))) return onPageGone(page.id, "forbidden form");
  if (isNext && m.target == LinkTarget::Current && !page.hasScripts) return;
  if (isInternal) {
    if (const auto url = parseInternal(*parsed); url->page == "do") return runAction(*url);
  }
  Target target{.url = parsed->href()};
  if (!page.isInternal()) target.initiator = page.target.url;
  target.referrerPolicy = m.referrerPolicy;
  target.mayDownload = m.mayDownload;
  // Other sites decide themselves what is to be saved of theirs.
  if (m.isDownload && !isInternal && m.post.empty() && parsed->origin() == page.origin) {
    if (!m.mayDownload || !mayDownload(page)) return;
    return browser_.downloads().load(window_.sharedSession(), window_.isIncognito(),
                                     {.url = target.url, .initiator = target.initiator, .referrerPolicy = target.referrerPolicy}, m.fileName);
  }
  if (!m.post.empty()) {
    auto body = m.post[0].take();
    if (!body) return onPageGone(page.id, "forbidden form");
    target.post = std::make_shared<Post>(Post{std::move(*body), std::move(m.contentType)});
  }
  if (m.target == LinkTarget::Current) {
    if (isLeftToUser(page) || !mayNavigate(page)) return;
    if (isNext) {
      target.entry = page.target.entry;
      target.replaces = target.entry.has_value();
      target.isTyped = page.target.isTyped;
    } else if (m.replace) {
      target.entry = index_;
      target.replaces = true;
    }
    return open(std::move(target));
  }
  if (!page.isUsed() || !std::exchange(page.mayOpenTab, false)) return;
  window_.openTab(std::move(target), m.target == LinkTarget::BackgroundTab);
}

void Tab::on(Page& page, WentToPart m) {
  if (page.isUnloaded) return;
  if (&page == nextPage_.get()) {
    auto& changes = page.historyChanges;
    auto* last = changes.empty() ? nullptr : std::get_if<WentToPart>(&changes.back());
    if (m.replace && last) {
      last->url = std::move(m.url);
      last->state = std::move(m.state);
      return;
    }
    if (changes.size() == kMaxEntries) changes.erase(changes.begin());
    return changes.push_back(std::move(m));
  }
  const auto parsed = url::Url::parse(m.url);
  const bool isSamePage = parsed && withoutFragment(parsed->href()) == withoutFragment(page.target.url);
  auto state = m.state.take(kMaxHistoryState);
  if (!parsed || !state || m.url.size() > kMaxUrl ||
      !(isSamePage || (page.hasScripts && parsed->origin() == page.origin))) {
    return onPageGone(page.id, "forbidden address");
  }
  page.target.url = parsed->href();
  Target target{.url = page.target.url, .scrollX = page.scrollX, .scrollY = page.scrollY, .state = std::move(*state)};
  if (m.replace) target.entry = index_;
  commit(target, page.title, page.id);
  // Pages that change by themselves must not fill the history.
  if (!isSamePage && !m.replace && std::exchange(page.mayAddVisit, false) && page.status < 400 &&
      !window_.isIncognito() && browser_.profile().settings().keepsHistory()) {
    browser_.profile().history().add(page.target.url, page.title, false, std::time(nullptr));
  }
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
    if (!f && !m.isExact) f = matcher.match("serif", weight, m.italic);
  }
  if (!f) return page.channel->send(FontMissing{m.request});
  page.channel->send(FontFound{m.request, std::move(f->fd), f->faceIndex, f->syntheticBold, f->syntheticItalic});
}

void Tab::on(Page& page, SetTextInput m) {
  page.textField.reset();
  if (m.enabled) {
    const Viewport v = window_.pageViewport();
    const auto within = [](float x, uint32_t end) {
      return std::isfinite(x) ? std::clamp(x, 0.f, static_cast<float>(end)) : 0.f;
    };
    const float x = within(m.field.x, v.width), y = within(m.field.y, v.height);
    page.textField = gfx::Rect{x, y, std::max(1.f, within(m.field.x + m.field.w, v.width) - x),
                               std::max(1.f, within(m.field.y + m.field.h, v.height) - y)};
  }
  if (&page == page_.get()) window_.onTextFieldChanged(*this);
}

void Tab::on(Page& page, SetClipboard m) {
  if (&page == page_.get() && page.isUsed()) window_.setClipboard(*this, std::move(m.text));
}

void Tab::on(Page& page, GoInHistory m) {
  if (page.isUnloaded) return;
  const PageCall call(handlingPage_);
  if (!page.hasScripts) return onPageGone(page.id, "no scripts here");
  if (isLeftToUser(page) || !mayNavigate(page)) return;
  if (m.offset != 0 && &page == nextPage_.get()) {
    if (page.historyChanges.size() < kMaxEntries) page.historyChanges.push_back(m);
    return;
  }
  if (m.offset != 0) return go(std::clamp(m.offset, -static_cast<int>(kMaxEntries), static_cast<int>(kMaxEntries)));
  if (&page == page_.get()) return reload();
  open(Target(page.target));
}

void Tab::on(Page&, ConsoleMessage m) {
  browser_.onEvent("console " + oneLine(m.level.substr(0, 20)) + " " + oneLine(std::move(m.text)));
}

bool Tab::mayNavigate(const Page& page) const {
  const bool isLeaving = &page == page_.get() && ((pending_ && pending_->target.isTyped) ||
                                                  (nextPage_ && nextPage_->target.isTyped));
  return !isLeaving || page.isUsed();
}

// ---- Leaving pages ----

bool Tab::mustAskToLeave() const {
  return page_ && !page_->isInternal() && page_->hasScripts && !page_->isUnloaded && !hasQuestion(page_->id);
}

void Tab::askToLeave(std::function<void(bool)> then) {
  cancelLeave();  // a second question replaces the first, whose answer is no
  if (!mustAskToLeave()) return then(true);
  dropClipboardQuestions(page_->id);
  const uint32_t request = browser_.newId();
  page_->channel->send(AskToLeave{request});
  // A page that the user has never used cannot ask the user, so its answer is yes whatever it says. Its
  // beforeunload handlers have run, and nothing is waited for: that keeps closing an idle tab immediate.
  if (!page_->lastInput) return then(true);
  leave_ = Leave{.page = page_->id,
                 .request = request,
                 .then = std::move(then),
                 .isByPage = handlingPage_,
                 .deadline = Clock::now() + kLeaveWait};
  armLeave(request, kLeaveWait);
}

void Tab::armLeave(uint32_t request, Clock::duration wait) {
  browser_.loop().addTimer(std::chrono::ceil<std::chrono::milliseconds>(std::max(Clock::duration::zero(), wait)),
                           [weak = weak_from_this(), request] {
                             if (const auto tab = weak.lock()) tab->checkLeave(request);
                           });
}

void Tab::checkLeave(uint32_t request) {
  // While the user answers a question to leave, no time runs.
  if (!leave_ || leave_->request != request || leave_->shownSince) return;
  const auto left = leave_->deadline - Clock::now();
  if (left > Clock::duration::zero()) return armLeave(request, left);
  finishLeave(request, true);  // no answer counts as yes
}

void Tab::finishLeave(uint32_t request, bool isAllowed) {
  if (!leave_ || leave_->request != request) return;
  const auto then = std::exchange(leave_, std::nullopt)->then;
  then(isAllowed);
}

void Tab::cancelLeave() {
  if (leave_) finishLeave(leave_->request, false);
}

void Tab::on(Page& page, MayLeave m) {
  if (!leave_ || leave_->page != page.id || leave_->request != m.request) return;
  // A no counts only if the user has said so as well.
  const bool isAllowed = !(leave_->userStayed && !m.isAllowed);
  // Posted, since the callback may close the page whose channel this is.
  browser_.loop().post([weak = weak_from_this(), request = m.request, isAllowed] {
    if (const auto tab = weak.lock()) tab->finishLeave(request, isAllowed);
  });
}

void Tab::unload(std::function<void()> then) {
  if (!page_ || page_->isInternal() || !page_->hasScripts || page_->isUnloaded) return then();
  Page& page = *page_;
  page.isUnloaded = true;
  // A page with a question open is blocked, and could not handle the unload: the question is answered no.
  for (const Question& q : questions_) {
    if (q.page == page.id && q.kind != QuestionKind::Clipboard) page.channel->send(UserAnswered{q.request, false, ""});
  }
  // Nothing is asked of a page that is over, and its questions go with it.
  auto dropped = std::exchange(leave_, std::nullopt);
  dropQuestions(page.id);
  if (unloading_) finishUnload(unloading_->page);  // the earlier wait is not needed any more
  unloading_ = Unloading{.page = page.id, .then = std::move(then)};
  page.channel->send(Unload{});
  browser_.loop().addTimer(kUnloadWait, [weak = weak_from_this(), id = page.id] {
    if (const auto tab = weak.lock()) tab->finishUnload(id);
  });
  window_.onTabChanged(*this);
}

void Tab::on(Page& page, Unloaded) {
  // Posted, since the callback may close the page whose channel this is.
  browser_.loop().post([weak = weak_from_this(), id = page.id] {
    if (const auto tab = weak.lock()) tab->finishUnload(id);
  });
}

void Tab::finishUnload(uint32_t id) {
  if (!unloading_ || unloading_->page != id) return;
  const auto then = std::exchange(unloading_, std::nullopt)->then;
  then();
}

bool Tab::isShown() const { return window_.activeTab() == this; }

void Tab::setVisible(bool isVisible) {
  for (Page* p : {page_.get(), nextPage_.get()}) {
    if (p && !p->isUnloaded) p->channel->send(VisibilityChanged{isVisible});
  }
}

// ---- Questions of pages ----

// Whether the page has a question that is the page's own, which a clipboard question does not count as.
bool Tab::hasQuestion(uint32_t page) const {
  return std::any_of(questions_.begin(), questions_.end(),
                     [&](const Question& q) { return q.page == page && q.kind != QuestionKind::Clipboard; });
}

// A question about the clipboard gives way to whatever the page asks of the user: it is answered no.
void Tab::dropClipboardQuestions(uint32_t page) {
  bool isDropped = false;
  for (auto it = questions_.begin(); it != questions_.end();) {
    if (it->page != page || it->kind != QuestionKind::Clipboard) {
      ++it;
      continue;
    }
    if (Page* const p = findPage(page)) p->channel->send(ClipboardAnswer{it->request, false, ""});
    it = questions_.erase(it);
    isDropped = true;
  }
  if (isDropped) window_.onTabChanged(*this);
}

bool Tab::isLeftToUser(const Page& page) const { return leave_ && leave_->page == page.id && !leave_->isByPage; }

void Tab::dropQuestions(uint32_t page) {
  std::erase_if(questions_, [&](const Question& q) { return q.page == page; });
  // Nothing is left to ask a page that is gone, so its leave counts as yes. Posted, since the callers may be
  // messages of the page, and the callback may close this tab.
  if (leave_ && leave_->page == page) {
    browser_.loop().post([weak = weak_from_this(), request = leave_->request] {
      if (const auto tab = weak.lock()) tab->finishLeave(request, true);
    });
  }
}

void Tab::on(Page& page, AskUser m) {
  if (page.isUnloaded) return;
  // Only the browser asks for the clipboard, see AskClipboard.
  if (m.kind == QuestionKind::Clipboard) return onPageGone(page.id, "forbidden question");
  // The page's own question comes first: a question about the clipboard gives way to it.
  dropClipboardQuestions(page.id);
  // At most one per page, and none for internal pages or once the user has blocked them.
  if (page.isInternal() || page.blocksQuestions || hasQuestion(page.id)) {
    return page.channel->send(UserAnswered{m.request, false, ""});
  }
  ++page.questionsSinceUse;
  if (m.kind == QuestionKind::Leave && leave_ && leave_->page == page.id && !leave_->shownSince) {
    leave_->shownSince = Clock::now();
  }
  questions_.push_back(Question{.id = browser_.newId(),
                                .page = page.id,
                                .request = m.request,
                                .kind = m.kind,
                                .text = visibleText(m.text, kMaxQuestion),
                                .initial = visibleText(m.initial, kMaxQuestion),
                                .typed = visibleText(m.initial, kMaxQuestion),
                                .host = hostAndPort(page.target.url),
                                // Only what the user does in the page makes "Block more" unnecessary.
                                .canBlock = m.kind != QuestionKind::Leave && page.questionsSinceUse > 1});
  window_.onTabChanged(*this);
}

void Tab::on(Page& page, AskClipboard m) {
  if (page.isUnloaded) return;
  // Only for the page that the user is in, in the tab that is shown, while the user is using it. A question
  // about the clipboard is not blocked by the others, but it waits for them, and it is asked one at a time.
  const bool isAllowed = !page.isInternal() && &page == page_.get() && window_.activeTab() == this && page.isUsed() &&
                         !page.blocksQuestions && !hasQuestion(page.id) &&
                         std::none_of(questions_.begin(), questions_.end(), [](const Question& q) { return q.kind == QuestionKind::Clipboard; });
  if (!isAllowed) return page.channel->send(ClipboardAnswer{m.request, false, ""});
  questions_.push_back(Question{.id = browser_.newId(),
                                .page = page.id,
                                .request = m.request,
                                .kind = QuestionKind::Clipboard,
                                .host = hostAndPort(page.target.url)});
  window_.onTabChanged(*this);
}

void Tab::clipboardGiven(uint32_t id, uint32_t request, std::string text) {
  Page* const page = findPage(id);
  if (!page) return;  // it is gone, and so is the question
  // The page gets the text only if it is still shown, and it is not told anything about a page that is not.
  const bool isShown = page == page_.get() && window_.activeTab() == this;
  page->channel->send(ClipboardAnswer{request, isShown, isShown ? text.substr(0, kMaxClipboardText) : ""});
}

void Tab::leftPage(uint32_t id) {
  Session& session = window_.session();
  session.workers.onPageGone(id);
  session.serviceWorkers.processGone(id, currentTime());
  session.navigationAnswers.clientGone(id);
  session.caches.processGone(id);
  session.scheduleServiceWorkers();
}

bool Tab::mayHaveServiceWorkers(uint32_t id, const std::string& url) {
  const Page* page = findPage(id);
  if (!page || !page->hasScripts || page->isInternal()) return false;
  if (!browser_.options().javascript || !browser_.profile().settings().runsScripts()) return false;
  // The top page is the one that the browser knows, which may be a page that is still loading.
  return serviceWorkersAllowed(url, page->target.url);
}

void Tab::onCacheRequest(Page& page, ipc::RendererToBrowser m) {
  if (!page.hasScripts || page.isInternal()) return onPageGone(page.id, "no caches here");
  // The page's id is its process as the caches see it. A call that breaks the contract ends the page.
  if (!window_.session().caches.receive(page.id, std::move(m))) onPageGone(page.id, "broke the Cache API");
}

// The fetch calls of a page: a request, its cancel, and the use of a piece. A page never answers a worker's fetch.
void Tab::onFetchRequest(Page& page, ipc::RendererToBrowser m) {
  if (page.isInternal()) return onPageGone(page.id, "no fetch events here");
  ServiceWorkers& workers = window_.session().serviceWorkers;
  const Time now = currentTime();
  const uint32_t process = page.id;
  const bool isOk = std::visit(
      [&](auto&& message) -> bool {
        using T = std::decay_t<decltype(message)>;
        if constexpr (std::is_same_v<T, ipc::StartServiceFetch>) {
          // With the scripts off, the page's request goes to the network at once: no worker answers for it.
          if (!runsScripts()) {
            workers.declineFetch(process, message.request);
            return true;
          }
          const uint32_t document = message.document;
          return workers.startFetch(process, document, std::move(message), now);
        } else if constexpr (std::is_same_v<T, ipc::CancelServiceFetch>) {
          return workers.cancelFetch(process, message.request);
        } else if constexpr (std::is_same_v<T, ipc::ServiceFetchUsed>) {
          return workers.fetchPieceUsed(process, message);
        } else {
          return false;
        }
      },
      std::move(m));
  if (!isOk) return onPageGone(page.id, "invalid fetch call");
  window_.session().scheduleServiceWorkers();
}

void Tab::onServiceRequest(Page& page, ipc::RendererToBrowser m) {
  if (!page.hasScripts || page.isInternal()) return onPageGone(page.id, "no service workers here");
  ServiceWorkers& workers = window_.session().serviceWorkers;
  const Time now = currentTime();
  const uint32_t process = page.id;
  // A call that the state refuses, or one that only a worker may make, is a page that breaks the contract.
  const bool isOk = std::visit(
      [&](auto&& message) -> bool {
        using T = std::decay_t<decltype(message)>;
        if constexpr (std::is_same_v<T, ipc::AddServiceClient>) {
          return workers.addClient(process, message.document, message, now);
        } else if constexpr (std::is_same_v<T, ipc::RemoveServiceClient>) {
          return workers.removeClient(process, message.document, now);
        } else if constexpr (std::is_same_v<T, ipc::RegisterServiceWorker>) {
          return workers.registerWorker(process, message.document, message, now);
        } else if constexpr (std::is_same_v<T, ipc::UpdateRegistration>) {
          return workers.updateRegistration(process, message.document, message, now);
        } else if constexpr (std::is_same_v<T, ipc::Unregister>) {
          return workers.unregister(process, message.document, message, now);
        } else if constexpr (std::is_same_v<T, ipc::GetRegistrations>) {
          return workers.getRegistrations(process, message.document, message, now);
        } else if constexpr (std::is_same_v<T, ipc::WaitForReady>) {
          return workers.waitForReady(process, message.document, message, now);
        } else if constexpr (std::is_same_v<T, ipc::PostToServiceWorker>) {
          const uint32_t document = message.document;
          return workers.postToServiceWorker(process, document, std::move(message), now);
        } else {
          return false;
        }
      },
      std::move(m));
  if (!isOk) return onPageGone(page.id, "invalid service worker call");
  window_.session().scheduleServiceWorkers();
}

void Tab::on(Page& page, ConnectWorker m) {
  if (!page.hasScripts) return onPageGone(page.id, "no scripts here");
  if (!window_.session().workers.connect(page.id, page.origin, std::move(m))) onPageGone(page.id, "invalid worker");
}

void Tab::on(Page& page, SendToPort m) {
  if (!page.hasScripts) return onPageGone(page.id, "no scripts here");
  if (!window_.session().workers.sendToPort(page.id, std::move(m))) onPageGone(page.id, "invalid port message");
}

void Tab::on(Page& page, ClosePort m) {
  if (!page.hasScripts) return onPageGone(page.id, "no scripts here");
  if (!window_.session().workers.closePort(page.id, m)) onPageGone(page.id, "invalid port");
}

void Tab::on(Page& page, WorkerGone) { onPageGone(page.id, "a page that is a worker"); }

bool Tab::sendTo(uint32_t id, BrowserToRenderer m) {
  Page* page = findPage(id);
  if (!page) return false;
  page->channel->send(std::move(m));
  return true;
}

std::optional<size_t> Tab::queuedFor(uint32_t id) {
  const Page* page = findPage(id);
  if (!page) return std::nullopt;
  return page->channel->queued();
}

void Tab::answerQuestion(bool isAccepted, const std::string& text, bool blockMore) {
  if (questions_.empty()) return;
  const Question q = questions_.front();
  questions_.erase(questions_.begin());
  if (q.kind == QuestionKind::Clipboard) {
    // The text comes from the GPU process later, and goes to the page only if it is still shown then.
    const bool isReading = isAccepted && window_.readClipboardThen([weak = weak_from_this(), id = q.page, request = q.request](std::string read) {
                             if (const auto tab = weak.lock()) tab->clipboardGiven(id, request, std::move(read));
                           });
    if (!isReading) {
      if (Page* page = findPage(q.page)) page->channel->send(ClipboardAnswer{q.request, false, ""});
    }
    return window_.onTabChanged(*this);
  }
  if (Page* page = findPage(q.page)) {
    if (blockMore) page->blocksQuestions = true;
    uint32_t leaveRequest = 0;  // of the leave that this question is about, if it is one
    if (q.kind == QuestionKind::Leave && leave_ && leave_->page == q.page) {
      leaveRequest = leave_->request;
      if (!isAccepted) leave_->userStayed = true;
      if (leave_->shownSince) {
        // The time that the user took to answer does not count.
        leave_->deadline += Clock::now() - *leave_->shownSince;
        leave_->shownSince.reset();
        armLeave(leave_->request, leave_->deadline - Clock::now());
      }
    }
    const bool isPrompt = q.kind == QuestionKind::Prompt && isAccepted;
    page->channel->send(UserAnswered{q.request, isAccepted, isPrompt ? text : ""});
    // Staying is the user's answer, so it does not wait for what the page says to it: a close or quit that
    // comes next is asked again.
    if (leaveRequest && !isAccepted) finishLeave(leaveRequest, false);
  }
  window_.onTabChanged(*this);
}

// ---- Storage ----

StorageArea& Tab::areaFor(Page& page, bool isSession) {
  if (isSession) return sessionStorage_.try_emplace(page.origin, "").first->second;
  if (!page.localStorage) page.localStorage = window_.session().storage.area(page.origin);
  return *page.localStorage;
}

void Tab::on(Page& page, GetStorage m) {
  if (!page.hasScripts) return onPageGone(page.id, "no scripts here");
  const StorageArea& area = areaFor(page, m.isSession);
  if (!m.isSession) page.missesChanges = false;
  page.channel->send(StorageContents{area.contents(), area.version()});
}

void Tab::on(Page& page, ChangeStorage m) {
  if (!page.hasScripts) return onPageGone(page.id, "no scripts here");
  Browser::StorageChange change{.origin = page.origin, .page = page.id, .url = page.target.url};
  const auto take = [](const std::vector<Bytes>& from, std::optional<std::string>& to) {
    if (from.empty()) return true;
    to = from.size() == 1 ? from[0].take(kMaxStorage) : std::nullopt;
    return to && to->size() % 2 == 0;
  };
  if (!take(m.key, change.key) || !take(m.value, change.value) || (change.value && !change.key)) {
    return onPageGone(page.id, "invalid change of the storage");
  }
  StorageArea& area = areaFor(page, m.isSession);
  if (change.key) {
    if (const std::string* old = area.find(*change.key)) change.oldValue = *old;
  }
  bool isDone = true;
  if (!change.key) {
    area.clear();
  } else if (change.value) {
    isDone = area.set(*change.key, *change.value);
  } else {
    area.remove(*change.key);
  }
  change.version = area.nextVersion();
  // Its own copy has it already, and only has to know that it is done.
  page.channel->send(StorageChanged{.isSession = m.isSession,
                                    .isOwn = true,
                                    .key = optionalBytes(change.key),
                                    .version = change.version});
  if (!isDone) {
    // Another page has just used up the space. This one has to hear what there really is.
    change.value = change.oldValue;
    change.version = area.nextVersion();
    return sendChange(page, m.isSession, change);
  }
  // The other page of this tab is about to replace this one, or to be replaced.
  if (m.isSession) {
    for (Page* p : {page_.get(), nextPage_.get()}) {
      if (p && p != &page && p->hasScripts && p->origin == page.origin) sendChange(*p, true, change);
    }
  } else if (!change.key || change.value != change.oldValue) {
    browser_.onStorageChanged(window_.session(), change);
  }
}

void Tab::sendChange(Page& page, bool isSession, const Browser::StorageChange& change) {
  page.channel->send(StorageChanged{.isSession = isSession,
                                    .key = optionalBytes(change.key),
                                    .oldValue = optionalBytes(change.oldValue),
                                    .value = optionalBytes(change.value),
                                    .url = change.url,
                                    .version = change.version});
}

void Tab::onStorageChanged(const Browser::StorageChange& change) {
  for (Page* p : {page_.get(), nextPage_.get()}) {
    if (!p || !p->hasScripts || p->id == change.page || p->origin != change.origin || p->missesChanges) continue;
    if (p->channel->queued() < kMaxWaiting) {
      sendChange(*p, false, change);
    } else {
      p->missesChanges = true;
      p->channel->send(StorageMissed{});
    }
  }
}

void Tab::on(Page& page, Broadcast m) {
  if (!page.hasScripts) return onPageGone(page.id, "no scripts here");
  const auto name = m.name.take(kMaxBroadcast), message = m.message.take(kMaxBroadcast);
  if (!name || !message) return onPageGone(page.id, "invalid broadcast");
  browser_.onBroadcast(window_.session(), page.id, page.origin, *name, *message);
}

void Tab::onBroadcast(uint32_t from, const std::string& origin, const std::string& name, const std::string& message) {
  // The other page of the same tab is about to replace that one, or to be replaced.
  if ((page_ && page_->id == from) || (nextPage_ && nextPage_->id == from)) return;
  for (Page* p : {page_.get(), nextPage_.get()}) {
    if (!p || !p->hasScripts || p->origin != origin) continue;
    // Those that are too busy to listen miss some.
    if (p->channel->queued() < kMaxWaiting) p->channel->send(Broadcast{Bytes::of(name), Bytes::of(message)});
  }
}

void Tab::onSiteDataCleared() {
  for (auto& [origin, area] : sessionStorage_) area.clear();
  for (Page* p : {page_.get(), nextPage_.get()}) {
    if (!p || !p->hasScripts) continue;
    for (const bool isSession : {false, true}) {
      Browser::StorageChange change;
      change.version = areaFor(*p, isSession).nextVersion();
      sendChange(*p, isSession, change);
    }
  }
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
    if (data == "cookies") browser_.clearSiteData();
    if (data == "cache") browser_.clearCache();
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

void Tab::onUsed() {
  page_->lastInput = Clock::now();
  page_->mayOpenTab = page_->mayAddVisit = true;
  page_->downloadsLeft = kMaxDownloadsAtOnce;
  page_->questionsSinceUse = 0;
}

void Tab::onInput(const PointerEvent& m) {
  if (!page_) return;
  if (m.action == PointerAction::Press || m.action == PointerAction::Release) onUsed();
  // Where the pointer was in the meantime does not matter any more.
  if (m.action == PointerAction::Move && page_->channel->queued() > 0) return;
  page_->channel->send(m);
}

void Tab::onInput(const WheelEvent& m) {
  if (page_ && page_->channel->queued() < kMaxWaiting) page_->channel->send(m);
}

void Tab::onInput(const KeyPressed& m) {
  if (!page_ || page_->channel->queued() >= kMaxWaiting) return;
  if (!m.isUp && !m.isRepeat && m.key != Key::Escape) onUsed();
  page_->channel->send(m);
}

void Tab::onInput(const TextInput& m) {
  if (page_) page_->channel->send(m);
}

void Tab::paste(std::string text) {
  if (page_) page_->channel->send(PasteText{std::move(text)});
}

const std::optional<gfx::Rect>& Tab::textField() const {
  static const std::optional<gfx::Rect> kNone;
  return page_ ? page_->textField : kNone;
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
