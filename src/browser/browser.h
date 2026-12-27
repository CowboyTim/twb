#pragma once

#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <vector>

#include "base/event_loop.h"
#include "browser/downloads.h"
#include "browser/uploads.h"
#include "browser/files.h"
#include "browser/profile.h"
#include "browser/ui_text.h"
#include "gfx/font_matcher.h"
#include "sandbox/process.h"

namespace twb::browser {

struct Session;
class Window;

struct Options {
  bool headless = false;
  bool usesDesktop = false;  // also without windows
  sandbox::Strictness sandbox = sandbox::Strictness::Full;
  std::string url;  // to open at the start; may be empty
  bool incognito = false;
  bool javascript = true;  // in web pages, unless the settings say no
  std::string profileDirectory, cacheDirectory;  // empty: keep everything in memory
  std::string downloadDirectory;                 // empty: nothing can be saved
};

// The trusted process: starts the others, tells them what to do, and decides
// what the windows show.
class Browser {
 public:
  Browser(EventLoop& loop, Options options);
  ~Browser();

  // Returns false if a process could not be started, or the profile not be used.
  bool start();
  void quit(int code);
  int exitCode() const { return exitCode_; }

  void openWindow(bool incognito, const std::string& typedAddress = "");
  // Closes a window, or all of them, once their tabs have been asked whether they may be left, one after the
  // other: a Stay keeps them open. A second request while they are being asked closes them without asking.
  void closeWindow(Window& window, int code);
  void closeAllWindows(int code);
  // Without its last window, the browser ends.
  void onWindowClosed(Window& window, int code);
  const std::vector<std::shared_ptr<Window>>& windows() const { return windows_; }

  // ---- For windows and tabs ----

  EventLoop& loop() { return loop_; }
  const Options& options() const { return options_; }
  Profile& profile() { return *profile_; }
  gfx::FontMatcher& fontMatcher() { return fontMatcher_; }
  UiFonts& fonts() { return *fonts_; }
  // For pages, surfaces and navigations: unique in this browser, and never 0.
  uint32_t newId() { return ++lastId_; }

  enum class Isolation { Full, Network, Gpu, Files };
  std::unique_ptr<sandbox::Process> launch(const char* name, Isolation isolation, std::vector<std::string> args,
                                           UniqueFd channel, sandbox::Process::ExitHandler onExit);

  void onSettingsChanged();
  void onBookmarksChanged();
  Downloads& downloads() { return downloads_; }
  Uploads& uploads() { return uploads_; }
  void onDownloadsChanged();
  // By a frame of this page. Returns false if it is not to be saved.
  bool onDownloadFound(uint32_t page, const ipc::NavigationReady& ready);
  // What sites have kept, or the cache.
  void clearSiteData();
  void clearCache();
  // A page has changed localStorage, or nobody in particular if it is 0. Tells
  // all pages of that origin in the session.
  struct StorageChange {
    std::string origin;
    uint32_t page = 0;
    std::string url;
    std::optional<std::string> key, oldValue, value;
    uint64_t version = 0;
  };
  void onStorageChanged(const Session& session, const StorageChange& change);
  void onBroadcast(const Session& session, uint32_t page, const std::string& origin, const std::string& name, const std::string& message);
  void onPageMisbehaved(uint32_t page, const std::string& reason);

  // Progress for headless callers: "ready", "painted 800x600", "loaded URL", "title T",
  // "failed URL: why", "crashed", "saved FILE", "console LEVEL TEXT",
  // "download NAME", "downloaded NAME", "download-failed NAME: why", "download-cancelled NAME",
  // "chooser" once the browser's own chooser for files is there.
  std::function<void(const std::string&)> onEvent = [](const std::string&) {};

 private:
  std::vector<std::shared_ptr<Session>> sessions() const;
  // Gives up all files of the user but the profile and the fonts.
  bool enterSandbox();
  struct Closing;
  void closeWindows(std::vector<std::shared_ptr<Window>> windows, int code);
  void askTabs(const std::shared_ptr<Closing>& closing);
  void finishClosing();

  EventLoop& loop_;
  const Options options_;
  int exitCode_ = 0;
  uint32_t lastId_ = 0;
  gfx::FontMatcher fontMatcher_;
  std::unique_ptr<UiFonts> fonts_;
  std::unique_ptr<Profile> profile_;
  Files files_;
  Downloads downloads_;
  Uploads uploads_;
  std::shared_ptr<Session> session_;
  // Belongs to the incognito windows, and goes with the last of them.
  std::weak_ptr<Session> incognitoSession_;
  std::vector<std::shared_ptr<Window>> windows_;
  // The windows that are being closed, while their tabs are asked.
  std::shared_ptr<Closing> closing_;
};

}  // namespace twb::browser
