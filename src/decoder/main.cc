// twb-decoder: runs the image libraries on behalf of one renderer.

#include <unistd.h>

#include <string_view>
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
            [this](RendererToDecoder m) { on(std::get<DecodeImage>(std::move(m))); },
            [](std::string_view) { ::_exit(0); }) {}

  void run() { loop_.run(); }

 private:
  void on(DecodeImage m) {
    std::optional<decoder::DecodedImage> image;
    if (const auto file = m.file.map(kMaxFileSize)) image = decoder::decodeImage(file->bytes());
    if (!image) image.emplace();
    renderer_.send(
        ImageDecoded{m.request, image->width, image->height, SharedBlob::create(image->rgba)});
  }

  EventLoop loop_;
  Channel<RendererToDecoder, DecoderToRenderer> renderer_;
};

}  // namespace

int main(int argc, char** argv) {
  const bool sandboxed = !(argc > 1 && std::string_view(argv[1]) == "--no-sandbox");
  if (sandboxed) sandbox::enter(sandbox::Policy::Renderer);
  DecoderProcess().run();
}
