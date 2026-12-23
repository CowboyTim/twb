#include "browser/browser.h"

#include <algorithm>
#include <climits>
#include <fstream>

#include <unistd.h>

#include "base/log.h"
#include "gfx/png.h"
#include "url/url.h"

namespace twb::browser {
namespace {

using namespace ipc;

constexpr size_t kMaxScreenshotBytes = 1u << 30;
constexpr size_t kMaxTitle = 300;
// A page needs a few dozen. More would only tie up this process.
constexpr size_t kMaxFontRequests = 2000;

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
  if (auto f = fontMatcher_.match("sans-serif", 400, false)) {
    font_ = gfx::Font::create(f->fd, f->faceIndex);
  }
  auto [ours, theirs] = createSocketPair();
  gpu_ = launch("twb-gpu", false, std::move(theirs), [this](const std::string& how) {
    TWB_LOG(Error) << "the GPU process ended with " << how;
    quit(1);
  });
  if (!gpu_ || !startNetwork()) return false;
  gpuChannel_ = std::make_unique<Channel<GpuToBrowser, BrowserToGpu>>(
      loop_, std::move(ours),
      [this](GpuToBrowser m) {
        std::visit([this](auto&& message) { on(std::move(message)); }, std::move(m));
      },
      // Its exit handler deals with the consequences.
      [](std::string_view reason) { TWB_LOG(Info) << "GPU channel: " << reason; });
  gpuChannel_->send(OpenWindow{1024, 768, "TWB"});
  showNotice("TWB", "Start with an address to open a page: twb example.com");
  if (!options_.url.empty()) navigate(options_.url);
  return true;
}

// ---- Loading pages ----

bool Browser::startNetwork() {
  auto [ours, theirs] = createSocketPair();
  network_ = launch("twb-network", false, std::move(theirs), [this](const std::string& how) {
    TWB_LOG(Error) << "the network process ended with " << how;
    network_ = nullptr;  // load() starts it again
    networkChannel_ = nullptr;
    if (std::exchange(isNavigating_, false)) {
      showNotice("This page could not be loaded", "The network process has crashed. Press F5 to try again");
      onEvent("failed " + address_ + ": network process crashed");
    }
  });
  if (!network_) return false;
  networkChannel_ = std::make_unique<Channel<NetworkToBrowser, BrowserToNetwork>>(
      loop_, std::move(ours),
      [this](NetworkToBrowser m) {
        std::visit([this](auto&& message) { on(std::move(message)); }, std::move(m));
      },
      [](std::string_view reason) { TWB_LOG(Info) << "network channel: " << reason; });
  return true;
}

void Browser::navigate(const std::string& address) {
  auto parsed = url::Url::parse(address);
  // "example.com" has no scheme, and "localhost:8080" only seems to have one.
  if (!parsed || !parsed->isHttp()) {
    const size_t colon = address.find(':');
    const bool hasScheme = colon != std::string::npos &&
                           (colon + 1 >= address.size() || address[colon + 1] < '0' || address[colon + 1] > '9');
    parsed = hasScheme ? std::nullopt : url::Url::parse("https://" + address);
  }
  if (!parsed || !parsed->isHttp()) {
    isNavigating_ = false;
    showNotice("This address cannot be opened", address);
    return onEvent("failed " + address + ": unsupported address");
  }
  load(parsed->href());
}

void Browser::load(const std::string& url) {
  if (!networkChannel_ && !startNetwork()) return quit(1);
  if (isNavigating_) networkChannel_->send(CancelNavigation{navigation_});
  nextPage_ = nullptr;
  address_ = url;
  isNavigating_ = true;
  networkChannel_->send(Navigate{++navigation_, url});
}

void Browser::reload() {
  if (!address_.empty()) load(address_);
}

void Browser::on(NavigationReady m) {
  if (!isNavigating_ || m.navigation != navigation_) return;
  if (viewport_.width == 0) {
    readyBeforeWindow_ = std::move(m);
    return;
  }
  isNavigating_ = false;
  address_ = m.url;
  // Every document gets processes of its own, whether or not it is from the
  // same site as the one before.
  nextPage_ = createPage(m.url);
  if (!nextPage_) return quit(1);
  networkChannel_->send(Deliver{m.navigation, nextPage_->id});
}

void Browser::on(NavigationFailed m) {
  if (!isNavigating_ || m.navigation != navigation_) return;
  isNavigating_ = false;
  address_ = m.url;
  TWB_LOG(Info) << m.url << ": " << m.error << ": " << m.detail;
  showNotice("This page could not be loaded", m.error);
  onEvent("failed " + m.url + ": " + m.error);
}

void Browser::on(ClientMisbehaved m) { onPageGone(m.client, "invalid request to the network process"); }

// ---- Page processes ----

std::unique_ptr<Browser::Page> Browser::createPage(const std::string& url) {
  auto [ours, theirs] = createSocketPair();
  auto [gpuEnd, rendererGpuEnd] = createSocketPair();
  auto [networkEnd, rendererNetworkEnd] = createSocketPair();
  auto [decoderEnd, rendererDecoderEnd] = createSocketPair();
  auto p = std::make_unique<Page>();
  const uint32_t id = p->id = nextPageId_++;
  p->url = url;
  p->process = launch("twb-renderer", true, std::move(theirs),
                      [this, id](const std::string& how) { onPageGone(id, how); });
  // Without its decoder a page still works, only without images.
  p->decoder = launch("twb-decoder", true, std::move(decoderEnd),
                      [](const std::string& how) { TWB_LOG(Info) << "a decoder ended with " << how; });
  if (!p->process || !p->decoder) return nullptr;
  p->channel = std::make_unique<Channel<RendererToBrowser, BrowserToRenderer>>(
      loop_, std::move(ours),
      [this, id](RendererToBrowser m) {
        std::visit(
            [&](auto&& message) {
              if (Page* page = findPage(id)) on(*page, std::move(message));
            },
            std::move(m));
      },
      [this, id](std::string_view reason) { onPageGone(id, std::string(reason)); });
  gpuChannel_->send(AddSurface{id, std::move(gpuEnd)});
  networkChannel_->send(AddClient{id, std::move(networkEnd)});
  p->channel->send(Start{viewport_, std::move(rendererGpuEnd), std::move(rendererNetworkEnd),
                         std::move(rendererDecoderEnd)});
  return p;
}

Browser::Page* Browser::findPage(uint32_t id) {
  if (page_ && page_->id == id) return page_.get();
  if (nextPage_ && nextPage_->id == id) return nextPage_.get();
  return nullptr;
}

void Browser::onPageGone(uint32_t id, const std::string& reason) {
  const Page* page = findPage(id);
  if (!page) return;  // both its channel and its exit report this
  TWB_LOG(Info) << "renderer " << page->process->pid() << " is gone: " << reason;
  nextPage_ = page == nextPage_.get() ? nullptr : std::move(nextPage_);
  showNotice("This page has crashed", "Press F5 to load it again");
  onEvent("crashed");
}

void Browser::on(Page& page, Painted m) {
  if (&page == nextPage_.get()) {
    page_ = std::move(nextPage_);
    updateWindow();
    updateTitle();
    gpuChannel_->send(SetCursor{page_->cursor});
  }
  onEvent("painted " + std::to_string(m.width) + "x" + std::to_string(m.height));
}

void Browser::on(Page& page, Loaded) { onEvent("loaded " + page.url); }

void Browser::on(Page& page, TitleChanged m) {
  // One line of readable text, whatever the page says.
  std::replace_if(m.title.begin(), m.title.end(), [](char c) { return static_cast<uint8_t>(c) < 0x20; }, ' ');
  page.title = m.title.substr(0, kMaxTitle);
  onEvent("title " + page.title);
  if (&page == page_.get()) updateTitle();
}

void Browser::on(Page& page, FollowLink m) {
  if (&page != page_.get()) return;
  const auto parsed = url::Url::parse(m.url);
  if (!parsed || !parsed->isHttp()) return onPageGone(page.id, "forbidden link");
  load(parsed->href());
}

void Browser::on(Page& page, SetCursor m) {
  page.cursor = m.cursor;
  if (&page == page_.get()) gpuChannel_->send(m);
}

void Browser::on(Page& page, RequestFont m) {
  if (++page.fontRequests > kMaxFontRequests) return page.channel->send(FontMissing{m.request});
  const uint16_t weight = std::clamp<uint16_t>(m.weight, 1, 1000);
  std::optional<gfx::FontFile> f;
  if (m.codepoint != 0) {
    f = fontMatcher_.fallbackFor(m.codepoint, weight, m.italic);
  } else {
    for (const std::string& family : m.families) {
      if ((f = fontMatcher_.match(family, weight, m.italic))) break;
    }
    if (!f) f = fontMatcher_.match("serif", weight, m.italic);
  }
  if (!f) return page.channel->send(FontMissing{m.request});
  page.channel->send(FontFound{m.request, std::move(f->fd), f->faceIndex, f->syntheticBold, f->syntheticItalic});
}

// ---- The window ----

void Browser::showNotice(std::string title, std::string text) {
  page_ = nullptr;
  notice_ = {std::move(title), std::move(text)};
  updateWindow();
  updateTitle();
  gpuChannel_->send(SetCursor{});
}

void Browser::updateTitle() {
  const std::string title = page_ ? (page_->title.empty() ? page_->url : page_->title) : notice_.title;
  gpuChannel_->send(SetTitle{title == "TWB" ? title : title + " - TWB"});
}

void Browser::updateWindow() {
  if (viewport_.width == 0) return;
  const float s = viewport_.scale;
  const auto w = static_cast<float>(viewport_.width), h = static_cast<float>(viewport_.height);
  gpuChannel_->send(SubmitFrame{gfx::packFrame(gfx::recordFrame(glyphs_, [&](gfx::Canvas& c) {
    if (page_) return c.embed(page_->id, {0, 0, w, h});
    c.fillRect({0, 0, w, h}, gfx::Color::rgb(0x3A3F44));
    if (!font_) return;
    const auto centered = [&](const std::string& text, float size, float y, uint32_t color) {
      const auto shaped = font_->shape(text, size * s);
      const float x = std::max(8 * s, (w - shaped.width) / 2);
      c.drawText(*font_, size * s, x, y, gfx::Color::rgb(color), shaped);
    };
    centered(notice_.title, 26, h / 2 - 10 * s, 0xFFFFFF);
    centered(notice_.text, 15, h / 2 + 24 * s, 0xB8BEC4);
  }))});
}

void Browser::onInput(const PointerEvent& m) {
  if (page_) page_->channel->send(m);
}

void Browser::onInput(const WheelEvent& m) {
  if (page_) page_->channel->send(m);
}

void Browser::onInput(const KeyPressed& m) {
  if (m.key == Key::Reload) return reload();
  if (page_) page_->channel->send(m);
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
  const bool isFirst = viewport_.width == 0;
  viewport_ = m.viewport;
  for (Page* p : {page_.get(), nextPage_.get()}) {
    if (p) p->channel->send(Resize{viewport_});
  }
  updateWindow();
  if (isFirst) onEvent("ready");
  if (auto held = std::exchange(readyBeforeWindow_, {})) on(std::move(*held));
}

void Browser::on(WindowClosed) { quit(0); }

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
  onPageGone(m.surface, "invalid frame");
}

}  // namespace twb::browser
