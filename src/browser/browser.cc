#include "browser/browser.h"

#include <algorithm>
#include <climits>
#include <filesystem>
#include <system_error>

#include <unistd.h>

#include "base/log.h"
#include "browser/display.h"
#include "browser/session.h"
#include "browser/window.h"
#include "sandbox/sandbox.h"

namespace twb::browser {
namespace {

// The other executables are installed next to this one.
std::string siblingPath(const char* name) {
  char path[PATH_MAX];
  const ssize_t n = ::readlink("/proc/self/exe", path, sizeof path);
  TWB_CHECK(n > 0 && n < PATH_MAX);
  const std::string self(path, static_cast<size_t>(n));
  return self.substr(0, self.rfind('/') + 1) + name;
}

}  // namespace

Browser::Browser(EventLoop& loop, Options options)
    : loop_(loop),
      options_(std::move(options)),
      files_(*this, {[this](ipc::DownloadCreated m) { downloads_.on(std::move(m)); }, [this](const ipc::DownloadFinished& m) { downloads_.on(m); },
                     [this](const ipc::DownloadFailed& m) { downloads_.on(m); }, [this](ipc::DirectoryListed m) { uploads_.on(std::move(m)); },
                     [this](ipc::FileChosen m) { uploads_.on(std::move(m)); }, [this](const ipc::ChoiceEnded& m) { uploads_.on(m); },
                     [this] {
                       downloads_.onFilesGone();
                       uploads_.onFilesGone();
                     }}),
      downloads_(*this, files_),
      uploads_(*this, files_) {}
Browser::~Browser() = default;

std::unique_ptr<sandbox::Process> Browser::launch(const char* name, Isolation isolation,
                                                  std::vector<std::string> args, UniqueFd channel,
                                                  sandbox::Process::ExitHandler onExit) {
  sandbox::LaunchOptions o;
  o.path = siblingPath(name);
  // That one has to stay as it is, for the user's desktop to know it.
  o.isolate = isolation != Isolation::Files;
  o.keepNetwork = isolation == Isolation::Network;
  o.keepIpc = isolation == Isolation::Gpu;
  o.strictness = options_.sandbox;
  o.args = std::move(args);
  if (options_.sandbox == sandbox::Strictness::Off) o.args.push_back("--no-sandbox");
  o.environment = {"TWB_LOG", "ASAN_OPTIONS", "UBSAN_OPTIONS", "TZ"};
  if (isolation == Isolation::Files) o.environment.insert(o.environment.end(), {"HOME", "DBUS_SESSION_BUS_ADDRESS", "XDG_RUNTIME_DIR", "LANG", "LC_ALL"});
  if (isolation == Isolation::Gpu) {
    // What the display server and Vulkan drivers look at.
    if (options_.headless) o.args.push_back("--headless");
    for (const char* v : {"DISPLAY", "WAYLAND_DISPLAY", "XDG_RUNTIME_DIR", "XDG_SESSION_TYPE",
                          "XDG_CURRENT_DESKTOP", "XAUTHORITY", "HOME", "LANG", "LC_ALL",
                          "XCURSOR_THEME", "XCURSOR_SIZE", "SDL_VIDEO_DRIVER",
                          "TWB_VULKAN_VALIDATION", "VK_ICD_FILENAMES", "VK_DRIVER_FILES"}) {
      o.environment.push_back(v);
    }
  }
  return sandbox::Process::launch(loop_, o, std::move(channel), std::move(onExit));
}

bool Browser::start() {
  profile_ = Profile::open(options_.profileDirectory, options_.cacheDirectory);
  if (!profile_) {
    exitCode_ = 1;
    return false;
  }
  if (options_.headless) {
    useNoDisplay();
  } else {
    useDisplay(chooseDisplay());
  }
  if (!files_.start(options_.downloadDirectory)) {
    exitCode_ = 1;
    return false;
  }
  if (options_.sandbox != sandbox::Strictness::Off && !enterSandbox()) {
    exitCode_ = 1;
    return false;
  }
  fonts_ = std::make_unique<UiFonts>(fontMatcher_);
  session_ = std::make_shared<Session>(*this, profile_->networkDirectory(), profile_->cacheDirectory(),
                                       profile_->storageDirectory());
  openWindow(options_.incognito, options_.url);
  return exitCode_ == 0;
}

bool Browser::enterSandbox() {
  std::vector<std::string> writable;
  for (const std::string& d : {options_.profileDirectory, options_.cacheDirectory}) {
    if (!d.empty()) writable.push_back(d);
  }
  if (options_.headless) {
    // For screenshots.
    std::error_code error;
    for (const auto& d : {std::filesystem::current_path(error), std::filesystem::temp_directory_path(error)}) {
      if (!d.empty()) writable.push_back(d.string());
    }
  }
  return sandbox::enter(sandbox::Policy::Browser, fontMatcher_.directories(), writable, options_.sandbox);
}

void Browser::quit(int code) {
  exitCode_ = code;
  loop_.quit();
}

void Browser::openWindow(bool incognito, const std::string& typedAddress) {
  std::shared_ptr<Session> session = session_;
  if (incognito && !(session = incognitoSession_.lock())) {
    session = std::make_shared<Session>(*this, "", "", "");
    incognitoSession_ = session;
  }
  windows_.push_back(std::make_shared<Window>(*this, std::move(session), incognito));
  windows_.back()->open(typedAddress);
}

void Browser::onWindowClosed(Window& window, int code) {
  const auto it = std::find_if(windows_.begin(), windows_.end(), [&](const auto& w) { return w.get() == &window; });
  if (it == windows_.end()) return;
  loop_.post([keep = *it] {});  // the caller may be one of its methods
  windows_.erase(it);
  if (std::none_of(windows_.begin(), windows_.end(), [](const auto& w) { return w->isIncognito(); })) downloads_.onIncognitoEnded();
  if (windows_.empty()) quit(code);
}

std::vector<std::shared_ptr<Session>> Browser::sessions() const {
  std::vector<std::shared_ptr<Session>> out{session_};
  if (auto incognito = incognitoSession_.lock()) out.push_back(std::move(incognito));
  return out;
}

void Browser::onSettingsChanged() {
  for (const auto& s : sessions()) s->network.applySettings();
  onBookmarksChanged();
}

void Browser::onBookmarksChanged() {
  for (const auto& w : std::vector(windows_)) w->onBookmarksBarChanged();
}

void Browser::onDownloadsChanged() {
  for (const auto& w : windows_) w->update();
}

bool Browser::onDownloadFound(uint32_t page, const ipc::NavigationReady& ready) {
  return std::any_of(windows_.begin(), windows_.end(), [&](const auto& w) { return w->onDownloadFound(page, ready); });
}

void Browser::clearSiteData() {
  for (const auto& s : sessions()) {
    s->network.clear(true, false);
    s->storage.clear();
  }
  for (const auto& w : windows_) {
    for (const auto& t : w->tabs()) t->onSiteDataCleared();
  }
}

void Browser::clearCache() {
  for (const auto& s : sessions()) s->network.clear(false, true);
}

void Browser::onStorageChanged(const Session& session, const StorageChange& change) {
  for (const auto& w : windows_) {
    if (&w->session() != &session) continue;
    for (const auto& t : w->tabs()) t->onStorageChanged(change);
  }
}

void Browser::onBroadcast(const Session& session, uint32_t page, const std::string& origin, const std::string& name, const std::string& message) {
  for (const auto& w : windows_) {
    if (&w->session() != &session) continue;
    for (const auto& t : w->tabs()) t->onBroadcast(page, origin, name, message);
  }
}

void Browser::onPageMisbehaved(uint32_t page, const std::string& reason) {
  for (const auto& w : windows_) {
    if (w->onPageMisbehaved(page, reason)) return;
  }
}

}  // namespace twb::browser
