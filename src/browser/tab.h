#pragma once

#include <chrono>
#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <variant>
#include <utility>
#include <vector>

#include "base/content.h"
#include "browser/address.h"
#include "browser/browser.h"
#include "browser/session.h"
#include "ipc/messages.h"
#include "ipc/network_messages.h"
#include "sandbox/process.h"

namespace twb::browser {

class Window;

// One tab: the pages that were shown in it, and the processes of the one that
// is now. Every document gets a renderer and a decoder of its own.
class Tab : public std::enable_shared_from_this<Tab> {
 public:
  Tab(Browser& browser, Window& window);
  // Ends its processes. The object may go only once nothing on the stack uses it.
  void close();

  // A form to send.
  // The body of a form, kept as Content: each request makes its own RequestBody of it.
  struct Post {
    Content body;
    std::string contentType;
  };
  struct Target {
    std::string url;
    std::string initiator;  // the page whose link this is
    url::ReferrerPolicy referrerPolicy = url::ReferrerPolicy::Default;
    ipc::CacheMode cacheMode = ipc::CacheMode::Normal;
    bool isTyped = false;
    bool isGuess = false;  // https was not typed, so offer http if it fails
    std::optional<size_t> entry;  // to go back to; otherwise the page becomes a new entry
    float scrollX = 0, scrollY = 0;
    // The page is a new one, in the place of what `entry` had.
    bool replaces = false;
    std::string state = {};  // what the page has said about the entry
    std::shared_ptr<Post> post = {};  // sent once; loading the page again does not
    bool mayDownload = true;
    bool isReload = false;   // the page is loaded again, as reload() asks
    bool isHistory = false;  // back or forward
    std::string resultingClient;  // the id of the document this navigation makes (see startNavigationFetch)
  };
  void open(Target target);
  // Takes what a user would type.
  void openTyped(const std::string& text);
  void reload(bool bypassCache = false);
  void stop();
  bool canGo(int offset) const;
  void go(int offset);  // back if negative

  // What the window shows while there is no page.
  struct Notice {
    std::string title, text;
    std::string button, buttonUrl;  // may be empty
  };
  const Notice* notice() const { return notice_ ? &*notice_ : nullptr; }
  uint32_t surface() const { return page_ ? page_->id : 0; }
  ipc::Cursor cursor() const { return page_ ? page_->cursor : ipc::Cursor::Default; }
  bool isLoading() const { return pending_ || nextPage_; }
  // Whether this is the tab the window shows.
  bool isShown() const;
  // For the address bar: of the page, or what the user wants to see instead.
  std::string shownUrl() const;
  std::string url() const { return entries_.empty() ? "" : entries_[index_].url; }
  std::string title() const;
  pid_t rendererPid() const { return page_ ? page_->process->pid() : 0; }

  void onInput(const ipc::PointerEvent& m);
  void onInput(const ipc::WheelEvent& m);
  void onInput(const ipc::KeyPressed& m);
  void onInput(const ipc::TextInput& m);
  void paste(std::string text);
  // The field in the page that the user is typing into, in device pixels.
  const std::optional<gfx::Rect>& textField() const;
  void onStorageChanged(const Browser::StorageChange& change);
  // From the page with this number, in any tab.
  void onBroadcast(uint32_t from, const std::string& origin, const std::string& name, const std::string& message);
  void onSiteDataCleared();
  void onResized();
  // There is a new GPU process.
  void onGpuReplaced();
  // Returns false if the page is not in this tab.
  bool onPageMisbehaved(uint32_t id, const std::string& reason);
  bool hasPage(uint32_t id) { return findPage(id) != nullptr; }
  // Sends to a page of this tab. False if the page is not here.
  bool sendTo(uint32_t id, ipc::BrowserToRenderer m);
  // How many messages wait for the page, or nothing if it is not here.
  std::optional<size_t> queuedFor(uint32_t id);
  Window& window() { return window_; }
  // The answers to AskForFiles, if the page is still there.
  void giveFile(uint32_t page, ipc::GiveFile m);
  void filesGiven(uint32_t page, uint32_t request, bool isCancelled);
  // Something that a frame of this page was to show, but is to be saved. Returns false if it may not be.
  bool onDownloadFound(uint32_t id, const ipc::NavigationReady& ready);

  // Asks the page whether it may be left. Calls `then(true)` at once if there is nothing to ask, and
  // `then(false)` only if the user has said to stay.
  void askToLeave(std::function<void(bool)> then);
  // Whether askToLeave would ask the page.
  bool mustAskToLeave() const;
  // Whether the user has ever done something in the page, so that the page may ask the user.
  bool isBeingUsed() const { return page_ && page_->lastInput.has_value(); }
  // Tells the page that it is over, and calls `then` once it has answered, or after a while. A question
  // of the page is answered no first, as it could not handle the page being told otherwise.
  void unload(std::function<void()> then);
  // Whether the user can see the tab.
  void setVisible(bool isVisible);
  // Whether a document of the page `id` at `url` may have service workers: the top page of the page must be one, as the
  // browser knows it, and the document must be on its site.
  bool mayHaveServiceWorkers(uint32_t id, const std::string& url);

