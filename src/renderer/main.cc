// twb-renderer: turns one tab's content into frames.

#include <unistd.h>

#include <memory>
#include <string_view>

#include "base/event_loop.h"
#include "base/log.h"
#include "ipc/messages.h"
#include "renderer/test_page.h"
#include "sandbox/process.h"
#include "sandbox/sandbox.h"

namespace {

using namespace twb;
using namespace twb::ipc;

class RendererProcess {
 public:
  RendererProcess()
      : browser_(
            loop_, UniqueFd(sandbox::kChannelFd),
            [this](BrowserToRenderer m) {
              std::visit([this](auto&& message) { on(std::move(message)); }, std::move(m));
            },
            [](std::string_view) { ::_exit(0); }) {}

  void run() { loop_.run(); }

 private:
  void on(Start m) {
    if (page_) return;
    page_ = std::make_unique<renderer::TestPage>(gfx::Font::create(m.font));
    gpu_ = std::make_unique<Channel<GpuToRenderer, RendererToGpu>>(
        loop_, std::move(m.gpu), [this](GpuToRenderer) { onFrameDone(); },
        [](std::string_view) { ::_exit(0); });
    viewport_ = m.viewport;
    paint();
  }

  void on(Resize m) {
    viewport_ = m.viewport;
    if (!page_) return;
    // Only one frame at a time is under way, so a burst of resizes ends up as
    // one more frame, for the final size.
    if (frameInFlight_) {
      needsPaint_ = true;
    } else {
      paint();
    }
  }

  void paint() {
    needsPaint_ = false;
    frameInFlight_ = true;
    painted_ = viewport_;
    gpu_->send(SubmitFrame{gfx::packFrame(page_->paint(viewport_))});
  }

  void onFrameDone() {
    frameInFlight_ = false;
    browser_.send(Painted{painted_.width, painted_.height});
    if (needsPaint_) paint();
  }

  EventLoop loop_;
  Channel<BrowserToRenderer, RendererToBrowser> browser_;
  std::unique_ptr<Channel<GpuToRenderer, RendererToGpu>> gpu_;
  std::unique_ptr<renderer::TestPage> page_;
  Viewport viewport_, painted_;
  bool frameInFlight_ = false;
  bool needsPaint_ = false;
};

}  // namespace

int main(int argc, char** argv) {
  const bool sandboxed = !(argc > 1 && std::string_view(argv[1]) == "--no-sandbox");
  if (sandboxed) sandbox::enter(sandbox::Policy::Renderer);
  RendererProcess().run();
}
