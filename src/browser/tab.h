#pragma once

#include <chrono>
#include <cstdint>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <variant>
#include <vector>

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
  struct Post {
    ipc::RequestBody body;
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
  Window& window() { return window_; }
  // The answers to AskForFiles, if the page is still there.
  void giveFile(uint32_t page, ipc::GiveFile m);
  void filesGiven(uint32_t page, uint32_t request, bool isCancelled);
  // Something that a frame of this page was to show, but is to be saved. Returns false if it may not be.
  bool onDownloadFound(uint32_t id, const ipc::NavigationReady& ready);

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
    bool isUsed() const { return lastInput && Clock::now() - *lastInput < std::chrono::seconds(5); }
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

  void openInternal(Target target);
  void onReady(ipc::NavigationReady m);
  void onFailed(ipc::NavigationFailed m);
  void onDownload(ipc::NavigationReady m);
  void createPage(Target target, int32_t status, std::optional<std::string> html);
  // Makes the target the current entry.
  void commit(const Target& target, const std::string& title, uint32_t page);
  void fail(const Target& target, Notice notice);
  void cancelPending();
  Page* findPage(uint32_t id);
  void onPageGone(uint32_t id, const std::string& reason);
  void runAction(const InternalUrl& url);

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
};

}  // namespace twb::browser
