// twb: the browser.

#include <sys/epoll.h>
#include <unistd.h>

#include <filesystem>
#include <iostream>
#include <optional>
#include <sstream>
#include <string_view>

#include "base/log.h"
#include "browser/browser.h"
#include "browser/window.h"

namespace {

using namespace twb;

int usage(int code) {
  (code == 0 ? std::cout : std::cerr)
      << "usage: twb [OPTIONS] [ADDRESS]\n"
         "  --incognito              start with an incognito window\n"
         "  --profile DIR            keep everything in this directory, also the cache\n"
         "  --downloads DIR          save files there. With --headless, nothing is saved without this\n"
         "  --no-javascript          do not run the scripts of web pages, whatever the settings say\n"
         "  --headless               no window; read commands from standard input.\n"
         "                           Keeps nothing unless there is a --profile\n"
         "  --desktop                use the file chooser of the desktop, also with --headless\n"
         "  --allow-partial-sandbox  run even if the system denies namespaces\n"
         "  --no-sandbox             no protection at all; for debugging only\n"
         "\n"
         "Headless commands: go ADDRESS | reload | click X Y [BUTTON] | move X Y | wheel X Y DX DY |\n"
         "  key [ctrl+][shift+][alt+]NAME | text WORDS | resize W H | screenshot FILE |\n"
         "  renderer-pid | state | window N | quit\n";
  return code;
}

// Reads commands line by line, for tests and scripts.
class CommandReader {
 public:
  CommandReader(EventLoop& loop, browser::Browser& browser) : loop_(loop), browser_(browser) {
    browser_.onEvent = [](const std::string& event) { std::cout << event << std::endl; };
    loop_.watch(STDIN_FILENO, EPOLLIN, [this](uint32_t) { read(); });
  }

 private:
  void read() {
    char buffer[4096];
    const ssize_t n = ::read(STDIN_FILENO, buffer, sizeof buffer);
    if (n <= 0) {
      loop_.unwatch(STDIN_FILENO);
      return loop_.quit();
    }
    pending_.append(buffer, static_cast<size_t>(n));
    for (size_t end; (end = pending_.find('\n')) != std::string::npos;) {
      run(pending_.substr(0, end));
      pending_.erase(0, end + 1);
    }
  }

  void run(const std::string& line) {
    std::istringstream in(line);
    std::string command, path;
    browser::Window* const window = browser_.windows().empty() ? nullptr : &current();
    uint32_t w = 0, h = 0;
    float x = 0, y = 0, dx = 0, dy = 0;
    in >> command;
    if (!window) {
      loop_.quit();
    } else if (command == "quit") {
      browser_.closeAllWindows(0);  // asks the pages first, as Ctrl+Q does
    } else if (command == "reload") {
      window->activeTab()->reload();
    } else if (command == "go" && std::getline(in >> std::ws, path)) {
      window->openTyped(path);
    } else if (command == "move" && in >> x >> y) {
      window->onInput(ipc::PointerEvent{ipc::PointerAction::Move, ipc::PointerButton::None, x, y});
    } else if (command == "click" && in >> x >> y) {
      in >> path;
      const auto button = path == "middle" ? ipc::PointerButton::Middle : ipc::PointerButton::Left;
      for (uint8_t i = 1; i <= (path == "double" ? 2 : 1); ++i) {
        // Any of them may close the window.
        for (const auto action : {ipc::PointerAction::Press, ipc::PointerAction::Release}) {
          if (browser_.windows().empty()) break;
          ipc::PointerEvent e{action, button, x, y};
          e.clicks = i;
          current().onInput(e);
        }
      }
    } else if (command == "wheel" && in >> x >> y >> dx >> dy) {
      window->onInput(ipc::WheelEvent{x, y, dx, dy});
    } else if (command == "key" && in >> path && keyNamed(path)) {
      auto key = *keyNamed(path);
      window->onInput(key);
      key.isUp = true;
      if (!browser_.windows().empty()) current().onInput(key);
    } else if (command == "text" && std::getline(in >> std::ws, path)) {
      window->onInput(ipc::TextInput{path});
    } else if (command == "renderer-pid") {
      std::cout << "pid " << window->activeTab()->rendererPid() << std::endl;
    } else if (command == "state") {
      std::cout << "state [";
      for (const auto& each : browser_.windows()) {
        std::cout << (each == browser_.windows().front() ? "" : ", ") << each->describe();
      }
      std::cout << "]" << std::endl;
    } else if (command == "window" && in >> w && w < browser_.windows().size()) {
      window_ = browser_.windows()[w];
    } else if (command == "screenshot" && std::getline(in >> std::ws, path)) {
      window->takeScreenshot(path);
    } else if (command == "resize" && in >> w >> h && w > 0 && h > 0 && w <= 16384 && h <= 16384) {
      window->resizeHeadless(w, h);
    } else {
      std::cout << "unknown command: " << line << std::endl;
    }
  }

