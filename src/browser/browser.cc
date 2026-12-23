#include "browser/browser.h"

#include <climits>
#include <fstream>

#include <unistd.h>

#include "base/log.h"
#include "gfx/png.h"

namespace twb::browser {
namespace {

using namespace ipc;

constexpr size_t kMaxScreenshotBytes = 1u << 30;

// The other executables are installed next to this one.
std::string siblingPath(const char* name) {
  char path[PATH_MAX];
  const ssize_t n = ::readlink("/proc/self/exe", path, sizeof path);
  TWB_CHECK(n > 0 && n < PATH_MAX);
  const std::string self(path, static_cast<size_t>(n));
  return self.substr(0, self.rfind('/') + 1) + name;
}

}  // namespace

Browser::Browser(EventLoop& loop, Options options) : loop_(loop), options_(options) {}

std::unique_ptr<sandbox::Process> Browser::launch(const char* name, bool isolate, UniqueFd channel,
                                                  sandbox::Process::ExitHandler onExit) {
  sandbox::LaunchOptions o;
  o.path = siblingPath(name);
  o.isolate = isolate;
  o.strictness = options_.sandbox;
  if (options_.sandbox == sandbox::Strictness::Off) o.args.push_back("--no-sandbox");
  o.environment = {"TWB_LOG", "ASAN_OPTIONS", "UBSAN_OPTIONS"};
  if (!isolate) {
    // The GPU process: what the display server and Vulkan drivers look at.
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
  font_ = gfx::Font::create(gfx::openSystemFont());
  auto [ours, theirs] = createSocketPair();
  gpu_ = launch("twb-gpu", false, std::move(theirs), [this](const std::string& how) {
    TWB_LOG(Error) << "the GPU process ended with " << how;
    quit(1);
  });
  if (!gpu_) return false;
  gpuChannel_ = std::make_unique<Channel<GpuToBrowser, BrowserToGpu>>(
      loop_, std::move(ours),
      [this](GpuToBrowser m) {
        std::visit([this](auto&& message) { on(std::move(message)); }, std::move(m));
      },
      // Its exit handler deals with the consequences.
      [](std::string_view reason) { TWB_LOG(Info) << "GPU channel: " << reason; });
  gpuChannel_->send(OpenWindow{1024, 768, "TWB"});
  return true;
}

void Browser::startRenderer() {
  renderer_ = {};
  auto [ours, theirs] = createSocketPair();
  auto [gpuEnd, rendererEnd] = createSocketPair();
  Renderer r;
  r.surface = nextSurface_++;
  r.process = launch("twb-renderer", true, std::move(theirs),
                     [this](const std::string& how) { onRendererGone(how); });
  if (!r.process) return quit(1);
  r.channel = std::make_unique<Channel<RendererToBrowser, BrowserToRenderer>>(
      loop_, std::move(ours),
      [this](RendererToBrowser m) {
        const Painted& p = std::get<Painted>(m);
        onEvent("painted " + std::to_string(p.width) + "x" + std::to_string(p.height));
      },
      [this](std::string_view reason) { onRendererGone(std::string(reason)); });
  gpuChannel_->send(AddSurface{r.surface, std::move(gpuEnd)});
  r.channel->send(Start{viewport_, std::move(rendererEnd), gfx::openSystemFont()});
  renderer_ = std::move(r);
  updateWindow();
}

void Browser::onRendererGone(const std::string& reason) {
  if (!renderer_.process) return;  // both its channel and its exit report this
  TWB_LOG(Info) << "renderer " << renderer_.process->pid() << " is gone: " << reason;
  renderer_ = {};
  updateWindow();
  onEvent("crashed");
}

void Browser::updateWindow() {
  const float s = viewport_.scale;
  const auto w = static_cast<float>(viewport_.width), h = static_cast<float>(viewport_.height);
  gpuChannel_->send(SubmitFrame{gfx::packFrame(gfx::recordFrame(glyphs_, [&](gfx::Canvas& c) {
    if (renderer_.process) return c.embed(renderer_.surface, {0, 0, w, h});
    c.fillRect({0, 0, w, h}, gfx::Color::rgb(0x3A3F44));
    if (!font_) return;
    const auto centered = [&](const char* text, float size, float y, uint32_t color) {
      const auto shaped = font_->shape(text, size * s);
      c.drawText(*font_, size * s, (w - shaped.width) / 2, y, gfx::Color::rgb(color), shaped);
    };
    centered("This page has crashed", 26, h / 2 - 10 * s, 0xFFFFFF);
    centered("Press F5 to load it again", 15, h / 2 + 24 * s, 0xB8BEC4);
  }))});
}

void Browser::reload() {
  if (viewport_.width != 0) startRenderer();
}

void Browser::takeScreenshot(std::string path) {
  screenshotPaths_.push_back(std::move(path));
  gpuChannel_->send(TakeScreenshot{});
}

void Browser::resizeHeadless(uint32_t width, uint32_t height) {
  gpuChannel_->send(ResizeHeadless{width, height});
}

void Browser::quit(int code) {
  exitCode_ = code;
  loop_.quit();
}

void Browser::on(WindowResized m) {
  const bool first = viewport_.width == 0;
  viewport_ = m.viewport;
  if (first) return startRenderer();
  if (renderer_.channel) renderer_.channel->send(Resize{viewport_});
  updateWindow();
}

void Browser::on(WindowClosed) { quit(0); }

void Browser::on(KeyPressed m) {
  switch (m.key) {
    case Key::Reload:
      return reload();
  }
}

void Browser::on(Screenshot m) {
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
  onEvent((out ? "saved " : "cannot write ") + path);
}

void Browser::on(SurfaceMisbehaved m) {
  // Its frames were rejected, so it must be compromised or broken.
  if (m.surface == renderer_.surface) onRendererGone("invalid frame");
}

}  // namespace twb::browser