  // A dialog that the page waits for. The tab shows the first of them.
  struct Question {
    uint32_t id = 0;  // of the browser's, unique; the request is the page's own
    uint32_t page = 0, request = 0;
    ipc::QuestionKind kind = ipc::QuestionKind::Alert;
    std::string text, initial;  // as the page said them, without control characters
    std::string typed;          // what the user has typed into a prompt, so that it is there when the tab is shown again
    std::string host;           // of its address, with the port unless it is the default
    bool canBlock = false;      // whether "Block more" is offered
  };
  const Question* question() const { return questions_.empty() ? nullptr : &questions_.front(); }
  // Answers the first question. `text` is for a prompt.
  void answerQuestion(bool isAccepted, const std::string& text, bool blockMore);
  // Keeps what the user has typed into the first question.
  void setQuestionText(const std::string& text) {
    if (!questions_.empty()) questions_.front().typed = text;
  }

 private:
  using Clock = std::chrono::steady_clock;
  struct Entry {
    std::string url;
    std::string title;
    float scrollX = 0, scrollY = 0;
    uint32_t page = 0;  // whose document this is a part of
    std::string state = {};
  };
  struct Page {
    uint32_t id = 0;  // of its surface, and as a client of the network process
    Target target;    // `url` is where redirects have led
    int32_t status = 0;
    std::string title;
    ipc::Cursor cursor = ipc::Cursor::Default;
    size_t fontRequests = 0;
    float scrollX = 0, scrollY = 0;
    // When the user last did something in the page, and whether a tab has been
    // opened for that, or an address been remembered.
    std::optional<Clock::time_point> lastInput;
    bool mayOpenTab = false, mayAddVisit = false;
    int downloadsLeft = 1;  // until the user does something again
    bool isUsed() const { return lastInput && Clock::now() - *lastInput < std::chrono::seconds(5); }  // lately
    bool isUnloaded = false;       // it has been told that it is over
    bool blocksQuestions = false;  // the user has chosen "Block more"
    int questionsSinceUse = 0;     // until the user does something in the page
    bool hasScripts = false;
    std::string origin;
    std::shared_ptr<StorageArea> localStorage = {};  // once it has asked for it
    bool missesChanges = false;  // of that, until it asks again
    std::optional<gfx::Rect> textField;
    uint32_t historyLength = 1;  // as it knows
    // What it did to the history before it was in the window: it has no entry
    // of its own until then.
    std::vector<std::variant<ipc::WentToPart, ipc::GoInHistory>> historyChanges;
    bool isInternal() const { return target.url.starts_with("twb:"); }
    std::unique_ptr<sandbox::Process> process;
    std::unique_ptr<sandbox::Process> decoder;
    std::unique_ptr<ipc::Channel<ipc::RendererToBrowser, ipc::BrowserToRenderer>> channel;
    // For the browser's own pages, this process stands in for the network.
    std::unique_ptr<ipc::Channel<ipc::RendererToNetwork, ipc::NetworkToRenderer>> source;
  };
  struct Pending {
    ipc::NavigationId id = 0;
    Target target;
    std::optional<ipc::NavigationReady> ready;  // waits for the window to have a size
  };
  // A navigation or a close that waits for the page to say whether it may be left.
  struct Leave {
    uint32_t page = 0, request = 0;
    std::function<void(bool)> then;
    bool isByPage = false;    // the page itself asked for the navigation, rather than the user
    bool userStayed = false;  // the user has answered a question to leave with Stay
    Clock::time_point deadline;
    std::optional<Clock::time_point> shownSince;  // while a question to leave is shown, no time runs
  };
  struct Unloading {
    uint32_t page = 0;
    std::function<void()> then;
  };

  void startOpen(Target target);
  // Asks the service workers for the navigation first. False: the network loads it, and nothing was asked.
  bool askServiceWorker();
  // Navigates by the network, with the answer of a worker if there is one. Sets the id of the pending navigation.
  // Starts loading pending_ by the network, with the head of a worker's answer if there is one. 0 if it cannot start.
  ipc::NavigationId navigate(std::vector<ipc::Bytes> answer);
  // Whether the scripts of pages run: the answers of the service workers are asked only then.
  bool runsScripts() const;
  // What the worker answers for the navigation of this generation.
  void onWorkerAnswer(unsigned generation, ServiceFetches::ToAsker message);
  void openInternal(Target target);
  void onReady(ipc::NavigationReady m);
  void finishReady(const ipc::NavigationReady& ready);
  void onFailed(ipc::NavigationFailed m);
  void onDownload(ipc::NavigationReady m);
  void createPage(Target target, int32_t status, std::optional<std::string> html);
  // Makes the target the current entry.
  void commit(const Target& target, const std::string& title, uint32_t page);
  void fail(const Target& target, Notice notice);
  // Shows the notice once the page has been unloaded; `event` is reported then, if not empty.
  void failAfterUnload(Target target, Notice notice, std::string event);
  // Calls `then` once the page has been unloaded, unless the tab has been stopped, opened or closed since.
  void afterUnload(std::function<void(Tab&)> then);
  void cancelPending();
  Page* findPage(uint32_t id);
  void onPageGone(uint32_t id, const std::string& reason);
  void runAction(const InternalUrl& url);