  // The one chosen with "window", or else the newest.
  browser::Window& current() {
    if (const auto w = window_.lock()) {
      for (const auto& open : browser_.windows()) {
        if (open == w) return *w;
      }
    }
    return *browser_.windows().back();
  }

  static std::optional<ipc::KeyPressed> keyNamed(std::string_view name) {
    using ipc::Key;
    ipc::KeyPressed out;
    const auto has = [&](std::string_view prefix) {
      if (!name.starts_with(prefix)) return false;
      name.remove_prefix(prefix.size());
      return true;
    };
    out.ctrl = has("ctrl+");
    out.shift = has("shift+");
    out.alt = has("alt+");
    if (name.size() == 1) {
      out.character = static_cast<uint8_t>(name[0]);
      return out;
    }
    constexpr std::pair<std::string_view, Key> kKeys[] = {
        {"up", Key::Up},         {"down", Key::Down},           {"left", Key::Left},     {"right", Key::Right},
        {"pageup", Key::PageUp}, {"pagedown", Key::PageDown},   {"home", Key::Home},     {"end", Key::End},
        {"space", Key::Space},   {"enter", Key::Enter},         {"escape", Key::Escape}, {"tab", Key::Tab},
        {"delete", Key::Delete}, {"backspace", Key::Backspace}, {"f5", Key::F5},         {"f6", Key::F6}};
    for (const auto& [n, key] : kKeys) {
      if (n == name) return out.key = key, out;
    }
    return std::nullopt;
  }

  EventLoop& loop_;
  browser::Browser& browser_;
  std::string pending_;
  std::weak_ptr<browser::Window> window_;
};

}  // namespace

int main(int argc, char** argv) {
  browser::Options options;
  std::optional<std::string> profile;
  for (int i = 1; i < argc; ++i) {
    const std::string_view arg = argv[i];
    if (arg == "--headless") {
      options.headless = true;
    } else if (arg == "--desktop") {
      options.usesDesktop = true;
    } else if (arg == "--incognito") {
      options.incognito = true;
    } else if (arg == "--no-javascript") {
      options.javascript = false;
    } else if (arg == "--profile" && i + 1 < argc && argv[i + 1][0] != '\0') {
      profile = std::filesystem::absolute(argv[++i]).lexically_normal().string();
    } else if (arg == "--downloads" && i + 1 < argc && argv[i + 1][0] != '\0') {
      options.downloadDirectory = std::filesystem::absolute(argv[++i]).lexically_normal().string();
    } else if (arg == "--allow-partial-sandbox") {
      options.sandbox = sandbox::Strictness::Partial;
    } else if (arg == "--no-sandbox") {
      options.sandbox = sandbox::Strictness::Off;
      std::cerr << "warning: running without a sandbox\n";
    } else if (!arg.starts_with('-') && options.url.empty()) {
      options.url = arg;
    } else {
      return usage(arg == "--help" ? 0 : 2);
    }
  }
  if (profile) {
    options.profileDirectory = *profile;
    options.cacheDirectory = *profile + "/cache";
  } else if (!options.headless) {
    options.profileDirectory = browser::Profile::defaultDirectory();
    options.cacheDirectory = browser::Profile::defaultCacheDirectory();
    if (options.profileDirectory.empty() || options.cacheDirectory.empty()) {
      std::cerr << "twb: there is no home directory for the profile; use --profile DIR\n";
      return 1;
    }
  }
  if (options.downloadDirectory.empty() && !options.headless) options.downloadDirectory = browser::defaultDownloadDirectory();
  if (!options.downloadDirectory.empty()) {
    std::error_code error;
    std::filesystem::create_directory(options.downloadDirectory, error);
  }
  EventLoop loop;
  browser::Browser browser(loop, options);
  if (!browser.start()) return 1;
  std::unique_ptr<CommandReader> commands;
  if (options.headless) commands = std::make_unique<CommandReader>(loop, browser);
  loop.run();
  return browser.exitCode();
}
