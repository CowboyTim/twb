// twb-gpu: owns the window and the Vulkan device, and draws what the browser
// and the renderers submit.

#include <SDL3/SDL.h>
#include <SDL3/SDL_vulkan.h>
#include <poll.h>
#include <unistd.h>

#include <array>
#include <cerrno>
#include <chrono>
#include <memory>
#include <optional>
#include <semaphore>
#include <string_view>
#include <thread>
#include <unordered_map>

#include "base/event_loop.h"
#include "base/log.h"
#include "gpu/compositor.h"
#include "gpu/painter.h"
#include "ipc/messages.h"
#include "sandbox/process.h"
#include "sandbox/sandbox.h"

namespace {

using namespace twb;
using namespace twb::ipc;

class GpuProcess {
 public:
  explicit GpuProcess(bool headless)
      : headless_(headless),
        browser_(
            loop_, UniqueFd(sandbox::kChannelFd),
            [this](BrowserToGpu m) {
              std::visit([this](auto&& message) { on(std::move(message)); }, std::move(m));
            },
            // Without the browser there is nothing left to do.
            [](std::string_view) { ::_exit(0); }) {}

  void run() {
    if (headless_) return loop_.run();
    TWB_CHECK(SDL_Init(SDL_INIT_VIDEO)) << SDL_GetError();
    // SDL only waits for its own events, so a thread turns activity on our
    // loop into one of those. It pauses until the main thread has handled it.
    std::binary_semaphore handled(0);
    std::thread waker([&] {
      for (;;) {
        pollfd p{loop_.fd(), POLLIN, 0};
        if (::poll(&p, 1, -1) < 0 && errno == EINTR) continue;
        SDL_Event e{};
        e.type = SDL_EVENT_USER;
        SDL_PushEvent(&e);
        handled.acquire();
      }
    });
    waker.detach();
    for (;;) {
      SDL_Event e;
      // SDL checks for queued X11 events and then sleeps until the connection is
      // readable. Mesa reads from that connection too while presenting, so an
      // event, including the one that wakes SDL, can be queued in between and
      // go unnoticed. Hence no long sleeps shortly after drawing.
      const bool justDrew = EventLoop::Clock::now() - lastDraw_ < std::chrono::seconds(1);
      if (!SDL_WaitEventTimeout(&e, justDrew ? 10 : -1)) continue;
      if (e.type == SDL_EVENT_USER) {
        loop_.runPending();
        handled.release();
      } else {
        onWindowEvent(e);
      }
    }
  }

 private:
  struct Renderer {
    std::unique_ptr<Channel<RendererToGpu, GpuToRenderer>> channel;
    bool awaitsDone = false;
  };

  void on(OpenWindow m) {
    if (painter_) return;
    if (headless_) {
      painter_ = gpu::Painter::open(nullptr);
      viewport_ = {m.width, m.height, 1};
    } else {
      window_ = SDL_CreateWindow(m.title.c_str(), static_cast<int>(m.width), static_cast<int>(m.height),
                                 SDL_WINDOW_VULKAN | SDL_WINDOW_RESIZABLE | SDL_WINDOW_HIGH_PIXEL_DENSITY);
      TWB_CHECK(window_) << SDL_GetError();
      gpu::Painter::WindowHooks hooks;
      Uint32 count = 0;
      const char* const* names = SDL_Vulkan_GetInstanceExtensions(&count);
      TWB_CHECK(names) << SDL_GetError();
      hooks.extensions.assign(names, names + count);
      hooks.createSurface = [this](VkInstance instance) {
        VkSurfaceKHR surface = VK_NULL_HANDLE;
        TWB_CHECK(SDL_Vulkan_CreateSurface(window_, instance, nullptr, &surface)) << SDL_GetError();
        return surface;
      };
      painter_ = gpu::Painter::open(&hooks);
      readViewport();
    }
    compositor_ = std::make_unique<gpu::Compositor>(*painter_);
    compositor_->addSurface(gpu::Compositor::kRoot);
    browser_.send(WindowResized{viewport_});
  }

