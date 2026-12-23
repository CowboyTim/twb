#pragma once

#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <vector>

#include "base/event_loop.h"
#include "gfx/canvas.h"
#include "gfx/font_matcher.h"
#include "ipc/messages.h"
#include "ipc/network_messages.h"
#include "sandbox/process.h"

namespace twb::browser {

struct Options {
  bool headless = false;
  sandbox::Strictness sandbox = sandbox::Strictness::Full;
  std::string url;  // to open at the start; may be empty
};

// The trusted process: starts the others, tells them what to do, and decides
// what the window shows. One window with one page for now.
class Browser {
 public:
  Browser(EventLoop& loop, Options options);

  // Returns false if a process could not be started.
  bool start();
  int exitCode() const { return exitCode_; }

  // Takes what a user would type: the scheme may be missing.
  void navigate(const std::string& address);
  void reload();
  // Passes input on to the page, unless it is for the browser itself.
  void onInput(const ipc::PointerEvent& m);
  void onInput(const ipc::WheelEvent& m);
  void onInput(const ipc::KeyPressed& m);
  void takeScreenshot(std::string path);  // PNG
  void resizeHeadless(uint32_t width, uint32_t height);
  pid_t rendererPid() const { return page_ ? page_->process->pid() : 0; }

  // Progress for headless callers: "ready", "painted 800x600", "loaded URL", "title T",
  // "failed URL: why", "crashed", "saved FILE".
  std::function<void(const std::string&)> onEvent = [](const std::string&) {};

 private:
  // A page and the processes that belong to it.
  struct Page {
    uint32_t id = 0;  // of its surface, and as a client of the network process
    std::string url;
    std::string title;
    ipc::Cursor cursor = ipc::Cursor::Default;
    size_t fontRequests = 0;
    std::unique_ptr<sandbox::Process> process;
    std::unique_ptr<sandbox::Process> decoder;
    std::unique_ptr<ipc::Channel<ipc::RendererToBrowser, ipc::BrowserToRenderer>> channel;
  };
  // What the window shows while there is no page.
  struct Notice {
    std::string title, text;
  };

  std::unique_ptr<sandbox::Process> launch(const char* name, bool isolate, UniqueFd channel,
                                           sandbox::Process::ExitHandler onExit);
  bool startNetwork();
  // Asks the network process for a page. `url` must be a valid http(s) URL.
  void load(const std::string& url);
  std::unique_ptr<Page> createPage(const std::string& url);
  Page* findPage(uint32_t id);
  void onPageGone(uint32_t id, const std::string& reason);
  void showNotice(std::string title, std::string text);
  void updateWindow();
  void updateTitle();
  void quit(int code);

  void on(ipc::WindowResized m);
  void on(ipc::WindowClosed m);
  void on(ipc::KeyPressed m) { onInput(m); }
  void on(ipc::PointerEvent m) { onInput(m); }
  void on(ipc::WheelEvent m) { onInput(m); }
  void on(ipc::Screenshot m);
  void on(ipc::SurfaceMisbehaved m);

  void on(ipc::NavigationReady m);
  void on(ipc::NavigationFailed m);
  void on(ipc::ClientMisbehaved m);

  void on(Page& page, ipc::Painted m);
  void on(Page& page, ipc::Loaded m);
  void on(Page& page, ipc::TitleChanged m);
  void on(Page& page, ipc::FollowLink m);
  void on(Page& page, ipc::SetCursor m);
  void on(Page& page, ipc::RequestFont m);

  EventLoop& loop_;
  const Options options_;
  int exitCode_ = 0;
  std::unique_ptr<sandbox::Process> gpu_;
  std::unique_ptr<ipc::Channel<ipc::GpuToBrowser, ipc::BrowserToGpu>> gpuChannel_;
  std::unique_ptr<sandbox::Process> network_;
  std::unique_ptr<ipc::Channel<ipc::NetworkToBrowser, ipc::BrowserToNetwork>> networkChannel_;

  std::unique_ptr<Page> page_;      // in the window
  std::unique_ptr<Page> nextPage_;  // replaces it once there is something to see
  uint32_t nextPageId_ = 1;
  std::string address_;  // of the page shown or being loaded
  ipc::NavigationId navigation_ = 0;
  bool isNavigating_ = false;
  std::optional<ipc::NavigationReady> readyBeforeWindow_;
  Notice notice_;

  ipc::Viewport viewport_;
  gfx::FontMatcher fontMatcher_;
  std::unique_ptr<gfx::Font> font_;
  gfx::GlyphCache glyphs_;
  std::vector<std::string> screenshotPaths_;
};

}  // namespace twb::browser
