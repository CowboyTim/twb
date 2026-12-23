// twb: the browser.

#include <sys/epoll.h>
#include <unistd.h>

#include <iostream>
#include <sstream>
#include <string_view>

#include "base/log.h"
#include "browser/browser.h"

namespace {

using namespace twb;

int usage(int code) {
  std::cerr << "usage: twb [OPTIONS]\n"
               "  --headless               no window; read commands from standard input\n"
               "  --allow-partial-sandbox  run even if the system denies namespaces\n"
               "  --no-sandbox             no protection at all; for debugging only\n"
               "\n"
               "Headless commands: screenshot FILE | reload | resize W H | renderer-pid | quit\n";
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
    uint32_t w = 0, h = 0;
    in >> command;
    if (command == "quit") {
      loop_.quit();
    } else if (command == "reload") {
      browser_.reload();
    } else if (command == "renderer-pid") {
      std::cout << "pid " << browser_.rendererPid() << std::endl;
    } else if (command == "screenshot" && std::getline(in >> std::ws, path)) {
      browser_.takeScreenshot(path);
    } else if (command == "resize" && in >> w >> h && w > 0 && h > 0 && w <= 16384 && h <= 16384) {
      browser_.resizeHeadless(w, h);
    } else {
      std::cout << "unknown command: " << line << std::endl;
    }
  }

  EventLoop& loop_;
  browser::Browser& browser_;
  std::string pending_;
};

}  // namespace

int main(int argc, char** argv) {
  browser::Options options;
  for (int i = 1; i < argc; ++i) {
    const std::string_view arg = argv[i];
    if (arg == "--headless") {
      options.headless = true;
    } else if (arg == "--allow-partial-sandbox") {
      options.sandbox = sandbox::Strictness::Partial;
    } else if (arg == "--no-sandbox") {
      options.sandbox = sandbox::Strictness::Off;
      std::cerr << "warning: running without a sandbox\n";
    } else {
      return usage(arg == "--help" ? 0 : 2);
    }
  }
  EventLoop loop;
  browser::Browser browser(loop, options);
  if (!browser.start()) return 1;
  std::unique_ptr<CommandReader> commands;
  if (options.headless) commands = std::make_unique<CommandReader>(loop, browser);
  loop.run();
  return browser.exitCode();
}