  void armLeave(uint32_t request, Clock::duration wait);
  void checkLeave(uint32_t request);
  void finishLeave(uint32_t request, bool isAllowed);
  void cancelLeave();  // as if the user had said yes
  void finishUnload(uint32_t page);
  // Drops the questions of a page that is gone, and finishes a leave that waits for it.
  void dropQuestions(uint32_t page);
  bool hasQuestion(uint32_t page) const;  // not counting those about the clipboard
  // Answers the clipboard questions of the page no, so that the page can be asked something else.
  void dropClipboardQuestions(uint32_t page);
  // Whether a question to leave of the user is waiting for this page: its own navigations wait too.
  bool isLeftToUser(const Page& page) const;

  void on(Page& page, ipc::AskUser m);
  void on(Page& page, ipc::AskClipboard m);
  // The text that the user has let the page read, if the page is still there; false otherwise.
  void clipboardGiven(uint32_t id, uint32_t request, std::string text);
  void on(Page& page, ipc::ConnectWorker m);
  void on(Page& page, ipc::SendToPort m);
  void on(Page& page, ipc::ClosePort m);
  void on(Page& page, ipc::WorkerGone m);
  // Service workers: the calls of the documents of the page.
  template <ipc::ServiceWorkerRequest T> void on(Page& page, T&& m) { onServiceRequest(page, ipc::RendererToBrowser(std::forward<T>(m))); }
  // The Cache API: the calls of the documents of the page.
  template <ipc::CacheRequest T> void on(Page& page, T&& m) { onCacheRequest(page, ipc::RendererToBrowser(std::forward<T>(m))); }
  void onCacheRequest(Page& page, ipc::RendererToBrowser m);
  template <ipc::ServiceFetchRequest T> void on(Page& page, T&& m) { onFetchRequest(page, ipc::RendererToBrowser(std::forward<T>(m))); }
  void onFetchRequest(Page& page, ipc::RendererToBrowser m);
  void onServiceRequest(Page& page, ipc::RendererToBrowser m);
  // The page is gone, or about to be replaced: its documents leave the service workers, too.
  void leftPage(uint32_t id);
  void on(Page& page, ipc::MayLeave m);
  void on(Page& page, ipc::Unloaded);
  void on(Page& page, ipc::Painted m);
  void on(Page& page, ipc::Loaded m);
  void on(Page& page, ipc::TitleChanged m);
  void on(Page& page, ipc::FollowLink m);
  void on(Page& page, ipc::WentToPart m);
  void on(Page& page, ipc::SetCursor m);
  void on(Page& page, ipc::RequestFont m);
  void on(Page& page, ipc::SetTextInput m);
  void on(Page& page, ipc::SetClipboard m);
  void on(Page& page, ipc::GoInHistory m);
  void on(Page& page, ipc::ConsoleMessage m);
  void on(Page& page, ipc::SaveBytes m);
  void on(Page& page, ipc::AskForFiles m);
  void on(Page& page, ipc::GetStorage m);
  void on(Page& page, ipc::ChangeStorage m);
  void on(Page& page, ipc::Broadcast m);
  void on(Page& page, ipc::SyncStorage) { page.channel->send(ipc::StorageSynced{}); }

  void onUsed();  // by the user
  bool mayDownload(Page& page);  // counts it
  // A page that nobody is using must not keep the user from leaving it.
  bool mayNavigate(const Page& page) const;
  StorageArea& areaFor(Page& page, bool isSession);
  void sendChange(Page& page, bool isSession, const Browser::StorageChange& change);

  Browser& browser_;
  Window& window_;
  std::vector<Entry> entries_;
  size_t index_ = 0;
  std::optional<Pending> pending_;
  std::unique_ptr<Page> page_;      // in the window
  std::unique_ptr<Page> nextPage_;  // replaces it once there is something to see
  std::optional<Notice> notice_;
  std::map<std::string, StorageArea> sessionStorage_;  // by origin
  std::optional<Leave> leave_;
  std::optional<Unloading> unloading_;
  std::vector<Question> questions_;  // the first is shown
  // Counts what has been cancelled, so that what waits for a page does not go on after that.
  unsigned generation_ = 0;
  // The number of the navigation's fetch asker in the service workers, while the worker may answer it; else zero.
  uint32_t navigationFetch_ = 0;
  // Set while a navigation of a page is handled, so that its question to leave is marked as the page's.
  bool handlingPage_ = false;
};

}  // namespace twb::browser
