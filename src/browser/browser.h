#pragma once

#include <functional>
#include <memory>
#include <string>
#include <vector>

#include "base/event_loop.h"
#include "gfx/canvas.h"
#include "ipc/messages.h"
#include "sandbox/process.h"

namespace twb::browser {

struct Options {
  bool headless = false;
  sandbox::Strictness sandbox = sandbox::Strictness::Full;
};

// The trusted process: starts the others, tells them what to do, and decides
// what the window shows. One window with one page for now.
class Browser {
 public:
  Browser(EventLoop& loop, Options options);

  // Returns false if a process could not be started.
  bool start();
  int exitCode() const { return exitCode_; }

  void reload();
  void takeScreenshot(std::string path);  // PNG
  void resizeHeadless(uint32_t width, uint32_t height);
  pid_t rendererPid() const { return renderer_.process ? renderer_.process->pid() : 0; }

  // Progress for headless callers: "painted 800x600", "crashed", "saved FILE".
  std::function<void(const std::string&)> onEvent = [](const std::string&) {};

 private:
  struct Renderer {
    gfx::SurfaceId surface = 0;
    std::unique_ptr<sandbox::Process> process;
    std::unique_ptr<ipc::Channel<ipc::RendererToBrowser, ipc::BrowserToRenderer>> channel;
  };

  std::unique_ptr<sandbox::Process> launch(const char* name, bool isolate, UniqueFd channel,
                                           sandbox::Process::ExitHandler onExit);
  void startRenderer();
  void onRendererGone(const std::string& reason);
  void updateWindow();
  void quit(int code);

  void on(ipc::WindowResized m);
  void on(ipc::WindowClosed m);
  void on(ipc::KeyPressed m);
  void on(ipc::Screenshot m);
  void on(ipc::SurfaceMisbehaved m);

  EventLoop& loop_;
  const Options options_;
  int exitCode_ = 0;
  std::unique_ptr<sandbox::Process> gpu_;
  std::unique_ptr<ipc::Channel<ipc::GpuToBrowser, ipc::BrowserToGpu>> gpuChannel_;
  Renderer renderer_;
  gfx::SurfaceId nextSurface_ = 1;
  ipc::Viewport viewport_;
  std::unique_ptr<gfx::Font> font_;
  gfx::GlyphCache glyphs_;
  std::vector<std::string> screenshotPaths_;
};

}  // namespace twb::browser
