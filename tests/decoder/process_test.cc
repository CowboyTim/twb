// Drives the real twb-decoder, in its sandbox, the way a renderer does.

#include <memory>

#include "encode.h"
#include "ipc/channel.h"
#include "ipc/decoder_messages.h"
#include "sandbox/process.h"
#include "test.h"

using namespace twb;
using namespace twb::ipc;
using test::Bytes;

namespace {

class Decoder {
 public:
  Decoder() {
    auto [near, far] = createSocketPair();
    sandbox::LaunchOptions options;
    options.path = TWB_DECODER;
    options.isolate = true;
    options.strictness = sandbox::Strictness::Partial;
    process_ =
        sandbox::Process::launch(loop_, options, std::move(far), [this](const std::string& how) {
          exit = how;
          loop_.quit();
        });
    channel_ = std::make_unique<Channel<DecoderToRenderer, RendererToDecoder>>(
        loop_, std::move(near),
        [this](DecoderToRenderer m) {
          answers.push_back(std::get<ImageDecoded>(std::move(m)));
          if (answers.size() >= wanted_) loop_.quit();
        },
        [](std::string_view) {});
  }

  void send(ImageRequestId id, const Bytes& file) { send(id, SharedBlob::create(file)); }
  void send(ImageRequestId id, SharedBlob file) {
    channel_->send(DecodeImage{id, std::move(file)});
  }
  void next(ImageRequestId id) { channel_->send(NextFrame{id}); }
  void close(ImageRequestId id) { channel_->send(CloseImage{id}); }
  // Runs until there are that many answers in all, or the process has ended.
  void waitFor(size_t count) {
    wanted_ = count;
    if (process_ && exit.empty() && answers.size() < count) loop_.run();
  }
  void hangUp() {
    channel_->close();
    if (process_ && exit.empty()) loop_.run();
  }

  std::vector<ImageDecoded> answers;
  std::string exit;

 private:
  EventLoop loop_;
  size_t wanted_ = 0;
  std::unique_ptr<sandbox::Process> process_;
  std::unique_ptr<Channel<DecoderToRenderer, RendererToDecoder>> channel_;
};

Bytes png(uint32_t side) {
  test::PngSpec s;
  s.width = s.height = side;
  s.sample = [](uint32_t, uint32_t, int c) { return c == 3 ? 128u : 255u; };
  return encodePng(s);
}

Bytes jpeg(bool progressive) {
  test::JpegSpec s;
  s.width = 300;
  s.height = 200;
  s.progressive = progressive;
  s.sample = [](uint32_t, uint32_t, int) { return uint8_t{90}; };
  return encodeJpeg(s);
}

}  // namespace

TEST(answers_in_order) {
  Decoder d;
  d.send(7, png(3));
  d.send(5, Bytes{1, 2, 3});
  d.send(6, jpeg(false));
  d.send(9, jpeg(true));
  d.send(8, png(2000));
  d.waitFor(5);
  EXPECT_EQ(d.exit, "");
  EXPECT_EQ(d.answers.size(), 5u);
  if (d.answers.size() != 5) return;
  constexpr uint32_t kExpected[][3] = {
      {7, 3, 3}, {5, 0, 0}, {6, 300, 200}, {9, 300, 200}, {8, 2000, 2000}};
  for (size_t i = 0; i < 5; ++i) {
    const ImageDecoded& a = d.answers[i];
    EXPECT_EQ(a.request, kExpected[i][0]);
    EXPECT_EQ(a.width, kExpected[i][1]);
    EXPECT_EQ(a.height, kExpected[i][2]);
    const auto pixels = a.rgba.map(size_t{1} << 30);
    EXPECT(pixels && pixels->bytes().size() == size_t{4} * a.width * a.height);
  }
  const auto pixels = d.answers[0].rgba.map(100);
  EXPECT(pixels && pixels->bytes()[0] == 128 && pixels->bytes()[3] == 128);
}

TEST(survives_bad_files) {
  Decoder d;
  const Bytes files[] = {png(50), jpeg(false), jpeg(true)};
  ImageRequestId sent = 0;
  for (const Bytes& file : files) {
    for (size_t i = 0; i < file.size(); i += 1 + file.size() / 40) {
      Bytes damaged = file;
      damaged[i] ^= 0x55;
      d.send(sent++, damaged);
      d.send(sent++, Bytes(file.begin(), file.begin() + static_cast<ptrdiff_t>(i)));
    }
  }
  SharedBlob lying = SharedBlob::create(files[0]);
  lying.size += 1000;
  d.send(sent++, std::move(lying));
  d.send(sent++, files[0]);
  d.waitFor(sent);
  EXPECT_EQ(d.exit, "");
  EXPECT_EQ(d.answers.size(), size_t{sent});
  if (d.answers.size() != sent) return;
  EXPECT_EQ(d.answers[sent - 2].width, 0u);
  EXPECT_EQ(d.answers[sent - 1].width, 50u);
}

TEST(largest_image) {
  Decoder d;
  constexpr uint32_t kSide = 8192;
  // One bit per pixel, all black. Each row starts with its filter type.
  const Bytes raw(kSide * (1 + kSide / 8));
  uLongf size = ::compressBound(raw.size());
  Bytes packed(size);
  EXPECT_EQ(::compress2(packed.data(), &size, raw.data(), raw.size(), 9), Z_OK);
  packed.resize(size);
  Bytes file = test::pngHeader(kSide, kSide, 1, 0, false);
  test::appendChunk(file, "IDAT", packed);
  test::appendChunk(file, "IEND", {});
  d.send(1, file);
  d.waitFor(1);
  EXPECT_EQ(d.exit, "");
  EXPECT(d.answers.size() == 1 && d.answers[0].width == kSide);
  if (d.answers.size() != 1) return;
  const auto pixels = d.answers[0].rgba.map(size_t{1} << 30);
  EXPECT(pixels && pixels->bytes().size() == size_t{4} * kSide * kSide &&
         pixels->bytes().back() == 255);
}

TEST(ends_with_its_renderer) {
  Decoder d;
  d.send(1, png(3));
  d.waitFor(1);
  d.hangUp();
  EXPECT_EQ(d.exit, "exit status 0");
}

TEST(animations_go_on_until_they_are_closed) {
  // Two frames of one pixel each.
  const Bytes gif{'G', 'I', 'F', '8', '9', 'a', 1, 0, 1, 0, 0x80, 0, 0, 255, 0, 0, 0, 255, 0,
                  0x2C, 0, 0, 0, 0, 1, 0, 1, 0, 0, 2, 2, 0x44, 1, 0, 0x2C, 0, 0, 0, 0, 1, 0, 1, 0, 0, 2, 2, 0x4C, 1, 0, 0x3B};
  Decoder d;
  d.send(7, gif);
  d.next(7);
  d.next(7);
  d.close(7);
  d.next(7);
  d.next(8);
  d.waitFor(5);
  EXPECT_EQ(d.exit, "");
  EXPECT_EQ(d.answers.size(), size_t{5});
  if (d.answers.size() != 5) return;
  for (size_t i = 0; i < 3; ++i) {
    EXPECT_EQ(d.answers[i].frame, static_cast<uint32_t>(i % 2));
    EXPECT_EQ(d.answers[i].duration, 100u);
    const auto pixels = d.answers[i].rgba.map(4);
    EXPECT(pixels && pixels->bytes()[i % 2] == 255);
  }
  EXPECT_EQ(d.answers[3].width, 0u);
  EXPECT_EQ(d.answers[4].width, 0u);
}