  void on(AddSurface m) {
    if (!compositor_) return;
    const gfx::SurfaceId id = m.surface;
    compositor_->addSurface(id);
    renderers_[id].channel = std::make_unique<Channel<RendererToGpu, GpuToRenderer>>(
        loop_, std::move(m.channel),
        [this, id](RendererToGpu message) { onRendererFrame(id, std::get<SubmitFrame>(message)); },
        [this, id](std::string_view reason) {
          if (reason == "malformed message" || reason == "oversized message") {
            browser_.send(SurfaceMisbehaved{id});
          }
          drop(id);
        });
  }

  void on(SubmitFrame m) {
    auto frame = gfx::unpackFrame(m.frame);
    TWB_CHECK(compositor_ && frame && compositor_->submit(gpu::Compositor::kRoot, std::move(*frame)))
        << "invalid frame from the browser";
    scheduleDraw();
  }

  void on(SetTitle m) {
    if (window_) SDL_SetWindowTitle(window_, m.title.c_str());
  }

  void on(SetCursor m) {
    if (!window_) return;
    constexpr SDL_SystemCursor kShapes[] = {SDL_SYSTEM_CURSOR_DEFAULT, SDL_SYSTEM_CURSOR_POINTER,
                                            SDL_SYSTEM_CURSOR_TEXT};
    SDL_Cursor*& cursor = cursors_[static_cast<size_t>(m.cursor)];
    if (!cursor) cursor = SDL_CreateSystemCursor(kShapes[static_cast<size_t>(m.cursor)]);
    if (cursor) SDL_SetCursor(cursor);
  }

  void on(TakeScreenshot) {
    if (!painter_) return;
    draw();
    Screenshot shot;
    shot.rgba = SharedBlob::create(painter_->readback(shot.width, shot.height));
    browser_.send(std::move(shot));
  }

  void on(ResizeHeadless m) {
    if (!headless_) return;
    viewport_.width = m.width;
    viewport_.height = m.height;
    browser_.send(WindowResized{viewport_});
    scheduleDraw();
  }

  void onRendererFrame(gfx::SurfaceId id, const SubmitFrame& m) {
    auto frame = gfx::unpackFrame(m.frame);
    if (!frame || !compositor_->submit(id, std::move(*frame))) {
      TWB_LOG(Warning) << "surface " << id << " sent an invalid frame";
      browser_.send(SurfaceMisbehaved{id});
      return drop(id);
    }
    renderers_[id].awaitsDone = true;
    scheduleDraw();
  }

  void drop(gfx::SurfaceId id) {
    renderers_.erase(id);
    compositor_->removeSurface(id);
    scheduleDraw();
  }

  // Draws once after all messages now waiting have been handled.
  void scheduleDraw() {
    if (drawScheduled_) return;
    drawScheduled_ = true;
    loop_.post([this] {
      if (drawScheduled_) draw();
    });
  }

  void draw() {
    drawScheduled_ = false;
    lastDraw_ = EventLoop::Clock::now();
    painter_->draw(viewport_.width, viewport_.height,
                   compositor_->compose(viewport_.width, viewport_.height));
    for (auto& [id, renderer] : renderers_) {
      if (std::exchange(renderer.awaitsDone, false)) renderer.channel->send(FrameDone{});
    }
  }

  void readViewport() {
    int w = 0, h = 0;
    SDL_GetWindowSizeInPixels(window_, &w, &h);
    const float scale = SDL_GetWindowDisplayScale(window_);
    viewport_ = {static_cast<uint32_t>(std::max(w, 0)), static_cast<uint32_t>(std::max(h, 0)),
                 scale > 0 ? scale : 1};
  }

