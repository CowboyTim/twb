#include "browser/window.h"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <ctime>
#include <fstream>
#include <utility>

#include "base/log.h"
#include "base/strings.h"
#include "browser/browser.h"
#include "files/names.h"
#include "gfx/png.h"
#include "storage/json.h"

namespace twb::browser {
namespace {

using namespace ipc;
using gfx::Color;
using gfx::Rect;

constexpr size_t kMaxScreenshotBytes = 1u << 30;
constexpr size_t kMaxTabs = 500;
constexpr size_t kMaxClosedTabs = 25;
constexpr size_t kMaxSuggestions = 8;
constexpr size_t kMaxText = kMaxMessageSize / 2;
// A GPU process that ends more often than this will not do better next time.
constexpr size_t kMaxGpuCrashes = 3;
constexpr std::chrono::seconds kGpuCrashPeriod{60};

// In CSS pixels.
constexpr float kStripHeight = 36, kToolbarHeight = 40, kBookmarksBarHeight = 30;
constexpr float kRowHeight = 30;  // in the menu and in folders
constexpr float kMaxBarItemWidth = 180;
constexpr float kDownloadHeight = 46;
constexpr size_t kFileRows = 12;
constexpr float kFileRowHeight = 26;
constexpr size_t kMaxDownloads = 10;  // of those that are shown
constexpr float kMaxTabWidth = 220;
constexpr float kTextSize = 13.5f;
constexpr float kPadding = 10;
constexpr float kIconSize = 16;

constexpr char kNewTab[] = "twb:newtab";

// A question of a page, as it is drawn.
constexpr float kQuestionWidth = 420;
constexpr size_t kQuestionLines = 12;  // at most; the last one ends with an ellipsis if there are more
constexpr float kQuestionLineHeight = 18;
// A click on one of its buttons that began sooner than this after it appeared does not answer it.
constexpr auto kQuestionTooSoon = std::chrono::milliseconds(300);
constexpr const char* kKindNames[] = {"alert", "confirm", "prompt", "leave", "clipboard"};

struct Theme {
  Color strip, toolbar, field, border, text, dim, accent, hover;
};
constexpr Theme kNormal{Color::rgb(0xD9DEE4), Color::rgb(0xF7F8FA), Color::rgb(0xFFFFFF), Color::rgb(0xC5CBD3),
                        Color::rgb(0x1F2933), Color::rgb(0x6B7785), Color::rgb(0x2F6FDE), {0, 0, 0, 20}};
constexpr Theme kIncognito{Color::rgb(0x202327), Color::rgb(0x2F3339), Color::rgb(0x1E2125), Color::rgb(0x4A5058),
                           Color::rgb(0xE8EAED), Color::rgb(0x9AA3AD), Color::rgb(0x8AB4F8), {255, 255, 255, 28}};
const Theme& themeFor(bool isIncognito) { return isIncognito ? kIncognito : kNormal; }

struct MenuItem {
  const char* text;
  const char* shortcut;
};
enum MenuAction : size_t { kMenuNewTab, kMenuNewWindow, kMenuNewIncognito, kMenuHistory, kMenuBookmarks, kMenuDownloads, kMenuSettings, kMenuQuit };
constexpr MenuItem kMenu[] = {
    {"New tab", "Ctrl+T"},    {"New window", "Ctrl+N"},         {"New incognito window", "Ctrl+Shift+N"},
    {"History", "Ctrl+H"},    {"Bookmarks", "Ctrl+Shift+O"},    {"Downloads", "Ctrl+J"},
    {"Settings", ""},
    {"Quit", "Ctrl+Q"},
};

const std::string& labelOf(const Bookmark& b) { return b.title.empty() ? b.url : b.title; }

bool contains(const Rect& r, float x, float y) { return x >= r.x && x < r.right() && y >= r.y && y < r.bottom(); }

void collect(const std::vector<Bookmark>& in, std::string_view query, std::vector<const Bookmark*>& out) {
  for (const Bookmark& b : in) {
    if (!b.isFolder() && matchesWords(query, b.url, b.title)) out.push_back(&b);
    collect(b.children, query, out);
  }
}

// The text as one line: line breaks and other control characters are spaces.
std::string oneLine(std::string text) {
  for (char& c : text) {
    if (static_cast<unsigned char>(c) < 0x20) c = ' ';
  }
  return text;
}

// What the question says. The browser says what a question to leave says.
std::string bodyOf(const Tab::Question& q) {
  return q.kind == QuestionKind::Leave ? "Changes that you made may not be saved." : q.text;
}

// The host of the page, as the browser knows it: not something the page says.
std::string titleOf(const Tab::Question& q) {
  if (q.kind == QuestionKind::Leave) return "Leave this page?";
  const std::string host = q.host.empty() ? std::string("This page") : q.host;
  return q.kind == QuestionKind::Clipboard ? host + " wants to read what you have copied" : host + " says";
}

}  // namespace

Window::Window(Browser& browser, std::shared_ptr<Session> session, bool incognito)
    : browser_(browser), session_(std::move(session)), isIncognito_(incognito) {}

Window::~Window() {
  for (const auto& t : tabs_) t->close();
}

void Window::open(const std::string& typedAddress) {
  if (!startGpu()) return close(1);
  if (typedAddress.empty()) return newTab();
  addTab({.url = ""}, 0, false);
  openTyped(typedAddress);
}

void Window::close(int code) {
  if (std::exchange(isClosed_, true)) return;
  gpuChannel_ = nullptr;
  gpu_ = nullptr;
  for (const auto& t : tabs_) t->close();
  browser_.onWindowClosed(*this, code);
}

std::vector<std::shared_ptr<Tab>> Window::takeTabs() {
  active_ = 0;
  return std::exchange(tabs_, {});
}

// ---- The GPU process ----

bool Window::startGpu() {
  auto [ours, theirs] = createSocketPair();
  gpu_ = browser_.launch("twb-gpu", Browser::Isolation::Gpu, {}, std::move(theirs),
                         [this](const std::string& how) { onGpuGone(how); });
  if (!gpu_) return false;
  gpuChannel_ = std::make_unique<Channel<GpuToBrowser, BrowserToGpu>>(
      browser_.loop(), std::move(ours),
      [this](GpuToBrowser m) {
        std::visit([this](auto&& message) { on(std::move(message)); }, std::move(m));
      },
      [this](std::string_view reason) { onGpuGone(std::string(reason)); });
  const bool isFirst = viewport_.width == 0;
  gpuChannel_->send(OpenWindow{isFirst ? 1024 : static_cast<uint32_t>(cssWidth()),
                               isFirst ? 768 : static_cast<uint32_t>(cssHeight()), "TWB"});
  // It knows nothing of what the one before had.
  glyphs_ = {};
  iconSize_ = 0;
  shownTitle_ = "TWB";
  shownCursor_ = Cursor::Default;
  shownTextField_.reset();
  screenshotPaths_.clear();
  pastes_.clear();
  return true;
}

void Window::onGpuGone(const std::string& how) {
  TWB_LOG(Error) << "the GPU process ended with " << how;
  gpuChannel_ = nullptr;
  gpu_ = nullptr;
  const auto now = EventLoop::Clock::now();
  while (!gpuCrashes_.empty() && now - gpuCrashes_.front() > kGpuCrashPeriod) gpuCrashes_.pop_front();
  gpuCrashes_.push_back(now);
  // Without ever having had a window there is no point in trying again.
  if (gpuCrashes_.size() > kMaxGpuCrashes || viewport_.width == 0 || !startGpu()) {
    TWB_LOG(Error) << "giving up on this window";
    return close(1);
  }
  for (const auto& t : tabs_) t->onGpuReplaced();
  updateTitle();
  updateCursor();
  updateTextInput();
  update();
}

UniqueFd Window::addSurface(uint32_t id) {
  auto [ours, theirs] = createSocketPair();
  if (gpuChannel_) gpuChannel_->send(AddSurface{id, std::move(ours)});
  return std::move(theirs);
}

bool Window::hasBookmarksBar() const {
  Profile& profile = browser_.profile();
  return profile.settings().showsBookmarksBar() && !profile.bookmarks().items().empty();
}

float Window::chromeHeight() const {
  return kStripHeight + kToolbarHeight + (hasBookmarksBar() ? kBookmarksBarHeight : 0);
}

Viewport Window::pageViewport() const {
  if (viewport_.width == 0) return {};
  const auto chrome = static_cast<uint32_t>(std::lround(chromeHeight() * viewport_.scale));
  return {viewport_.width, viewport_.height > chrome ? viewport_.height - chrome : 1, viewport_.scale};
}

void Window::on(WindowResized m) {
  const bool isFirst = viewport_.width == 0;
  if (m.viewport.width == 0 || m.viewport.height == 0) return;  // minimised
  viewport_ = m.viewport;
  if (!(viewport_.scale > 0)) viewport_.scale = 1;
  // Keeps the tabs if one of them closes the window.
  for (const auto& t : std::vector(tabs_)) t->onResized();
  if (isFirst) browser_.onEvent("ready");
  hadBookmarksBar_ = hasBookmarksBar();
  update();
}

void Window::onBookmarksBarChanged() {
  if (!hasBookmarksBar()) openFolder_.reset();
  if (hadBookmarksBar_ != hasBookmarksBar()) {
    hadBookmarksBar_ = !hadBookmarksBar_;
    // Pages have more or less room now.
    for (const auto& t : std::vector(tabs_)) t->onResized();
  }
  update();
}

bool Window::onPageMisbehaved(uint32_t page, const std::string& reason) {
  return std::any_of(tabs_.begin(), tabs_.end(), [&](const auto& t) { return t->onPageMisbehaved(page, reason); });
}

bool Window::onDownloadFound(uint32_t page, const NavigationReady& ready) {
  return std::any_of(tabs_.begin(), tabs_.end(), [&](const auto& t) { return t->onDownloadFound(page, ready); });
}

void Window::takeScreenshot(std::string path) {
  if (!gpuChannel_) return;
  if (drawScheduled_) draw();
  screenshotPaths_.push_back(std::move(path));
  gpuChannel_->send(TakeScreenshot{});
}

void Window::resizeHeadless(uint32_t width, uint32_t height) {
  if (gpuChannel_) gpuChannel_->send(ResizeHeadless{width, height});
}

void Window::on(Screenshot m) {
  if (screenshotPaths_.empty()) return;
  const std::string path = std::move(screenshotPaths_.front());
  screenshotPaths_.erase(screenshotPaths_.begin());
  const auto map = m.rgba.map(kMaxScreenshotBytes);
  if (!map || map->bytes().size() != uint64_t{m.width} * m.height * 4) {
    TWB_LOG(Error) << "bad screenshot from the GPU process";
    return;
  }
  const auto png = gfx::encodePng(m.width, m.height, map->bytes());
  std::ofstream out(path, std::ios::binary);
  out.write(reinterpret_cast<const char*>(png.data()), static_cast<std::streamsize>(png.size()));
  out.close();
  browser_.onEvent((out ? "saved " : "cannot write ") + path);
}

std::string Window::describe() const {
  using storage::Json;
  Json::Array tabs, bookmarks, suggestions, saved, files;
  for (const auto& t : tabs_) {
    const Tab::Notice* n = t->notice();
    tabs.push_back(Json::Object{{"title", t->title()},
                                {"url", t->url()},
                                {"loading", t->isLoading()},
                                {"back", t->canGo(-1)},
                                {"forward", t->canGo(1)},
                                {"notice", n ? n->title : ""},
                                {"button", n ? n->button : ""},
                                {"renderer", static_cast<int64_t>(t->rendererPid())}});
  }
  for (const Download* d : downloads()) {
    constexpr const char* kStates[] = {"running", "done", "failed", "cancelled"};
    const Spot* const stop = find(Part::DownloadStop, d->id);
    saved.push_back(Json::Object{{"name", d->name},
                                 {"state", kStates[static_cast<size_t>(d->state)]},
                                 {"received", static_cast<int64_t>(d->received)},
                                 {"length", d->length},
                                 {"error", d->error},
                                 {"stopX", stop ? static_cast<int64_t>(stop->rect.x + stop->rect.w / 2) : -1},
                                 {"stopY", stop ? static_cast<int64_t>(stop->rect.y + stop->rect.h / 2) : -1}});
  }
  for (const Suggestion& s : suggestions_) suggestions.push_back(s.url);
  if (prompt_ && prompt_->chooser) {
    for (const Spot& s : spots_) {
      if (s.part != Part::FileRow || s.index == 0) continue;
      const DirectoryEntry& e = prompt_->chooser->listed.entries[s.index - 1];
      files.push_back(Json::Object{{"name", e.name},
                                   {"isDirectory", e.isDirectory},
                                   {"x", static_cast<int64_t>(s.rect.x + s.rect.w / 2)},
                                   {"y", static_cast<int64_t>(s.rect.y + s.rect.h / 2)}});
    }
  }
  // Those in the bar and in the open folder, and where to click on them.
  for (const Spot& s : spots_) {
    if (s.part != Part::BarItem && s.part != Part::FolderItem && s.part != Part::BarMore) continue;
    const Bookmark* b = browser_.profile().bookmarks().find(static_cast<uint32_t>(s.index));
    bookmarks.push_back(Json::Object{{"title", b ? b->title : ""},
                                     {"inFolder", s.part == Part::FolderItem},
                                     {"x", static_cast<int64_t>(s.rect.x + s.rect.w / 2)},
                                     {"y", static_cast<int64_t>(s.rect.y + s.rect.h / 2)}});
  }
  Json question;  // null
  if (const Tab::Question* q = isQuestionShown() ? activeTab()->question() : nullptr) {
    Json::Object buttons;
    const auto at = [&](Part part, const char* name) {
      const Spot* s = find(part);
      if (s) buttons.emplace_back(name, Json::Object{{"x", static_cast<int64_t>(s->rect.x + s->rect.w / 2)},
                                                     {"y", static_cast<int64_t>(s->rect.y + s->rect.h / 2)}});
    };
    at(Part::QuestionAccept, "accept");
    at(Part::QuestionCancel, "cancel");
    at(Part::QuestionBlock, "block");
    question = Json::Object{{"kind", kKindNames[static_cast<size_t>(q->kind)]},
                            {"text", bodyOf(*q)},
                            {"host", q->host},
                            {"buttons", Json(std::move(buttons))}};
  }
  return Json(Json::Object{{"incognito", isIncognito_},
                           {"active", static_cast<int64_t>(active_)},
                           {"tabs", std::move(tabs)},
                           {"address", address_.text()},
                           {"typing", addressHasFocus_},
                           {"suggestions", std::move(suggestions)},
                           {"bookmarks", std::move(bookmarks)},
                           {"downloads", std::move(saved)},
                           {"files", std::move(files)},
                           {"menu", menuIsOpen_},
                           {"prompt", prompt_ ? prompt_->label : ""},
                           {"question", std::move(question)}})
      .toString();
}

// ---- Tabs ----

void Window::addTab(Tab::Target target, size_t at, bool inBackground) {
  if (tabs_.size() >= kMaxTabs) return;
  const auto tab = std::make_shared<Tab>(browser_, *this);
  tabs_.insert(tabs_.begin() + static_cast<std::ptrdiff_t>(at), tab);
  if (tabs_.size() > 1 && at <= active_) ++active_;
  if (!inBackground) activate(at);
  if (!target.url.empty()) tab->open(std::move(target));
  update();
}

void Window::openTab(Tab::Target target, bool inBackground) {
  addTab(std::move(target), std::min(active_ + 1 + children_, tabs_.size()), inBackground);
  if (inBackground) ++children_;
}

void Window::newTab() {
  addTab({.url = kNewTab}, tabs_.size(), false);
  focusAddress();
}

void Window::activate(size_t index) {
  if (index >= tabs_.size()) return;
  if (pointerIsInPage_ && index != active_) {
    PointerEvent leave;
    leave.action = PointerAction::Leave;
    if (active_ < tabs_.size()) tabs_[active_]->onInput(leave);
    pointerIsInPage_ = false;
  }
  // Only the page of the active tab is visible.
  if (Tab* previous = activeTab(); previous && previous != tabs_[index].get()) previous->setVisible(false);
  active_ = index;
  tabs_[index]->setVisible(true);
  children_ = 0;
  pageHasPointer_ = false;
  keysInPage_.clear();
  dismissOverlays();
  leaveAddress();
  syncQuestion();
  updateTitle();
  updateCursor();
  update();
}

void Window::closeTab(size_t index) {
  if (index >= tabs_.size()) return;
  if (tabs_.size() == 1) return browser_.closeWindow(*this, 0);
  const auto tab = tabs_[index];
  // Nothing to ask (or a question to leave is shown already, which closes it without asking).
  if (!tab->mustAskToLeave()) return removeTab(tab);
  if (tab->isBeingUsed()) showTab(*tab);  // so that the user sees what it asks
  tab->askToLeave([this, alive = std::weak_ptr(alive_), tab](bool isAllowed) {
    if (isAllowed && !alive.expired()) removeTab(tab);
  });
}

void Window::removeTab(std::shared_ptr<Tab> tab) {
  const auto it = std::find(tabs_.begin(), tabs_.end(), tab);
  if (it == tabs_.end()) return;  // it has gone already
  if (tabs_.size() == 1) return browser_.closeWindow(*this, 0);
  if (!isIncognito_ && !tab->url().empty() && tab->url() != kNewTab) {
    closedTabs_.push_back(tab->url());
    if (closedTabs_.size() > kMaxClosedTabs) closedTabs_.erase(closedTabs_.begin());
  }
  const auto index = static_cast<size_t>(it - tabs_.begin());
  const bool wasActive = index == active_;
  tabs_.erase(it);
  if (index < active_ || active_ == tabs_.size()) --active_;
  if (wasActive) {
    pointerIsInPage_ = false;
    activate(active_);
  }
  update();
  // The tab lives on in the background until its page has been told, and is closed then.
  // The window is kept until the page has been told: its tab still uses it.
  tab->unload([tab, keep = shared_from_this()] { tab->close(); });
}

void Window::showTab(Tab& tab) {
  const auto it = std::find_if(tabs_.begin(), tabs_.end(), [&](const auto& t) { return t.get() == &tab; });
  if (it == tabs_.end()) return;
  const auto index = static_cast<size_t>(it - tabs_.begin());
  if (index != active_) activate(index);
}

void Window::on(WindowClosed) { browser_.closeWindow(*this, 0); }

void Window::reopenTab() {
  if (closedTabs_.empty()) return;
  std::string url = std::move(closedTabs_.back());
  closedTabs_.pop_back();
  addTab({.url = std::move(url), .cacheMode = CacheMode::PreferCache}, tabs_.size(), false);
}

void Window::openInternalPage(const std::string& url) {
  if (activeTab() && activeTab()->url() == kNewTab) {
    leaveAddress();
    return activeTab()->open({.url = url});
  }
  addTab({.url = url}, tabs_.size(), false);
}

void Window::onTabChanged(Tab& tab) {
  if (&tab == activeTab()) {
    if (const Chooser* const c = chooser(); c && !tab.hasPage(c->page)) dismissOverlays();
    syncQuestion();
    showAddress();
    updateTitle();
    updateCursor();
    updateTextInput();
  }
  update();
}

void Window::onNothingToShow(Tab& tab) {
  const auto it = std::find_if(tabs_.begin(), tabs_.end(), [&](const auto& t) { return t.get() == &tab; });
  if (it == tabs_.end()) return;
  if (tabs_.size() > 1) return closeTab(static_cast<size_t>(it - tabs_.begin()));
  tab.open({.url = kNewTab});
}

void Window::onCursorChanged(Tab& tab) {
  if (&tab == activeTab()) updateCursor();
}

void Window::onTextFieldChanged(Tab& tab) {
  if (&tab == activeTab()) updateTextInput();
}

void Window::setClipboard(const Tab& tab, std::string text) {
  if (&tab == activeTab() && gpuChannel_) gpuChannel_->send(SetClipboard{text.substr(0, kMaxText)});
}

// ---- Layout ----

void Window::layOut() {
  spots_.clear();
  const float w = cssWidth(), h = cssHeight();
  const auto add = [&](Part part, const Rect& r, size_t index = 0) { spots_.push_back({part, index, r}); };

  add(Part::Strip, {0, 0, w, kStripHeight});
  const float tabWidth =
      std::clamp((w - 52) / static_cast<float>(std::max<size_t>(1, tabs_.size())), 1.f, kMaxTabWidth);
  for (size_t i = 0; i < tabs_.size(); ++i) {
    const Rect r{8 + static_cast<float>(i) * tabWidth, 4, tabWidth, kStripHeight - 4};
    add(Part::Tab, r, i);
    if (tabWidth >= 80 || (i == active_ && tabWidth >= 36)) add(Part::CloseTab, {r.right() - 28, r.y + 5, 22, 22}, i);
  }
  add(Part::NewTab, {12 + static_cast<float>(tabs_.size()) * tabWidth, 6, 28, 26});

  const float chrome = chromeHeight();
  add(Part::Toolbar, {0, kStripHeight, w, chrome - kStripHeight});
  const float y = kStripHeight + 4;
  add(Part::Back, {6, y, 32, 32});
  add(Part::Forward, {40, y, 32, 32});
  add(Part::Reload, {74, y, 32, 32});
  const Rect address = addressRect();
  add(Part::Address, address);
  if (!downloads().empty()) add(Part::Downloads, {w - 106, y, 32, 32});
  add(Part::Star, {w - 72, y, 32, 32});
  add(Part::Menu, {w - 38, y, 32, 32});

  if (const Tab* tab = activeTab(); tab && tab->notice() && !tab->notice()->button.empty()) {
    add(Part::NoticeButton, {w / 2 - 110, (chrome + h) / 2 + 48, 220, 34});
  }
  if (hasBookmarksBar()) layOutBookmarks();
  if (addressHasFocus_ && !suggestions_.empty()) {
    const float top = address.bottom() + 2;
    add(Part::Overlay, {address.x, top, address.w, 8 + kRowHeight * static_cast<float>(suggestions_.size())});
    for (size_t i = 0; i < suggestions_.size(); ++i) {
      add(Part::Suggestion, {address.x + 4, top + 4 + kRowHeight * static_cast<float>(i), address.w - 8, kRowHeight}, i);
    }
  }
  if (menuIsOpen_) {
    const Rect all{w - 266, kStripHeight + kToolbarHeight - 2, 260, 8 + kRowHeight * static_cast<float>(std::size(kMenu))};
    add(Part::Overlay, all);
    for (size_t i = 0; i < std::size(kMenu); ++i) {
      add(Part::MenuItem, {all.x + 4, all.y + 4 + kRowHeight * static_cast<float>(i), all.w - 8, kRowHeight}, i);
    }
  }
  if (downloadsAreOpen_) layOutDownloads();
  if (prompt_) {
    const Chooser* const files = chooser();
    const float width = std::min(files ? 620.f : 420.f, w - 16), more = files ? kFileRowHeight * static_cast<float>(kFileRows) + 8 : 0;
    const Rect all{(w - width) / 2, kStripHeight + kToolbarHeight + 8, width, 120 + more};
    add(Part::Overlay, all);
    for (size_t i = 0; files && i < kFileRows && files->first + i < files->rows(); ++i) {
      add(Part::FileRow, {all.x + 14, all.y + 76 + kFileRowHeight * static_cast<float>(i), all.w - 28, kFileRowHeight}, files->first + i);
    }
    add(Part::PromptField, {all.x + 14, all.y + 38, all.w - 28, 30});
    add(Part::PromptAccept, {all.right() - 94, all.y + 78 + more, 80, 30});
    add(Part::PromptCancel, {all.right() - 182, all.y + 78 + more, 80, 30});
  }
  // A question of the active tab is on top of everything, below the chrome.
  if (const Tab::Question* question = isQuestionShown() ? activeTab()->question() : nullptr) {
    const float width = std::min(kQuestionWidth, w - 16);
    const bool isPrompt = question->kind == QuestionKind::Prompt;
    questionLines_ = wrapText(bodyOf(*question), width - 28);
    const float top = chrome + 12, textTop = top + 40;
    const float fieldTop = textTop + kQuestionLineHeight * static_cast<float>(questionLines_.size()) + 8;
    const float buttonsTop = isPrompt ? fieldTop + 38 : fieldTop;
    const Rect all{(w - width) / 2, top, width, buttonsTop + 42 - top};
    add(Part::QuestionPanel, all);
    if (isPrompt) add(Part::QuestionField, {all.x + 14, fieldTop, all.w - 28, 30});
    add(Part::QuestionAccept, {all.right() - 94, buttonsTop, 80, 30});
    if (question->kind != QuestionKind::Alert) {
      const float cancelWidth = question->kind == QuestionKind::Clipboard ? 110 : 80;
      add(Part::QuestionCancel, {all.right() - 94 - 8 - cancelWidth, buttonsTop, cancelWidth, 30});
    }
    if (question->canBlock) add(Part::QuestionBlock, {all.x + 14, buttonsTop, 110, 30});
  }
}

Rect Window::addressRect() const {
  const float right = downloads().empty() ? 76 : 110;
  return {112, kStripHeight + 5, std::max(0.f, cssWidth() - right - 112), 30};
}

std::vector<const Download*> Window::downloads() const {
  std::vector<const Download*> out;
  const auto& items = browser_.downloads().items();
  for (auto d = items.rbegin(); d != items.rend() && out.size() < kMaxDownloads; ++d) {
    // Incognito windows of another session, which is still being left, have their own downloads.
    if (d->isIncognito == isIncognito_ && (!isIncognito_ || d->owner.lock() == sharedSession())) out.push_back(&*d);
  }
  return out;
}

void Window::layOutDownloads() {
  const auto all = downloads();
  const float width = std::min(380.f, cssWidth() - 12);
  const Rect panel{cssWidth() - width - 6, kStripHeight + kToolbarHeight - 2, width, 8 + kDownloadHeight * static_cast<float>(std::max<size_t>(1, all.size()))};
  spots_.push_back({Part::Overlay, 0, panel});
  for (size_t i = 0; i < all.size(); ++i) {
    const Rect row{panel.x + 4, panel.y + 4 + kDownloadHeight * static_cast<float>(i), panel.w - 8, kDownloadHeight};
    spots_.push_back({Part::DownloadItem, all[i]->id, row});
    spots_.push_back({Part::DownloadStop, all[i]->id, {row.right() - 30, row.y + 9, 26, 26}});
    if (all[i]->state == Download::State::Done) spots_.push_back({Part::DownloadFolder, all[i]->id, {row.right() - 58, row.y + 9, 26, 26}});
  }
}

void Window::layOutBookmarks() {
  const Bookmarks& bookmarks = browser_.profile().bookmarks();
  const auto& items = bookmarks.items();
  const float top = kStripHeight + kToolbarHeight, right = cssWidth() - 6;
  constexpr float kMoreWidth = 28;
  float x = 6;
  size_t shown = 0;
  for (; shown < items.size(); ++shown) {
    const Bookmark& b = items[shown];
    const float text = browser_.fonts().shape(labelOf(b), (kTextSize - 1) * viewport_.scale).width / viewport_.scale;
    const float width = std::min(kMaxBarItemWidth, std::ceil(text) + 17 + (b.isFolder() ? kIconSize + 5 : 0));
    if (x + width > right - (shown + 1 < items.size() ? kMoreWidth : 0)) break;
    spots_.push_back({Part::BarItem, b.id, {x, top, width, kBookmarksBarHeight - 4}});
    x += width + 2;
  }
  if (shown < items.size()) {
    spots_.push_back({Part::BarMore, 0, {right - kMoreWidth, top, kMoreWidth, kBookmarksBarHeight - 4}});
  }

  if (!openFolder_) return;
  std::vector<uint32_t> rows;
  if (*openFolder_ == kNotInBar) {
    for (size_t i = shown; i < items.size(); ++i) rows.push_back(items[i].id);
  } else if (const Bookmark* folder = bookmarks.find(*openFolder_)) {
    for (const Bookmark& b : folder->children) rows.push_back(b.id);
  } else {
    return openFolder_.reset();
  }
  // What does not fit is on the page that the last row leads to.
  const float below = top + kBookmarksBarHeight - 2;
  const auto room = static_cast<size_t>(std::max(1.f, (cssHeight() - below - 12) / kRowHeight));
  if (rows.size() >= room) rows.resize(room - 1);
  rows.push_back(kAllBookmarks);
  const float width = std::min(300.f, cssWidth() - 12);
  const Rect all{std::clamp(folderX_, 6.f, std::max(6.f, right - width)), below, width,
                 8 + kRowHeight * static_cast<float>(rows.size())};
  spots_.push_back({Part::Overlay, 0, all});
  for (size_t i = 0; i < rows.size(); ++i) {
    spots_.push_back({Part::FolderItem, rows[i],
                      {all.x + 4, all.y + 4 + kRowHeight * static_cast<float>(i), all.w - 8, kRowHeight}});
  }
}

Window::Spot Window::spotAt(float x, float y) const {
  for (auto s = spots_.rbegin(); s != spots_.rend(); ++s) {
    if (contains(s->rect, x, y)) return *s;
  }
  return {};
}

const Window::Spot* Window::find(Part part, size_t index) const {
  for (const Spot& s : spots_) {
    if (s.part == part && s.index == index) return &s;
  }
  return nullptr;
}

// ---- Drawing ----

void Window::update() {
  if (std::exchange(drawScheduled_, true)) return;
  browser_.loop().post([this, alive = std::weak_ptr(alive_)] {
    if (!alive.expired() && drawScheduled_) draw();
  });
}

void Window::draw() {
  drawScheduled_ = false;
  if (!gpuChannel_ || viewport_.width == 0 || tabs_.empty()) return;
  layOut();
  if (!pageHasPointer_ && pointerX_ >= 0) hovered_ = spotAt(pointerX_, pointerY_);
  const auto iconSize = static_cast<uint32_t>(std::lround(kIconSize * viewport_.scale));
  gpuChannel_->send(SubmitFrame{gfx::packFrame(gfx::recordFrame(glyphs_, [&](gfx::Canvas& c) {
    if (iconSize_ != iconSize) {
      const Theme& theme = themeFor(isIncognito_);
      for (size_t i = 0; i < kIconCount; ++i) {
        for (const bool isEnabled : {false, true}) {
          const auto id = static_cast<gfx::ImageId>(1 + i * 2 + isEnabled);
          const auto icon = static_cast<Icon>(i);
          const Color color = icon == Icon::StarFilled ? theme.accent : isEnabled ? theme.text : theme.border;
          if (iconSize_ != 0) c.removeImage(id);
          c.addImage({id, iconSize, iconSize, browser::drawIcon(icon, iconSize, color)});
        }
      }
    }
    paint(c);
  }))});
  iconSize_ = iconSize;
}

void Window::drawIcon(gfx::Canvas& canvas, Icon icon, const Rect& in, bool isEnabled) {
  const float s = viewport_.scale;
  const float size = std::round(kIconSize * s);
  canvas.drawImage({std::round((in.x + in.w / 2) * s - size / 2), std::round((in.y + in.h / 2) * s - size / 2), size, size},
                   static_cast<gfx::ImageId>(1 + static_cast<size_t>(icon) * 2 + isEnabled));
}

void Window::drawLine(gfx::Canvas& canvas, const std::string& text, float size, const Rect& in, Color color,
                      bool isCentered) {
  const float s = viewport_.scale;
  const Rect r{in.x * s, in.y * s, in.w * s, in.h * s};
  const auto line = browser_.fonts().shape(text, size * s);
  const float x = isCentered ? std::max(r.x, r.x + (r.w - line.width) / 2) : r.x;
  canvas.pushClip(r);
  line.draw(canvas, std::round(x), std::round(r.y + r.h / 2 + size * s * 0.36f), color);
  canvas.pop();
}

void Window::drawDownload(gfx::Canvas& canvas, const Download& d, const Rect& in) {
  const Theme& theme = themeFor(isIncognito_);
  const bool isDone = d.state == Download::State::Done, isRunning = d.state == Download::State::Running;
  const float width = std::max(0.f, in.w - 20 - (isDone ? 60 : 32));
  drawLine(canvas, d.name, kTextSize, {in.x + 10, in.y + 4, width, 20}, theme.text);
  std::string text = sizeText(d.received);
  if (isRunning && d.length > 0) text += " of " + sizeText(static_cast<uint64_t>(d.length));
  if (d.state == Download::State::Cancelled) text = "Cancelled";
  if (d.state == Download::State::Failed) text = "Failed: " + d.error;
  if (!d.from.empty()) text += " \u2013 " + d.from;
  drawLine(canvas, text, kTextSize - 1.5f, {in.x + 10, in.y + 22, width, 18}, theme.dim);
  if (!isRunning) return;
  const float s = viewport_.scale;
  const double part = d.length > 0 ? std::min(1.0, static_cast<double>(d.received) / static_cast<double>(d.length)) : 0;
  canvas.fillRect({(in.x + 10) * s, (in.bottom() - 5) * s, width * s, 2 * s}, theme.border);
  canvas.fillRect({(in.x + 10) * s, (in.bottom() - 5) * s, width * static_cast<float>(part) * s, 2 * s}, theme.accent);
}

void Window::drawField(gfx::Canvas& canvas, const TextField& field, bool hasFocus, const Rect& in, FieldView& view) {
  const Theme& theme = themeFor(isIncognito_);
  const float s = viewport_.scale;
  const float size = kTextSize * s;
  const Rect r{in.x * s, in.y * s, in.w * s, in.h * s};
  view.textX = in.x;
  view.line = browser_.fonts().shape(field.text(), size);
  if (!hasFocus) {
    view.scroll = 0;
  } else {
    // Keeps the cursor in sight.
    const float cursor = view.line.xOf(field.cursor());
    view.scroll = std::clamp(view.scroll, std::max(0.f, cursor - r.w + 2 * s), cursor);
    view.scroll = std::min(view.scroll, std::max(0.f, view.line.width - r.w + 2 * s));
  }
  const float x = std::round(r.x - view.scroll);
  canvas.pushClip(r);
  if (hasFocus && field.hasSelection()) {
    const auto [from, to] = field.selection();
    Color back = theme.accent;
    back.a = 80;
    // One rectangle for each run, since text from right to left turns around.
    for (const auto& run : view.line.runs) {
      const size_t begin = std::max(from, run.begin), end = std::min(to, run.end);
      if (begin >= end) continue;
      const float a = view.line.xOf(begin);
      const float b = end == run.end ? (run.rtl ? run.x : run.x + run.text.width) : view.line.xOf(end);
      canvas.fillRect({x + std::min(a, b), r.y + 5 * s, std::abs(b - a), r.h - 10 * s}, back);
    }
  }
  view.line.draw(canvas, x, std::round(r.y + r.h / 2 + size * 0.36f), theme.text);
  if (hasFocus) {
    canvas.fillRect({std::round(x + view.line.xOf(field.cursor())), r.y + 5 * s, std::max(1.f, std::round(s)), r.h - 10 * s},
                    theme.text);
  }
  canvas.pop();
}

void Window::paint(gfx::Canvas& c) {
  const Theme& theme = themeFor(isIncognito_);
  const float s = viewport_.scale;
  const auto scaled = [&](const Rect& r) { return Rect{r.x * s, r.y * s, r.w * s, r.h * s}; };
  const auto inset = [](const Rect& r, float by) { return Rect{r.x + by, r.y, std::max(0.f, r.w - 2 * by), r.h}; };
  const auto width = static_cast<float>(viewport_.width);
  const Tab& tab = *activeTab();
  const Viewport page = pageViewport();
  const float top = static_cast<float>(viewport_.height) - static_cast<float>(page.height);

  // The page, or what there is to say instead.
  const Rect pageRect{0, top, width, static_cast<float>(page.height)};
  if (tab.surface() != 0) {
    c.embed(tab.surface(), pageRect);
  } else if (const Tab::Notice* notice = tab.notice()) {
    c.fillRect(pageRect, Color::rgb(0x3A3F44));
    const float middle = (chromeHeight() + cssHeight()) / 2;
    drawLine(c, notice->title, 26, {8, middle - 40, cssWidth() - 16, 40}, Color::rgb(0xFFFFFF), true);
    drawLine(c, notice->text, 15, {8, middle + 8, cssWidth() - 16, 26}, Color::rgb(0xB8BEC4), true);
  } else {
    c.fillRect(pageRect, isIncognito_ ? theme.toolbar : theme.field);
  }

  // So that nothing in an overlay gets lost in what is behind it.
  const auto drawPanel = [&](const Rect& r) {
    c.fillRoundedRect(scaled({r.x - 1, r.y, r.w + 2, r.h + 3}), 8 * s, {0, 0, 0, 40});
    c.fillRoundedRect(scaled(r), 6 * s, theme.toolbar);
    c.strokeRect(scaled(r), 6 * s, std::max(1.f, s), theme.border);
  };
  for (const Spot& spot : spots_) {
    const Rect& r = spot.rect;
    const bool isHovered = spot == hovered_;
    const auto drawButton = [&](Icon icon, bool isEnabled) {
      if (isHovered && isEnabled) c.fillRoundedRect(scaled(r), 5 * s, theme.hover);
      drawIcon(c, icon, r, isEnabled);
    };
    switch (spot.part) {
      case Part::Strip: c.fillRect({0, 0, width, std::round(kStripHeight * s)}, theme.strip); break;
      case Part::Toolbar:
        c.fillRect({0, std::round(kStripHeight * s), width, top - std::round(kStripHeight * s)}, theme.toolbar);
        break;
      case Part::Tab: {
        const Tab& t = *tabs_[spot.index];
        const bool isActive = spot.index == active_;
        if (isActive) {
          c.fillRoundedRect(scaled({r.x, r.y, r.w, r.h}), 7 * s, theme.toolbar);
          c.fillRect(scaled({r.x, r.y + 10, r.w, r.h - 10}), theme.toolbar);
        } else if (isHovered) {
          c.fillRoundedRect(scaled({r.x + 1, r.y + 2, r.w - 2, r.h - 6}), 7 * s, theme.hover);
        } else if (spot.index + 1 != active_) {
          c.fillRect(scaled({r.right() - 1, r.y + 8, 1, r.h - 16}), theme.border);
        }
        const float right = find(Part::CloseTab, spot.index) ? 30 : 6;
        const bool isDim = !isActive || t.isLoading();
        drawLine(c, t.isLoading() ? "\u2026 " + t.title() : t.title(), kTextSize - 1,
                 {r.x + kPadding, r.y, std::max(0.f, r.w - kPadding - right), r.h}, isDim ? theme.dim : theme.text);
        break;
      }
      case Part::CloseTab: drawButton(Icon::Close, true); break;
      case Part::NewTab: drawButton(Icon::Plus, true); break;
      case Part::Back: drawButton(Icon::Back, tab.canGo(-1)); break;
      case Part::Forward: drawButton(Icon::Forward, tab.canGo(1)); break;
      case Part::Reload: drawButton(tab.isLoading() ? Icon::Stop : Icon::Reload, true); break;
      case Part::Star:
        drawButton(browser_.profile().bookmarks().findUrl(tab.url()) ? Icon::StarFilled : Icon::Star,
                   tab.url().starts_with("http"));
        break;
      case Part::Downloads: {
        drawButton(Icon::Download, true);
        uint64_t received = 0, length = 0;
        bool isRunning = false;
        for (const Download* d : downloads()) {
          if (d->state != Download::State::Running) continue;
          isRunning = true;
          received += d->received;
          length += static_cast<uint64_t>(std::max<int64_t>(d->length, 0));
        }
        if (!isRunning) break;
        const float part = length > 0 ? std::min(1.f, static_cast<float>(static_cast<double>(received) / static_cast<double>(length))) : 0;
        c.fillRect(scaled({r.x + 5, r.bottom() - 4, r.w - 10, 3}), theme.border);
        c.fillRect(scaled({r.x + 5, r.bottom() - 4, (r.w - 10) * part, 3}), theme.accent);
        break;
      }
      case Part::DownloadItem:
        if (const auto& all = browser_.downloads().items(); true) {
          const auto d = std::find_if(all.begin(), all.end(), [&](const Download& one) { return one.id == spot.index; });
          if (d == all.end()) break;
          if (isHovered && d->state == Download::State::Done) c.fillRoundedRect(scaled(r), 4 * s, theme.hover);
          drawDownload(c, *d, r);
        }
        break;
      case Part::DownloadStop: drawButton(Icon::Close, true); break;
      case Part::DownloadFolder: drawButton(Icon::Folder, true); break;
      case Part::Menu: drawButton(Icon::Menu, true); break;
      case Part::Address: {
        c.fillRoundedRect(scaled(r), 6 * s, theme.field);
        c.strokeRect(scaled(r), 6 * s, std::max(1.f, addressHasFocus_ ? 2 * s : s),
                     addressHasFocus_ ? theme.accent : theme.border);
        Rect inside = inset(r, kPadding);
        if (!addressHasFocus_) {
          const char* label = isIncognito_ && address_.text().empty()      ? "Incognito"
                              : address_.text().starts_with("http://") ? "Not secure"
                                                                           : nullptr;
          if (label) {
            const float labelWidth = browser_.fonts().shape(label, kTextSize * s).width / s;
            drawLine(c, label, kTextSize, inside, theme.dim);
            inside.x += labelWidth + 10;
            inside.w = std::max(0.f, inside.w - labelWidth - 10);
          }
        }
        drawField(c, address_, addressHasFocus_ && !prompt_, inside, addressView_);
        break;
      }
      case Part::NoticeButton:
        c.fillRoundedRect(scaled(r), 5 * s, Color::rgb(isHovered ? 0x68707A : 0x565D66));
        drawLine(c, tab.notice()->button, kTextSize, r, Color::rgb(0xFFFFFF), true);
        break;
      case Part::Overlay:
        drawPanel(r);
        if (downloadsAreOpen_ && downloads().empty()) drawLine(c, "Nothing has been downloaded yet.", kTextSize, inset(r, 14), theme.dim);
        if (prompt_) drawLine(c, prompt_->label, kTextSize, {r.x + 14, r.y + 8, r.w - 28, 26}, theme.text);
        if (const Chooser* const files = chooser(); files && !(files->problem.empty() && files->listed.error.empty())) {
          drawLine(c, files->problem.empty() ? files->listed.error : files->problem, kTextSize - 1, {r.x + 14, r.bottom() - 42, r.w - 210, 30}, theme.dim);
        }
        break;
      case Part::FileRow: {
        const Chooser& files = *chooser();
        const DirectoryEntry* const e = spot.index == 0 ? nullptr : &files.listed.entries[spot.index - 1];
        const bool isChosen = e && std::find(files.chosen.begin(), files.chosen.end(), spot.index - 1) != files.chosen.end();
        if (isHovered || isChosen) c.fillRoundedRect(scaled(r), 4 * s, theme.hover);
        if (isChosen) c.strokeRect(scaled(r), 4 * s, std::max(1.f, s), theme.accent);
        if (!e || e->isDirectory) drawIcon(c, Icon::Folder, {r.x + 6, r.y, kIconSize, r.h}, true);
        drawLine(c, e ? e->name : "..", kTextSize, {r.x + 30, r.y, r.w - 36, r.h}, !e || e->isDirectory || isWanted(files, e->name) ? theme.text : theme.dim);
        break;
      }
      case Part::BarItem:
      case Part::FolderItem: {
        const bool isOpen = openFolder_ == spot.index;
        if (isHovered || isOpen) c.fillRoundedRect(scaled(r), 4 * s, theme.hover);
        const Bookmark* b = browser_.profile().bookmarks().find(static_cast<uint32_t>(spot.index));
        Rect inside = inset(r, 8);
        if (b && b->isFolder()) {
          drawIcon(c, Icon::Folder, {inside.x, inside.y, kIconSize, inside.h}, true);
          inside.x += kIconSize + 5;
          inside.w = std::max(0.f, inside.w - kIconSize - 5);
        }
        drawLine(c, b ? labelOf(*b) : "All bookmarks", kTextSize - 1, inside, b ? theme.text : theme.dim);
        break;
      }
      case Part::BarMore:
        if (isHovered || openFolder_ == kNotInBar) c.fillRoundedRect(scaled(r), 4 * s, theme.hover);
        drawLine(c, "\u00BB", kTextSize + 2, r, theme.text, true);
        break;
      case Part::Suggestion: {
        if (isHovered || chosenSuggestion_ == spot.index) c.fillRoundedRect(scaled(r), 4 * s, theme.hover);
        const Suggestion& g = suggestions_[spot.index];
        const float half = g.title.empty() ? 0 : std::round((r.w - 20) * 0.45f);
        if (half > 0) drawLine(c, g.title, kTextSize, {r.x + 8, r.y, half - 10, r.h}, theme.text);
        drawLine(c, g.url, kTextSize, {r.x + 8 + half, r.y, r.w - 16 - half, r.h}, theme.dim);
        break;
      }
      case Part::MenuItem: {
        if (isHovered) c.fillRoundedRect(scaled(r), 4 * s, theme.hover);
        drawLine(c, kMenu[spot.index].text, kTextSize, inset(r, kPadding), theme.text);
        const float w = browser_.fonts().shape(kMenu[spot.index].shortcut, (kTextSize - 1) * s).width / s;
        drawLine(c, kMenu[spot.index].shortcut, kTextSize - 1, {r.right() - kPadding - w, r.y, w + 1, r.h}, theme.dim);
        break;
      }
      case Part::PromptField:
        c.fillRoundedRect(scaled(r), 5 * s, theme.field);
        c.strokeRect(scaled(r), 5 * s, std::max(1.f, 2 * s), theme.accent);
        drawField(c, prompt_->field, true, inset(r, 8), promptView_);
        break;
      case Part::PromptAccept:
        c.fillRoundedRect(scaled(r), 5 * s, theme.accent);
        drawLine(c, "OK", kTextSize, r, theme.field, true);
        break;
      case Part::PromptCancel:
        c.fillRoundedRect(scaled(r), 5 * s, theme.hover);
        drawLine(c, "Cancel", kTextSize, r, theme.text, true);
        break;
      case Part::QuestionPanel: {
        const Tab::Question* question = tab.question();
        drawPanel(r);
        if (question) drawLine(c, titleOf(*question), kTextSize, {r.x + 14, r.y + 8, r.w - 28, 26}, theme.text);
        for (size_t i = 0; i < questionLines_.size(); ++i) {
          const float y = r.y + 40 + kQuestionLineHeight * static_cast<float>(i);
          drawLine(c, questionLines_[i], kTextSize, {r.x + 14, y, r.w - 28, kQuestionLineHeight}, theme.text);
        }
        break;
      }
      case Part::QuestionField:
        c.fillRoundedRect(scaled(r), 5 * s, theme.field);
        c.strokeRect(scaled(r), 5 * s, std::max(1.f, 2 * s), theme.accent);
        drawField(c, questionField_, true, inset(r, 8), questionView_);
        break;
      case Part::QuestionAccept: {
        const QuestionKind kind = tab.question() ? tab.question()->kind : QuestionKind::Alert;
        c.fillRoundedRect(scaled(r), 5 * s, theme.accent);
        drawLine(c, kind == QuestionKind::Leave ? "Leave" : kind == QuestionKind::Clipboard ? "Paste" : "OK", kTextSize, r, theme.field, true);
        break;
      }
      case Part::QuestionCancel: {
        const QuestionKind kind = tab.question() ? tab.question()->kind : QuestionKind::Alert;
        c.fillRoundedRect(scaled(r), 5 * s, theme.hover);
        drawLine(c, kind == QuestionKind::Leave ? "Stay" : kind == QuestionKind::Clipboard ? "Don't allow" : "Cancel", kTextSize, r, theme.text, true);
        break;
      }
      case Part::QuestionBlock:
        c.fillRoundedRect(scaled(r), 5 * s, isHovered ? theme.hover : theme.toolbar);
        drawLine(c, "Block more", kTextSize, r, theme.dim, true);
        break;
      case Part::None: break;
    }
  }
}

void Window::showAddress() {
  if (addressIsEdited_ || !activeTab()) return;
  const std::string url = activeTab()->shownUrl();
  address_.setText(url == kNewTab ? "" : url);
  if (addressHasFocus_) address_.selectAll();
}

void Window::updateTitle() {
  if (!gpuChannel_ || !activeTab()) return;
  const std::string title = activeTab()->title() + (isIncognito_ ? " - TWB (incognito)" : " - TWB");
  if (title == shownTitle_) return;
  shownTitle_ = title;
  gpuChannel_->send(SetTitle{title.substr(0, kMaxText)});
}

void Window::updateCursor() {
  const bool isInField = hovered_.part == Part::Address || hovered_.part == Part::PromptField;
  const Cursor cursor = isInField                      ? Cursor::Text
                        : hovered_.part == Part::None && activeTab() && !isQuestionShown() ? activeTab()->cursor()
                                                                     : Cursor::Default;
  if (cursor == shownCursor_ || !gpuChannel_) return;
  shownCursor_ = cursor;
  gpuChannel_->send(SetCursor{cursor});
}

void Window::updateTextInput() {
  if (!gpuChannel_) return;
  const float s = viewport_.scale;
  std::optional<Rect> field;
  if (questionFocus()) {
    // Only a prompt has a field; the spots are of the current layout.
    layOut();
    if (const Spot* f = find(Part::QuestionField)) field = Rect{f->rect.x * s, f->rect.y * s, f->rect.w * s, f->rect.h * s};
  } else if (isEditing()) {
    const Rect r = addressRect();
    field = Rect{r.x * s, r.y * s, std::max(1.f, r.w) * s, r.h * s};
  } else if (activeTab() && activeTab()->textField()) {
    field = activeTab()->textField()->translated(0, static_cast<float>(viewport_.height - pageViewport().height));
  }
  const auto isSame = [](const Rect& a, const Rect& b) { return a.x == b.x && a.y == b.y && a.w == b.w && a.h == b.h; };
  if (field ? shownTextField_ && isSame(*field, *shownTextField_) : !shownTextField_) return;
  shownTextField_ = field;
  gpuChannel_->send(SetTextInput{field.has_value(), field.value_or(Rect{})});
}

// ---- Address bar, menu and prompt ----

void Window::focusAddress() {
  dismissOverlays();
  addressHasFocus_ = true;
  address_.selectAll();
  updateTextInput();
  update();
}

void Window::leaveAddress() {
  addressHasFocus_ = addressIsEdited_ = isSelecting_ = false;
  suggestions_.clear();
  chosenSuggestion_.reset();
  showAddress();
  updateTextInput();
  update();
}

void Window::openTyped(const std::string& text) {
  leaveAddress();
  if (Tab* tab = activeTab()) tab->openTyped(text);
}

void Window::acceptAddress(bool inNewTab) {
  const std::string text = address_.text();
  if (text.find_first_not_of(' ') == std::string::npos) return;
  if (inNewTab) addTab({.url = ""}, active_ + 1, false);
  openTyped(text);
}

void Window::setSuggestions() {
  addressIsEdited_ = true;
  chosenSuggestion_.reset();
  suggestions_.clear();
  typed_ = address_.text();
  if (browser_.profile().settings().suggestsPages() && typed_.find_first_not_of(' ') != std::string::npos) {
    Profile& profile = browser_.profile();
    std::vector<const Bookmark*> bookmarks;
    collect(profile.bookmarks().items(), typed_, bookmarks);
    for (const HistoryItem& i : profile.history().suggest(typed_, kMaxSuggestions - 2, std::time(nullptr))) {
      suggestions_.push_back({i.visited.title, i.url});
    }
    for (const Bookmark* b : bookmarks) {
      if (suggestions_.size() >= kMaxSuggestions) break;
      const bool isNew = std::none_of(suggestions_.begin(), suggestions_.end(),
                                      [&](const Suggestion& s) { return s.url == b->url; });
      if (isNew) suggestions_.push_back({b->title, b->url});
    }
  }
  update();
}

void Window::chooseSuggestion(int step) {
  if (suggestions_.empty()) return;
  const auto count = static_cast<int>(suggestions_.size());
  // One place more, for what the user has typed.
  int at = chosenSuggestion_ ? static_cast<int>(*chosenSuggestion_) : count;
  at = (at + step + count + 1) % (count + 1);
  if (at == count) {
    chosenSuggestion_.reset();
    address_.setText(typed_);
  } else {
    chosenSuggestion_ = static_cast<size_t>(at);
    address_.setText(suggestions_[*chosenSuggestion_].url);
  }
  update();
}

void Window::prompt(std::string label, std::string initial, std::function<void(const std::string&)> onAnswer) {
  leaveAddress();
  menuIsOpen_ = false;
  openFolder_.reset();
  downloadsAreOpen_ = false;
  dropPrompt();
  prompt_ = Prompt{std::move(label), {}, std::move(onAnswer)};
  prompt_->field.setText(std::move(initial));
  prompt_->field.selectAll();
  updateTextInput();
  update();
}

void Window::answerPrompt(bool accept) {
  if (!prompt_) return;
  if (accept && chooser()) return acceptFiles();
  const Prompt p = std::move(*prompt_);
  dismissOverlays();
  if (accept && p.field.text().find_first_not_of(' ') != std::string::npos) p.onAnswer(p.field.text());
}

// ---- Questions of pages ----

// Shows the question that the active tab has now, if it is not the one that is shown.
void Window::syncQuestion() {
  const Tab::Question* question = activeTab() ? activeTab()->question() : nullptr;
  const uint32_t id = question ? question->id : 0;
  if (id == shownQuestion_) return;
  shownQuestion_ = id;
  pressed_ = {};  // what began before it was there does not answer it
  questionShownAt_ = EventLoop::Clock::now();
  questionField_.setText(question ? question->typed : "");
  questionField_.selectAll();
  if (question) {
    browser_.onEvent("question " + std::string(kKindNames[static_cast<size_t>(question->kind)]) + " " + oneLine(bodyOf(*question)));
  }
  layOut();
  updateTextInput();
}

void Window::answerQuestion(bool accept, bool blockMore) {
  if (Tab* tab = activeTab(); tab && tab->question()) tab->answerQuestion(accept, questionField_.text(), blockMore);
  update();
}

bool Window::isTooSoonForQuestion() const {
  return !browser_.options().headless && EventLoop::Clock::now() - questionShownAt_ < kQuestionTooSoon;
}

void Window::onQuestionKey(const KeyPressed& m) {
  // Enter that came just as the question did may have been typed for the page: it does not answer.
  if (m.key == Key::Enter) {
    if (!isTooSoonForQuestion()) answerQuestion(true, false);
    return;
  }
  if (m.key == Key::Escape) return answerQuestion(false, false);
  const Tab::Question* question = activeTab()->question();
  if (!question || question->kind != QuestionKind::Prompt) return;
  if (onClipboardKey(m, questionField_, false, question->id)) return keepQuestionText();
  questionField_.onKey(m);
  keepQuestionText();
}

// What is typed into a prompt stays with it when its tab is left and shown again.
void Window::keepQuestionText() {
  if (Tab* tab = activeTab(); tab && tab->question()) tab->setQuestionText(questionField_.text());
  update();
}

bool Window::onClipboardKey(const KeyPressed& m, TextField& field, bool isAddress, uint32_t question) {
  if (!m.ctrl || m.alt || m.key != Key::Character) return false;
  if (m.character == 'a') field.selectAll();
  if ((m.character == 'c' || m.character == 'x') && field.hasSelection()) {
    gpuChannel_->send(SetClipboard{field.selectedText().substr(0, kMaxText)});
    if (m.character == 'x') {
      field.insert("");
      if (isAddress) setSuggestions();
    }
  }
  if (m.character == 'v') readClipboard(nullptr, question);
  return true;
}

// The text in lines that fit the width. The last of the lines that may be shown ends with an ellipsis.
std::vector<std::string> Window::wrapText(const std::string& text, float width) {
  const auto measure = [&](const std::string& s) {
    return browser_.fonts().shape(s, kTextSize * viewport_.scale).width / viewport_.scale;
  };
  std::vector<std::string> lines;
  const auto isFull = [&] { return lines.size() > kQuestionLines; };
  // The length of the character that starts at `i`, in UTF-8.
  const auto charLength = [](const std::string& s, size_t i) {
    size_t n = 1;
    while (i + n < s.size() && (static_cast<unsigned char>(s[i + n]) & 0xC0) == 0x80) ++n;
    return n;
  };
  // Adds a word to the line, or to lines of its own where it does not fit. A word too wide for a line is
  // broken between characters.
  const auto addWord = [&](std::string& line, const std::string& word) {
    if (line.empty() || measure(line + " " + word) <= width) {
      line = line.empty() ? word : line + " " + word;
      return;
    }
    lines.push_back(std::exchange(line, ""));
    if (isFull()) return;
    std::string piece;
    for (size_t i = 0; i < word.size() && !isFull();) {
      const size_t n = charLength(word, i);
      std::string next = piece + word.substr(i, n);
      if (piece.empty() || measure(next) <= width) {
        piece = std::move(next);
        i += n;
      } else {
        lines.push_back(std::exchange(piece, ""));
      }
    }
    line = std::move(piece);
  };
  // Each line of the text is wrapped on its own, so that its own line breaks are kept, and empty lines too.
  size_t at = 0;
  while (!isFull()) {
    const size_t end = std::min(text.find('\n', at), text.size());
    const std::string_view paragraph = std::string_view(text).substr(at, end - at);
    std::string line;
    for (size_t i = paragraph.find_first_not_of(' '); i != std::string_view::npos && !isFull();) {
      size_t e = paragraph.find(' ', i);
      if (e == std::string_view::npos) e = paragraph.size();
      addWord(line, std::string(paragraph.substr(i, e - i)));
      i = paragraph.find_first_not_of(' ', e);
    }
    if (!isFull()) lines.push_back(std::move(line));
    if (end >= text.size()) break;
    at = end + 1;
  }
  if (isFull()) {
    lines.resize(kQuestionLines);
    lines.back() += "\u2026";
  }
  return lines;
}

void Window::dismissOverlays() {
  menuIsOpen_ = downloadsAreOpen_ = false;
  openFolder_.reset();
  dropPrompt();
  isSelecting_ = false;
  updateTextInput();
  update();
}

void Window::dropPrompt() {
  const auto dropped = std::exchange(prompt_, std::nullopt);
  if (dropped && dropped->chooser) browser_.uploads().cancel(dropped->chooser->id);
}

// ---- Our own chooser for files ----

void Window::openChooser(ChoiceId id, uint32_t page, bool isMultiple, std::vector<std::string> accept) {
  prompt(isMultiple ? "Choose files for this page" : "Choose a file for this page", "", [](const std::string&) {});
  prompt_->chooser = Chooser{.id = id, .page = page, .isMultiple = isMultiple, .accept = std::move(accept), .listed = {}, .problem = {}, .chosen = {}};
}

void Window::onListed(DirectoryListed m) {
  Chooser* const c = chooser();
  if (!c || c->id != m.choice) return;
  const bool isFirst = c->listed.path.empty();
  if (!m.error.empty() && !isFirst) return onChooserProblem(m.choice, m.error);
  c->listed = std::move(m);
  c->chosen.clear();
  c->clicked = 0;
  c->problem.clear();
  c->first = 0;
  prompt_->field.setText(c->pathOf(""));
  updateTextInput();
  update();
  if (isFirst) browser_.onEvent("chooser");
}

void Window::onChooserProblem(ChoiceId id, std::string text) {
  Chooser* const c = chooser();
  if (!c || c->id != id) return;
  c->problem = std::move(text);
  update();
}

void Window::closeChooser(ChoiceId id) {
  if (Chooser* const c = chooser(); c && c->id == id) dismissOverlays();
}

void Window::acceptFiles() {
  Chooser& c = *chooser();
  c.problem.clear();
  update();
  const std::string& typed = prompt_->field.text();
  if (!c.chosen.empty()) {
    std::vector<std::string> paths;
    for (const size_t i : c.chosen) paths.push_back(c.pathOf(c.listed.entries[i].name));
    return browser_.uploads().open(c.id, std::move(paths));
  }
  if (!typed.empty() && typed != c.pathOf("")) browser_.uploads().openTyped(c.id, typed.starts_with('/') ? typed : c.pathOf(typed));
}

void Window::clickFile(size_t row) {
  Chooser& c = *chooser();
  c.problem.clear();
  if (row == 0) return browser_.uploads().list(c.id, c.pathOf(".."));
  const size_t i = row - 1;
  if (i >= c.listed.entries.size()) return;
  const DirectoryEntry& e = c.listed.entries[i];
  if (e.isDirectory) return browser_.uploads().list(c.id, c.pathOf(e.name));
  c.clicked = row;
  const bool wasChosen = std::erase(c.chosen, i) > 0;
  if (!c.isMultiple) c.chosen.clear();
  if (!wasChosen) c.chosen.push_back(i);
  prompt_->field.setText(c.pathOf(c.chosen.size() == 1 ? c.listed.entries[c.chosen[0]].name : ""));
  update();
}

bool Window::isWanted(const Chooser& chooser, const std::string& name) const {
  const std::string lower = toAsciiLower(name), type = files::typeOfFile(name);
  return chooser.accept.empty() || std::any_of(chooser.accept.begin(), chooser.accept.end(), [&](const std::string& a) {
    const std::string wanted = toAsciiLower(a);
    if (wanted.starts_with('.')) return lower.ends_with(wanted);
    return wanted.ends_with("/*") ? type.starts_with(std::string_view(wanted).substr(0, wanted.size() - 1)) : type == wanted;
  });
}

void Window::toggleBookmark() {
  const Tab* tab = activeTab();
  if (!tab || !tab->url().starts_with("http")) return;
  Bookmarks& bookmarks = browser_.profile().bookmarks();
  if (const Bookmark* b = bookmarks.findUrl(tab->url())) {
    bookmarks.remove(b->id);
  } else {
    bookmarks.add(tab->title(), tab->url());
  }
  browser_.onBookmarksChanged();
}

void Window::runMenuItem(size_t index) {
  dismissOverlays();
  switch (index) {
    case kMenuNewTab: return newTab();
    case kMenuNewWindow: return browser_.openWindow(false);
    case kMenuNewIncognito: return browser_.openWindow(true);
    case kMenuHistory: return openInternalPage("twb:history");
    case kMenuBookmarks: return openInternalPage("twb:bookmarks");
    case kMenuDownloads: return showDownloads();
    case kMenuSettings: return openInternalPage("twb:settings");
    case kMenuQuit: return browser_.closeAllWindows(0);
    default: return;
  }
}

// ---- Pointer ----

size_t Window::offsetIn(const FieldView& view, const TextField& field) const {
  return view.line.offsetAt((pointerX_ - view.textX) * viewport_.scale + view.scroll, field.text());
}

void Window::onInput(const PointerEvent& m) {
  if (viewport_.width == 0 || !activeTab()) return;
  if (drawScheduled_) draw();  // what is where may have changed
  if (!gpuChannel_) return;
  PointerEvent inPage = m;
  inPage.y -= static_cast<float>(viewport_.height - pageViewport().height);
  if (m.action == PointerAction::Leave) {
    if (std::exchange(pointerIsInPage_, false)) activeTab()->onInput(inPage);
    pointerX_ = pointerY_ = -1;
    hovered_ = {};
    return update();
  }
  pointerX_ = m.x / viewport_.scale;
  pointerY_ = m.y / viewport_.scale;
  const Spot spot = spotAt(pointerX_, pointerY_);

  // Whatever began in a field or in the page stays there until the release.
  if (isSelecting_ && m.action == PointerAction::Move) {
    focusedField().moveTo(offsetIn(focusedView(), focusedField()), true);
    return update();
  }
  // While a question is shown, nothing in the page reacts to the pointer.
  const bool isForPage = !isQuestionShown() && (pageHasPointer_ || spot.part == Part::None);
  if (!pageHasPointer_ && !(spot == hovered_)) {
    hovered_ = spot;
    updateCursor();
    update();
  }
  if (!isForPage && std::exchange(pointerIsInPage_, false)) {
    PointerEvent leave;
    leave.action = PointerAction::Leave;
    activeTab()->onInput(leave);
  }

  if (m.action == PointerAction::Press) {
    // The page under a question does nothing, but the panels that were open still close.
    if (spot.part == Part::None && isQuestionShown()) return dismissOverlays();
    const bool isInOverlay = spot.part >= Part::MenuItem && spot.part <= Part::Overlay;
    // These close what they opened when they are clicked again.
    const bool isOpener = spot.part == Part::Menu || spot.part == Part::Downloads || spot.part == Part::BarItem || spot.part == Part::BarMore;
    if (!isInOverlay && !isOpener) dismissOverlays();
    if (!isInOverlay && spot.part != Part::Address && addressHasFocus_) leaveAddress();
    if (isForPage) {
      pageHasPointer_ = true;
    } else {
      pressed_ = spot;
      return press(spot, m);
    }
  }
  if (isForPage) {
    pointerIsInPage_ = true;
    if (m.action == PointerAction::Release) pageHasPointer_ = false;
    return activeTab()->onInput(inPage);
  }
  if (m.action == PointerAction::Release) {
    pageHasPointer_ = false;  // a question may have come between the press and this
    const bool wasSelecting = std::exchange(isSelecting_, false);
    if (std::exchange(pressed_, {}) == spot && !wasSelecting) click(spot, m);
  }
}

void Window::press(const Spot& spot, const PointerEvent& m) {
  if (m.button != PointerButton::Left) return;
  if (Chooser* const c = chooser(); c && spot.part == Part::FileRow && m.clicks > 1) {
    pressed_ = {};
    // Only where the first click chose a file: it may have been meant for the page, or for another folder.
    if (m.clicks != 2 || spot.index == 0 || c->clicked != spot.index) return;
    if (std::find(c->chosen.begin(), c->chosen.end(), spot.index - 1) == c->chosen.end()) c->chosen.push_back(spot.index - 1);
    return answerPrompt(true);
  }
  // A button of a question does not answer it if the press began too soon after it appeared.
  const bool isQuestionButton = spot.part == Part::QuestionAccept || spot.part == Part::QuestionCancel || spot.part == Part::QuestionBlock;
  if (isQuestionButton && isTooSoonForQuestion()) {
    pressed_ = {};
    return;
  }
  if (spot.part == Part::Tab && spot.index != active_) return activate(spot.index);
  if (spot.part == Part::QuestionField) leaveAddress();
  if (spot.part != Part::Address && spot.part != Part::PromptField && spot.part != Part::QuestionField) return;
  if (spot.part == Part::Address && !addressHasFocus_) return focusAddress();
  TextField& field = focusedField();
  if (m.clicks == 2) {
    field.selectWord(offsetIn(focusedView(), field));
  } else if (m.clicks > 2) {
    field.selectAll();
  } else {
    field.moveTo(offsetIn(focusedView(), field), m.shift);
    isSelecting_ = true;
  }
  update();
}

void Window::click(const Spot& spot, const PointerEvent& m) {
  const bool isMiddle = m.button == PointerButton::Middle;
  if (isMiddle && (spot.part == Part::Tab || spot.part == Part::CloseTab)) return closeTab(spot.index);
  if (spot.part == Part::Suggestion && spot.index < suggestions_.size()) {
    const std::string url = suggestions_[spot.index].url;
    if (isMiddle || m.ctrl) return openTab({.url = url}, true);
    if (m.button == PointerButton::Left) openTyped(url);
    return;
  }
  if (spot.part == Part::BarItem || spot.part == Part::FolderItem) {
    return clickBookmark(spot, isMiddle || m.ctrl, isMiddle || m.button == PointerButton::Left);
  }
  if (m.button != PointerButton::Left) return;
  Tab& tab = *activeTab();
  switch (spot.part) {
    case Part::CloseTab: return closeTab(spot.index);
    case Part::NewTab: return newTab();
    case Part::Back: return tab.go(-1);
    case Part::Forward: return tab.go(1);
    case Part::Reload: return tab.isLoading() ? tab.stop() : tab.reload(m.shift);
    case Part::Star: return toggleBookmark();
    case Part::Menu: {
      const bool open = !menuIsOpen_;
      dismissOverlays();
      menuIsOpen_ = open;
      return;
    }
    case Part::Downloads: return showDownloads();
    case Part::DownloadItem: return browser_.downloads().open(static_cast<DownloadId>(spot.index), false);
    case Part::DownloadFolder: return browser_.downloads().open(static_cast<DownloadId>(spot.index), true);
    case Part::DownloadStop: {
      const auto id = static_cast<DownloadId>(spot.index);
      for (const Download* d : downloads()) {
        if (d->id == id && d->state == Download::State::Running) return browser_.downloads().cancel(id);
      }
      return browser_.downloads().remove(id);
    }
    case Part::BarMore: return showFolder(kNotInBar, spot.rect.x);
    case Part::MenuItem: return runMenuItem(spot.index);
    case Part::FileRow: return clickFile(spot.index);
    case Part::PromptAccept: return answerPrompt(true);
    case Part::PromptCancel: return answerPrompt(false);
    case Part::QuestionAccept: return answerQuestion(true, false);
    case Part::QuestionCancel: return answerQuestion(false, false);
    case Part::QuestionBlock: return answerQuestion(false, true);
    case Part::NoticeButton:
      if (tab.notice()) return openTyped(tab.notice()->buttonUrl);
      return;
    default: return;
  }
}

void Window::showDownloads() {
  const bool open = !downloadsAreOpen_;
  dismissOverlays();
  downloadsAreOpen_ = open;
}

void Window::showFolder(uint32_t id, float x) {
  const bool open = openFolder_ != id;
  dismissOverlays();
  if (!open) return;
  openFolder_ = id;
  folderX_ = x;
}

void Window::clickBookmark(const Spot& spot, bool inNewTab, bool isMainButton) {
  if (!isMainButton) return;
  if (spot.index == kAllBookmarks) {
    dismissOverlays();
    return openInternalPage("twb:bookmarks");
  }
  const Bookmark* b = browser_.profile().bookmarks().find(static_cast<uint32_t>(spot.index));
  if (!b) return;
  // A folder within a folder takes its place.
  if (b->isFolder()) return showFolder(b->id, spot.part == Part::BarItem ? spot.rect.x : folderX_);
  const std::string url = b->url;
  dismissOverlays();
  if (inNewTab) return openTab({.url = url}, true);
  openTyped(url);
}

void Window::onInput(const WheelEvent& m) {
  if (viewport_.width == 0 || !activeTab()) return;
  if (Chooser* const c = chooser(); c && c->rows() > kFileRows) {
    const auto to = static_cast<float>(c->first) + std::copysign(std::max(1.f, std::abs(m.dy) / kFileRowHeight), m.dy);
    c->first = static_cast<size_t>(std::clamp(to, 0.f, static_cast<float>(c->rows() - kFileRows)));
    return update();
  }
  if (isQuestionShown() || spotAt(m.x / viewport_.scale, m.y / viewport_.scale).part != Part::None) return;
  WheelEvent inPage = m;
  inPage.y -= static_cast<float>(viewport_.height - pageViewport().height);
  activeTab()->onInput(inPage);
}

// ---- Keyboard ----

void Window::onInput(const KeyPressed& m) {
  const auto it = std::find(keysInPage_.begin(), keysInPage_.end(), std::pair(m.key, m.character));
  if (m.isUp) {
    if (it == keysInPage_.end()) return;
    keysInPage_.erase(it);
    if (activeTab()) activeTab()->onInput(m);
    return;
  }
  if (!activeTab() || onShortcut(m)) return;
  // A question takes the keys, unless the user is typing in the address bar.
  if (questionFocus()) return onQuestionKey(m);
  if (isEditing()) return onFieldKey(m);
  if (m.key == Key::Escape) {
    if (menuIsOpen_ || openFolder_ || downloadsAreOpen_) return dismissOverlays();
    if (activeTab()->isLoading()) return activeTab()->stop();
  }
  if (it == keysInPage_.end()) keysInPage_.emplace_back(m.key, m.character);
  activeTab()->onInput(m);
  // The page ignores the text if it did something else with the key.
  if (m.key == Key::Character && m.character == 'v' && m.ctrl && !m.alt) readClipboard(tabs_[active_]);
}

bool Window::onShortcut(const KeyPressed& m) {
  Tab& tab = *activeTab();
  Settings& settings = browser_.profile().settings();
  if (m.key == Key::F5) return tab.reload(m.ctrl), true;
  if (m.key == Key::F6) return focusAddress(), true;
  if (m.alt && !m.ctrl) {
    // In a field these move the cursor on some systems, but not on Linux.
    if (m.key == Key::Left) return tab.go(-1), true;
    if (m.key == Key::Right) return tab.go(1), true;
    if (m.key == Key::Home) return leaveAddress(), tab.open({.url = kNewTab}), true;
    if (m.character == 'd') return focusAddress(), true;
    return false;
  }
  // AltGr counts as both.
  if (!m.ctrl || m.alt) return false;
  const size_t count = tabs_.size();
  if (m.key == Key::Tab) return activate((active_ + (m.shift ? count - 1 : 1)) % count), true;
  if (m.key == Key::PageDown) return activate((active_ + 1) % count), true;
  if (m.key == Key::PageUp) return activate((active_ + count - 1) % count), true;
  if (m.key != Key::Character) return false;
  switch (m.character) {
    case 't': return m.shift ? reopenTab() : newTab(), true;
    case 'w': return closeTab(active_), true;
    case 'n': return browser_.openWindow(m.shift), true;
    case 'l': return focusAddress(), true;
    case 'r': return tab.reload(m.shift), true;
    case 'd': return toggleBookmark(), true;
    case 'j': return showDownloads(), true;
    case 'h': return openInternalPage("twb:history"), true;
    case 'o':
      if (m.shift) openInternalPage("twb:bookmarks");
      return true;
    case 'b':
      if (!m.shift) return false;
      settings.set("showBookmarksBar", settings.showsBookmarksBar() ? "no" : "yes");
      return browser_.onSettingsChanged(), true;
    case 'q': return browser_.closeAllWindows(0), true;
    case '9': return activate(count - 1), true;
    default:
      if (m.character >= '1' && m.character <= '8') return activate(m.character - '1'), true;
      return false;
  }
}

void Window::onFieldKey(const KeyPressed& m) {
  TextField& field = focusedField();
  const bool isAddress = !prompt_;
  if (m.key == Key::Enter) return isAddress ? acceptAddress(m.alt) : answerPrompt(true);
  if (m.key == Key::Escape) {
    if (!isAddress) return answerPrompt(false);
    if (suggestions_.empty() && !addressIsEdited_) return leaveAddress();
    suggestions_.clear();
    chosenSuggestion_.reset();
    addressIsEdited_ = false;
    showAddress();
    return update();
  }
  if (isAddress && (m.key == Key::Up || m.key == Key::Down)) return chooseSuggestion(m.key == Key::Up ? -1 : 1);
  if (onClipboardKey(m, field, isAddress, 0)) return update();
  const std::string before = field.text();
  if (field.onKey(m)) {
    if (Chooser* const c = chooser(); c && field.text() != before) c->chosen.clear();
    if (isAddress && field.text() != before) setSuggestions();
    update();
  }
}

void Window::onInput(const TextInput& m) {
  if (questionFocus()) {
    // Only a prompt takes text; nothing of it goes to the page.
    if (activeTab()->question()->kind == QuestionKind::Prompt) {
      questionField_.insert(m.text);
      keepQuestionText();
    }
    return;
  }
  if (!isEditing()) {
    if (activeTab()) activeTab()->onInput(m);
    return;
  }
  focusedField().insert(m.text);
  if (Chooser* const c = chooser()) c->chosen.clear();
  if (!prompt_) setSuggestions();
  update();
}

void Window::readClipboard(std::shared_ptr<Tab> tab, uint32_t question) {
  if (!gpuChannel_) return;
  pastes_.push_back(Paste{std::move(tab), question, {}});
  gpuChannel_->send(ReadClipboard{});
}

bool Window::readClipboardThen(std::function<void(std::string)> then) {
  if (!gpuChannel_) return false;
  pastes_.push_back(Paste{nullptr, 0, std::move(then)});
  gpuChannel_->send(ReadClipboard{});
  return true;
}

void Window::on(ClipboardText m) {
  if (pastes_.empty()) return;
  const Paste paste = std::move(pastes_.front());
  pastes_.pop_front();
  if (paste.then) return paste.then(std::move(m.text));
  if (paste.question) {
    // Only into the prompt that asked for it, if it is still shown: never into a page.
    const Tab::Question* question = isQuestionShown() ? activeTab()->question() : nullptr;
    if (question && question->id == paste.question && question->kind == QuestionKind::Prompt) {
      questionField_.insert(m.text);
      keepQuestionText();
    }
  } else if (paste.tab) {
    if (paste.tab.get() == activeTab()) paste.tab->paste(std::move(m.text));
  } else if (isEditing()) {
    onInput(TextInput{std::move(m.text)});
  }
}

}  // namespace twb::browser
