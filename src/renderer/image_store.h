#pragma once

#include <chrono>
#include <functional>
#include <map>
#include <optional>
#include <string>
#include <unordered_map>
#include <vector>

#include "ipc/decoder_messages.h"
#include "layout/layout.h"
#include "layout/svg.h"
#include "renderer/page_host.h"
#include "renderer/svg_file.h"
#include "renderer/tab.h"
#include "url/url.h"

namespace twb::renderer {

// Loads and decodes the images of a page as layout asks for them, and hands
// them to the GPU process when they are first drawn.
class ImageStore final : public layout::ImageProvider {
 public:
  using Fetcher = std::function<ipc::FetchId(ipc::StartFetch)>;
  // For data: and blob: URLs, whether the page may use them.
  using Filter = std::function<bool(const ipc::StartFetch&)>;
  using CanvasFinder = std::function<std::shared_ptr<bindings::CanvasBuffer>(const dom::Element&)>;
  using FramePainter = std::function<void(const dom::Element&, gfx::Canvas&, const gfx::Rect&)>;
  // What is behind a blob: URL. Null if there is nothing.
  using Blobs = std::function<std::shared_ptr<const std::string>(const std::string&)>;
  ImageStore(Tab& tab, Fetcher fetch, Filter mayLoad, Blobs blobs, CanvasFinder findCanvas, FramePainter paintFrame, FontSet& fonts)
      : tab_(tab), fonts_(fonts), fetch_(std::move(fetch)), mayLoad_(std::move(mayLoad)), blobs_(std::move(blobs)), findCanvas_(std::move(findCanvas)), paintFrame_(std::move(paintFrame)) {}
  ~ImageStore() override;
  ImageStore(const ImageStore&) = delete;
  ImageStore& operator=(const ImageStore&) = delete;

  void setBaseUrl(url::Url base) { base_ = std::move(base); }
  // Uses this image for the URL instead of loading it.
  void provide(const std::string& url, std::span<const uint8_t> file);

  layout::ImageInfo imageFor(const dom::Element& img) override;
  layout::ImageInfo backgroundFor(const std::string& url) override;
  layout::ImageProvider::Pixels pixelsAt(const std::string& url, const dom::Element& from) override;
  layout::ImageProvider::Shapes shapesAt(const std::string& url) override;
  layout::ImageInfo pictureFor(const std::shared_ptr<const layout::SvgPicture>& picture, const gfx::Rect& area, int width, int height) override;
  void paintFrame(const dom::Element& iframe, gfx::Canvas& canvas, const gfx::Rect& place) override { paintFrame_(iframe, canvas, place); }
  // What a script gets to know. Starts loading it, as layout does.
  bindings::ImageState stateOf(const dom::Element& img);
  bindings::ImagePixels pixelsOf(const dom::Element& img);
  void decodeFor(std::span<const uint8_t> file, std::function<void(std::shared_ptr<const gfx::Bitmap>)> then);

  // Adds what was drawn since the last call and is not in the GPU process yet.
  void addNewImages(gfx::Frame& frame);
  // While on, images that are asked for count as drawn.
  void setPainting(bool on);

  // These return whether the message was about an image of this store.
  bool onResponseStart(const ipc::ResponseStart& m);
  bool onResponseData(ipc::FetchId fetch, std::span<const uint8_t> bytes);
  bool onResponseEnd(const ipc::ResponseEnd& m);
  bool onDecoded(ipc::ImageDecoded& m);
  void onDecoderGone();

  // The GPU process has lost all images.
  void surfaceLost();

  using Clock = std::chrono::steady_clock;
  // When an animation that is on the page has to go on. It does so in advance(), which
  // returns whether there is something new to draw.
  std::optional<Clock::time_point> nextFrameDue() const;
  bool advance(Clock::time_point now);
  // Whether it is an animation that the decoder has begun.
  bool isRunning(ipc::ImageRequestId request) const { return animations_.contains(request); }

  bool isWaiting() const { return !fetching_.empty() || !decoding_.empty(); }

 private:
  struct Animation {
    uint32_t request = 0;   // what the decoder knows it by
    uint32_t plays = 0;     // how often it is still to be shown; 0: again and again
    uint32_t duration = 0;  // of the frame that is shown, in milliseconds
    std::optional<Clock::time_point> due;  // when the next one takes its place
    std::optional<ipc::ImageDecoded> next;
    bool isAsked = false;  // for the next one
    bool isSeen = false;   // it was drawn the last time
  };
  struct Image {
    enum class State { Loading, Ready, Failed } state = State::Loading;
    gfx::ImageId id = 0;
    uint32_t width = 0, height = 0;
    ipc::SharedBlob rgba;  // stays, in case the GPU process has to start again
    bool isDrawn = false, isSent = false;
    bool isClean = true;  // no other origin had a part in it
    std::shared_ptr<const gfx::Bitmap> bitmap = nullptr;  // for scripts, once they ask
    std::unique_ptr<Animation> animation = nullptr;
    std::shared_ptr<SvgFile> svg = nullptr;  // instead of the pixels
  };
  // A <canvas> that has been drawn.
  struct CanvasImage {
    std::weak_ptr<bindings::CanvasBuffer> buffer;
    gfx::ImageId id = 0;
    uint64_t sent = 0;  // the version that the GPU process has
    bool isDrawn = false, isSent = false;
  };
  // A part of a picture made of SVG, at one size.
  struct Drawing {
    layout::Fingerprint fingerprint;
    gfx::Rect area;
    int width = 0, height = 0;
    gfx::ImageId id = 0;
    std::shared_ptr<const gfx::Bitmap> bitmap;
    unsigned unused = 0;  // for how many frames
    bool isSent = false;
  };
  struct Fetch {
    Image* image = nullptr;
    std::vector<uint8_t> file;
    std::string type = {}, charset = {};
  };

  // How to load it; the URL is in there. Null if there is no room.
  Image* load(ipc::StartFetch request);
  Image* find(const dom::Element& img);  // null if it has no usable source
  layout::ImageInfo infoOf(Image* image);
  std::shared_ptr<const gfx::Bitmap> bitmapOf(Image& image);
  layout::ImageInfo canvasFor(const dom::Element& canvas);
  // The type matters only for SVG, which nothing else in a file says for sure.
  void stop(Image& image);  // leaves what is shown now
  void onFrame(Image& image, ipc::ImageDecoded& m);
  void decode(Image& image, std::span<const uint8_t> file, std::string_view type, std::string_view charset = {});
  static layout::ImageInfo infoOfSvg(const Image& image);

  Tab& tab_;
  FontSet& fonts_;
  Fetcher fetch_;
  Filter mayLoad_;
  Blobs blobs_;
  CanvasFinder findCanvas_;
  FramePainter paintFrame_;
  std::optional<url::Url> base_;
  std::map<std::string, Image> images_;  // by absolute URL, and whether it was asked for with CORS
  std::unordered_map<ipc::FetchId, Fetch> fetching_;
  std::unordered_map<ipc::ImageRequestId, Image*> decoding_;
  std::unordered_map<ipc::ImageRequestId, std::function<void(std::shared_ptr<const gfx::Bitmap>)>> decodingFor_;
  std::unordered_map<ipc::ImageRequestId, Image*> animations_;
  std::unordered_map<const dom::Element*, CanvasImage> canvases_;
  std::vector<Drawing> drawings_;
  bool hasDecoder_ = true;
  bool painting_ = false;
  uint64_t bytes_ = 0;
};

}  // namespace twb::renderer
