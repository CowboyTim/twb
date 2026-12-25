// twb-decoder: runs the image libraries on behalf of one renderer.

#include <unistd.h>

#include <memory>
#include <string_view>
#include <unordered_map>
#include <utility>

#include "base/event_loop.h"
#include "decoder/image.h"
#include "ipc/channel.h"
#include "ipc/decoder_messages.h"
#include "sandbox/process.h"
#include "sandbox/sandbox.h"

namespace {

using namespace twb;
using namespace twb::ipc;

constexpr size_t kMaxFileSize = 256 << 20;

class DecoderProcess {
 public:
  DecoderProcess()
      : renderer_(
            loop_, UniqueFd(sandbox::kChannelFd),
            [this](RendererToDecoder m) { std::visit([this](auto&& one) { on(std::move(one)); }, std::move(m)); },
            [](std::string_view) { ::_exit(0); }) {}

  void run() { loop_.run(); }

 private:
  void on(DecodeImage m) {
    Open open{.file = m.file.map(kMaxFileSize)};
    if (open.file) open.reader = decoder::openImage(open.file->bytes());
    answer(m.request, open.reader.get());
    if (open.reader && open.reader->isAnimated && open_.size() < kMaxOpen) open_.emplace(m.request, std::move(open));
  }
  void on(NextFrame m) {
    const auto it = open_.find(m.request);
    answer(m.request, it == open_.end() ? nullptr : it->second.reader.get());
  }
  void on(CloseImage m) { open_.erase(m.request); }

  void answer(ImageRequestId request, decoder::ImageReader* reader) {
    auto frame = reader ? reader->next() : std::nullopt;
    if (!frame) frame.emplace();
    const decoder::DecodedImage& image = frame->image;
    ImageDecoded m{request, image.width, image.height, SharedBlob::create(image.rgba)};
    if (reader && reader->isAnimated) {
      m.frame = frame->index;
      m.duration = frame->duration;
      m.plays = reader->plays;
    }
    renderer_.send(std::move(m));
  }

  // An animation that may go on.
  struct Open {
    decltype(std::declval<SharedBlob&>().map(0)) file;
    std::unique_ptr<decoder::ImageReader> reader;  // refers to the file
  };
  static constexpr size_t kMaxOpen = 200;
  std::unordered_map<ImageRequestId, Open> open_;

  EventLoop loop_;
  Channel<RendererToDecoder, DecoderToRenderer> renderer_;
};

}  // namespace

int main(int argc, char** argv) {
  const bool sandboxed = !(argc > 1 && std::string_view(argv[1]) == "--no-sandbox");
  if (sandboxed) sandbox::enter(sandbox::Policy::Renderer);
  DecoderProcess().run();
}
