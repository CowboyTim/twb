// twb-renderer: turns one page into frames.

#include <unistd.h>

#include <memory>
#include <set>
#include <string_view>

#include "base/event_loop.h"
#include "base/log.h"
#include "ipc/messages.h"
#include "renderer/page.h"
#include "sandbox/process.h"
#include "sandbox/sandbox.h"

namespace {

using namespace twb;
using namespace twb::ipc;

class RendererProcess final : public renderer::PageHost {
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
  // ---- From the browser ----

  void on(Start m) {
    if (page_) return;
    connectGpu(std::move(m.gpu));
    network_ = std::make_unique<Channel<NetworkToRenderer, RendererToNetwork>>(
        loop_, std::move(m.network),
        [this](NetworkToRenderer message) {
          std::visit([this](auto&& r) { onResponse(std::move(r)); }, std::move(message));
        },
        [this](std::string_view reason) {
          TWB_LOG(Info) << "network channel: " << reason;
          for (const FetchId id : std::exchange(openFetches_, {})) {
            page_->onResponseEnd({id, "network process gone"});
          }
        });
    decoder_ = std::make_unique<Channel<DecoderToRenderer, RendererToDecoder>>(
        loop_, std::move(m.decoder),
        [this](DecoderToRenderer message) {
          page_->onImageDecoded(std::get<ImageDecoded>(std::move(message)));
        },
        [this](std::string_view reason) {
          TWB_LOG(Warning) << "decoder channel: " << reason;
          page_->onDecoderGone();
        });
    viewport_ = m.viewport;
    page_ = std::make_unique<renderer::Page>(*this, viewport_);
    page_->scrollLater(m.scrollX, m.scrollY);
  }
  void on(ReplaceGpu m) {
    if (!page_) return;
    connectGpu(std::move(m.gpu));
    page_->surfaceLost();
    scheduleFrame();
  }
  void on(ReturnTo m) {
    if (page_) page_->returnTo(m.url, m.scrollX, m.scrollY);
  }
  void connectGpu(UniqueFd fd) {
    frameInFlight_ = wantsFrame_ = false;
    gpu_ = std::make_unique<Channel<GpuToRenderer, RendererToGpu>>(
        loop_, std::move(fd), [this](GpuToRenderer) { onFrameDone(); },
        // The browser sends a new one, or ends this process.
        [](std::string_view reason) { TWB_LOG(Info) << "GPU channel: " << reason; });
  }
  void on(Resize m) {
    viewport_ = m.viewport;
    if (page_) page_->resize(viewport_);
  }
  void on(FontFound m) {
    if (page_) {
      page_->onFont(m.request, m.file, {.faceIndex = m.faceIndex,
                                        .syntheticBold = m.syntheticBold,
                                        .syntheticItalic = m.syntheticItalic});
    }
  }
  void on(FontMissing m) {
    if (page_) page_->onFont(m.request, UniqueFd(), {});
  }
  void on(PointerEvent m) {
    if (page_) page_->onPointer(m);
  }
  void on(WheelEvent m) {
    if (page_) page_->onWheel(m);
  }
  void on(KeyPressed m) {
    if (page_) page_->onKey(m);
  }

  // ---- From the network process ----

  void onResponse(ResponseStart m) { page_->onResponseStart(m); }
  void onResponse(ResponseData m) {
    page_->onResponseData(m);
    network_->send(DataUsed{m.fetch, static_cast<uint32_t>(m.bytes.size())});
  }
  void onResponse(ResponseEnd m) {
    openFetches_.erase(m.fetch);
    page_->onResponseEnd(m);
  }

  // ---- For the page ----

  FetchId fetch(FetchKind kind, const std::string& url) override {
    const FetchId id = nextFetch_++;
    if (url.size() < kMaxMessageSize / 2) {
      openFetches_.insert(id);
      network_->send(StartFetch{id, kind, url});
    } else {
      loop_.post([this, id] { page_->onResponseEnd({id, "URL too long"}); });
    }
    return id;
  }
  void decodeImage(uint32_t request, std::span<const uint8_t> file) override {
    decoder_->send(DecodeImage{request, SharedBlob::create(file)});
  }
  void requestFont(RequestFont request) override { browser_.send(std::move(request)); }
  void followLink(const std::string& url, LinkTarget target) override {
    if (url.size() < kMaxMessageSize / 2) browser_.send(FollowLink{url, target});
  }
  void wentToPart(const std::string& url) override {
    if (url.size() < kMaxMessageSize / 2) browser_.send(WentToPart{url});
  }
  void setTitle(const std::string& title) override { browser_.send(TitleChanged{title.substr(0, 1000)}); }
  void setCursor(Cursor cursor) override { browser_.send(SetCursor{cursor}); }
  void runAfter(std::chrono::milliseconds delay, std::function<void()> task) override {
    loop_.addTimer(delay, std::move(task));
  }

  // Only one frame at a time is under way, so whatever happens meanwhile ends
  // up in a single next one.
  void scheduleFrame() override {
    if (frameInFlight_) {
      wantsFrame_ = true;
    } else if (!frameScheduled_) {
      frameScheduled_ = true;
      loop_.post([this] {
        frameScheduled_ = false;
        paint();
      });
    }
  }

  void paint() {
    // Painting may itself have asked for another frame.
    if (frameInFlight_) {
      wantsFrame_ = true;
      return;
    }
    if (auto frame = page_->paint()) {
      frameInFlight_ = true;
      painted_ = {viewport_.width, viewport_.height, page_->scrollX(), page_->scrollY()};
      gpu_->send(SubmitFrame{gfx::packFrame(std::move(*frame))});
    } else {
      reportLoaded();
    }
  }

  void onFrameDone() {
    if (!std::exchange(frameInFlight_, false)) return;
    browser_.send(painted_);
    if (std::exchange(wantsFrame_, false)) {
      scheduleFrame();
    } else {
      reportLoaded();
    }
  }

  void reportLoaded() {
    if (!page_->isComplete() || std::exchange(isLoaded_, true)) return;
    browser_.send(Loaded{});
  }

  EventLoop loop_;
  Channel<BrowserToRenderer, RendererToBrowser> browser_;
  std::unique_ptr<Channel<GpuToRenderer, RendererToGpu>> gpu_;
  std::unique_ptr<Channel<NetworkToRenderer, RendererToNetwork>> network_;
  std::unique_ptr<Channel<DecoderToRenderer, RendererToDecoder>> decoder_;
  std::unique_ptr<renderer::Page> page_;
  Viewport viewport_;
  Painted painted_;
  FetchId nextFetch_ = 1;
  std::set<FetchId> openFetches_{0};  // 0 is the page itself
  bool frameScheduled_ = false;
  bool frameInFlight_ = false;
  bool wantsFrame_ = false;
  bool isLoaded_ = false;
};

}  // namespace

int main(int argc, char** argv) {
  const bool sandboxed = !(argc > 1 && std::string_view(argv[1]) == "--no-sandbox");
  if (sandboxed) sandbox::enter(sandbox::Policy::Renderer);
  RendererProcess().run();
}