  static std::optional<Key> keyFor(const SDL_KeyboardEvent& e) {
    if (e.key == SDLK_F5) return Key::Reload;
    if (e.mod & SDL_KMOD_CTRL) return e.key == SDLK_R ? std::optional(Key::Reload) : std::nullopt;
    if (e.mod & (SDL_KMOD_ALT | SDL_KMOD_GUI)) return std::nullopt;
    switch (e.key) {
      case SDLK_UP: return Key::Up;
      case SDLK_DOWN: return Key::Down;
      case SDLK_LEFT: return Key::Left;
      case SDLK_RIGHT: return Key::Right;
      case SDLK_PAGEUP: return Key::PageUp;
      case SDLK_PAGEDOWN: return Key::PageDown;
      case SDLK_HOME: return Key::Home;
      case SDLK_END: return Key::End;
      case SDLK_SPACE: return e.mod & SDL_KMOD_SHIFT ? Key::ShiftSpace : Key::Space;
      default: return std::nullopt;
    }
  }

  void sendPointer(PointerAction action, Uint8 button, float x, float y) {
    const float density = SDL_GetWindowPixelDensity(window_);  // from window coordinates
    const PointerButton which = button == SDL_BUTTON_LEFT     ? PointerButton::Left
                                : button == SDL_BUTTON_MIDDLE ? PointerButton::Middle
                                : button == SDL_BUTTON_RIGHT  ? PointerButton::Right
                                                              : PointerButton::None;
    browser_.send(PointerEvent{action, which, x * density, y * density});
  }

  void onWindowEvent(const SDL_Event& e) {
    switch (e.type) {
      case SDL_EVENT_WINDOW_CLOSE_REQUESTED:
      case SDL_EVENT_QUIT:
        browser_.send(WindowClosed{});
        break;
      case SDL_EVENT_WINDOW_PIXEL_SIZE_CHANGED:
      case SDL_EVENT_WINDOW_DISPLAY_SCALE_CHANGED:
        readViewport();
        browser_.send(WindowResized{viewport_});
        scheduleDraw();
        break;
      case SDL_EVENT_WINDOW_EXPOSED:
        scheduleDraw();
        break;
      case SDL_EVENT_KEY_DOWN:
        if (const auto key = keyFor(e.key)) browser_.send(KeyPressed{*key});
        break;
      case SDL_EVENT_MOUSE_MOTION:
        sendPointer(PointerAction::Move, 0, e.motion.x, e.motion.y);
        break;
      case SDL_EVENT_MOUSE_BUTTON_DOWN:
        sendPointer(PointerAction::Press, e.button.button, e.button.x, e.button.y);
        break;
      case SDL_EVENT_MOUSE_BUTTON_UP:
        sendPointer(PointerAction::Release, e.button.button, e.button.x, e.button.y);
        break;
      case SDL_EVENT_WINDOW_MOUSE_LEAVE:
        sendPointer(PointerAction::Leave, 0, 0, 0);
        break;
      case SDL_EVENT_MOUSE_WHEEL: {
        // Three lines per notch. Touchpads report fractions of one.
        constexpr float kStep = 100;
        const float density = SDL_GetWindowPixelDensity(window_);
        const float flip = e.wheel.direction == SDL_MOUSEWHEEL_FLIPPED ? -1 : 1;
        browser_.send(WheelEvent{e.wheel.mouse_x * density, e.wheel.mouse_y * density,
                                 e.wheel.x * kStep * flip, -e.wheel.y * kStep * flip});
        break;
      }
      default:
        break;
    }
  }

  const bool headless_;
  EventLoop loop_;
  Channel<BrowserToGpu, GpuToBrowser> browser_;
  SDL_Window* window_ = nullptr;
  std::array<SDL_Cursor*, static_cast<size_t>(Cursor::kLast) + 1> cursors_{};
  Viewport viewport_;
  std::unique_ptr<gpu::Painter> painter_;
  std::unique_ptr<gpu::Compositor> compositor_;
  std::unordered_map<gfx::SurfaceId, Renderer> renderers_;
  bool drawScheduled_ = false;
  EventLoop::Clock::time_point lastDraw_{};
};

}  // namespace

int main(int argc, char** argv) {
  bool headless = false;
  bool sandboxed = true;
  for (int i = 1; i < argc; ++i) {
    const std::string_view arg = argv[i];
    if (arg == "--headless") headless = true;
    if (arg == "--no-sandbox") sandboxed = false;
  }
  if (sandboxed) sandbox::enter(sandbox::Policy::Gpu);
  GpuProcess(headless).run();
}
