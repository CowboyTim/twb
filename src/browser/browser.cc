#include "browser/browser.h"

#include <algorithm>
#include <climits>

#include <unistd.h>

#include "base/log.h"
#include "browser/network.h"
#include "browser/window.h"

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

Browser::Browser(EventLoop& loop, Options options) : loop_(loop), options_(std::move(options)) {}
Browser::~Browser() = default;

std::unique_ptr<sandbox::Process> Browser::launch(const char* name, Isolation isolation,
                                                  std::vector<std::string> args, UniqueFd channel,
                                                  sandbox::Process::ExitHandler onExit) {
  sandbox::LaunchOptions o;
  o.path = siblingPath(name);
  o.isolate = isolation == Isolation::Full;
  o.strictness = options_.sandbox;
  o.args = std::move(args);
  if (options_.sandbox == sandbox::Strictness::Off) o.args.push_back("--no-sandbox");
  o.environment = {"TWB_LOG", "ASAN_OPTIONS", "UBSAN_OPTIONS"};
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
  fonts_ = std::make_unique<UiFonts>(fontMatcher_);
  network_ = std::make_shared<Network>(*this, profile_->networkDirectory(), profile_->cacheDirectory());
  openWindow(options_.incognito, options_.url);
  return exitCode_ == 0;
}

void Browser::quit(int code) {
  exitCode_ = code;
  loop_.quit();
}

void Browser::openWindow(bool incognito, const std::string& typedAddress) {
  std::shared_ptr<Network> network = network_;
  if (incognito && !(network = incognitoNetwork_.lock())) {
    network = std::make_shared<Network>(*this, "", "");
    incognitoNetwork_ = network;
  }
  windows_.push_back(std::make_shared<Window>(*this, std::move(network), incognito));
  windows_.back()->open(typedAddress);
}

void Browser::onWindowClosed(Window& window, int code) {
  const auto it = std::find_if(windows_.begin(), windows_.end(), [&](const auto& w) { return w.get() == &window; });
  if (it == windows_.end()) return;
  loop_.post([keep = *it] {});  // the caller may be one of its methods
  windows_.erase(it);
  if (windows_.empty()) quit(code);
}

std::vector<std::shared_ptr<Network>> Browser::networks() const {
  std::vector<std::shared_ptr<Network>> out{network_};
  if (auto incognito = incognitoNetwork_.lock()) out.push_back(std::move(incognito));
  return out;
}

void Browser::onSettingsChanged() {
  for (const auto& n : networks()) n->applySettings();
  onBookmarksChanged();
}

void Browser::onBookmarksChanged() {
  for (const auto& w : std::vector(windows_)) w->onBookmarksBarChanged();
}

void Browser::clearNetworkData(bool cookies, bool cache) {
  for (const auto& n : networks()) n->clear(cookies, cache);
}

void Browser::onPageMisbehaved(uint32_t page, const std::string& reason) {
  for (const auto& w : windows_) {
    if (w->onPageMisbehaved(page, reason)) return;
  }
}

}  // namespace twb::browser
