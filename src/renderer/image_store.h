#pragma once

#include <functional>
#include <map>
#include <optional>
#include <string>
#include <unordered_map>
#include <vector>

#include "ipc/decoder_messages.h"
#include "layout/layout.h"
#include "renderer/page_host.h"
#include "url/url.h"

namespace twb::renderer {

// Loads and decodes the images of a page as layout asks for them, and hands
// them to the GPU process when they are first drawn.
class ImageStore final : public layout::ImageProvider {
 public:
  using Fetcher = std::function<ipc::FetchId(ipc::StartFetch)>;
  // For data: URLs, whether the page may use them.
  using Filter = std::function<bool(const ipc::StartFetch&)>;
  ImageStore(PageHost& host, Fetcher fetch, Filter mayLoad) : host_(host), fetch_(std::move(fetch)), mayLoad_(std::move(mayLoad)) {}

  void setBaseUrl(url::Url base) { base_ = std::move(base); }
  // Uses this image for the URL instead of loading it.
  void provide(const std::string& url, std::span<const uint8_t> file);

  layout::ImageInfo imageFor(const dom::Element& img) override;
  layout::ImageInfo backgroundFor(const std::string& url) override;
  // What a script gets to know. Starts loading it, as layout does.
  bindings::ImageState stateOf(const dom::Element& img);

  // Adds what was drawn since the last call and is not in the GPU process yet.
  void addNewImages(gfx::Frame& frame);
  // While on, images that are asked for count as drawn.
  void setPainting(bool on) { painting_ = on; }

  // These return whether the message was about an image of this store.
  bool onResponseStart(const ipc::ResponseStart& m);
  bool onResponseData(ipc::FetchId fetch, std::span<const uint8_t> bytes);
  bool onResponseEnd(const ipc::ResponseEnd& m);
  void onDecoded(ipc::ImageDecoded m);
  void onDecoderGone();

  // The GPU process has lost all images.
  void surfaceLost();

  bool isWaiting() const { return !fetching_.empty() || !decoding_.empty(); }

 private:
  struct Image {
    enum class State { Loading, Ready, Failed } state = State::Loading;
    gfx::ImageId id = 0;
    uint32_t width = 0, height = 0;
    ipc::SharedBlob rgba;  // stays, in case the GPU process has to start again
    bool isDrawn = false, isSent = false;
  };
  struct Fetch {
    Image* image = nullptr;
    std::vector<uint8_t> file;
  };

  // How to load it; the URL is in there.
  layout::ImageInfo load(ipc::StartFetch request);
  void decode(Image& image, std::span<const uint8_t> file);

  PageHost& host_;
  Fetcher fetch_;
  Filter mayLoad_;
  std::optional<url::Url> base_;
  std::map<std::string, Image> images_;  // by absolute URL, and whether it was asked for with CORS
  std::unordered_map<ipc::FetchId, Fetch> fetching_;
  std::unordered_map<ipc::ImageRequestId, Image*> decoding_;
  bool hasDecoder_ = true;
  bool painting_ = false;
  uint64_t totalBytes_ = 0;
  uint32_t nextId_ = 1;
};

}  // namespace twb::renderer
