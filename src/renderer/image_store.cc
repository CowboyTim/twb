#include "renderer/image_store.h"

#include "base/strings.h"
#include "renderer/data_url.h"

namespace twb::renderer {
namespace {

// The GPU process refuses frames with more than 1024 images or 512 MiB.
constexpr size_t kMaxImages = 1000;
constexpr uint64_t kMaxTotalBytes = 500u << 20;
constexpr size_t kMaxFileSize = 100u << 20;

// The first URL of a srcset, for images that have no src.
std::string firstCandidate(const std::string& srcset) {
  constexpr std::string_view kSpace = " \t\n\f\r";
  const size_t begin = srcset.find_first_not_of(std::string(kSpace) + ",");
  if (begin == std::string::npos) return {};
  const size_t end = std::min(srcset.find_first_of(kSpace, begin), srcset.size());
  std::string url = srcset.substr(begin, end - begin);
  while (url.ends_with(',')) url.pop_back();
  return url;
}

}  // namespace

ImageStore::~ImageStore() {
  for (const auto& [url, image] : images_) {
    if (image.isSent) tab_.goneImages.push_back(image.id);
  }
  tab_.images -= images_.size();
  tab_.imageBytes -= bytes_;
}

void ImageStore::provide(const std::string& url, std::span<const uint8_t> file) {
  if (images_.try_emplace(url).second) ++tab_.images;
  decode(images_[url], file);
}

layout::ImageInfo ImageStore::imageFor(const dom::Element& img) {
  std::string source;
  if (const std::string* src = img.attribute("src")) source = *src;
  if (source.empty()) {
    if (const std::string* srcset = img.attribute("srcset")) source = firstCandidate(*srcset);
  }
  const auto url = source.empty() ? std::nullopt : url::Url::parse(source, base_ ? &*base_ : nullptr);
  if (!url) return {0, 0, 0, true};
  ipc::StartFetch request{.kind = ipc::FetchKind::Image,
                          .url = url->href(false),
                          .referrerPolicy = url::referrerPolicyFrom(img.attributeOrEmpty("referrerpolicy")).value_or(url::ReferrerPolicy::Default)};
  if (const std::string* cors = img.attribute("crossorigin")) {
    request.mode = ipc::RequestMode::Cors;
    request.credentials = equalsIgnoreAsciiCase(*cors, "use-credentials") ? ipc::Credentials::Include : ipc::Credentials::SameOrigin;
  }
  return load(std::move(request));
}

bindings::ImageState ImageStore::stateOf(const dom::Element& img) {
  if (img.attributeOrEmpty("src").empty() && img.attributeOrEmpty("srcset").empty()) return {.hasFailed = img.hasAttribute("src")};
  const layout::ImageInfo info = imageFor(img);
  return {info.id != 0 || info.failed, info.failed, static_cast<uint32_t>(info.width), static_cast<uint32_t>(info.height)};
}

layout::ImageInfo ImageStore::backgroundFor(const std::string& url) {
  return load({.kind = ipc::FetchKind::Image, .url = url});
}

layout::ImageInfo ImageStore::load(ipc::StartFetch request) {
  const std::string key = request.mode == ipc::RequestMode::NoCors             ? request.url
                          : request.credentials == ipc::Credentials::Include ? request.url + " +"
                                                                               : request.url + " -";
  auto it = images_.find(key);
  if (it == images_.end()) {
    if (tab_.images >= kMaxImages) return {0, 0, 0, true};
    it = images_.try_emplace(key).first;
    ++tab_.images;
    Image& added = it->second;
    const auto parsed = url::Url::parse(request.url);
    if (parsed && parsed->isHttp()) {
      fetching_[fetch_(std::move(request))].image = &added;
    } else if (const auto data = parsed && parsed->scheme() == "data" && mayLoad_(request) ? parseDataUrl(*parsed) : std::nullopt) {
      decode(added, data->bytes);
    } else if (const auto blob = parsed && parsed->scheme() == "blob" && mayLoad_(request) ? blobs_(parsed->href(false)) : nullptr) {
      decode(added, {reinterpret_cast<const uint8_t*>(blob->data()), blob->size()});
    } else {
      added.state = Image::State::Failed;
    }
  }
  Image& image = it->second;
  if (image.state != Image::State::Ready) return {0, 0, 0, image.state == Image::State::Failed};
  if (painting_) image.isDrawn = true;
  return {image.id, static_cast<float>(image.width), static_cast<float>(image.height), false};
}

void ImageStore::addNewImages(gfx::Frame& frame) {
  for (auto& [url, image] : images_) {
    if (!image.isDrawn || image.isSent) continue;
    const size_t size = size_t{image.width} * image.height * 4;
    const auto map = image.rgba.map(size);  // checked when it arrived
    gfx::NewImage added{image.id, image.width, image.height, {}};
    added.rgba.assign(map->bytes().begin(), map->bytes().end());
    frame.newImages.push_back(std::move(added));
    image.isSent = true;
  }
}

void ImageStore::surfaceLost() {
  for (auto& [url, image] : images_) image.isSent = false;
}

bool ImageStore::onResponseStart(const ipc::ResponseStart& m) {
  // Error responses may still carry an image, which browsers show.
  return fetching_.contains(m.fetch);
}

bool ImageStore::onResponseData(ipc::FetchId fetch, std::span<const uint8_t> bytes) {
  const auto it = fetching_.find(fetch);
  if (it == fetching_.end()) return false;
  std::vector<uint8_t>& file = it->second.file;
  if (file.size() + bytes.size() <= kMaxFileSize) file.insert(file.end(), bytes.begin(), bytes.end());
  return true;
}

bool ImageStore::onResponseEnd(const ipc::ResponseEnd& m) {
  const auto it = fetching_.find(m.fetch);
  if (it == fetching_.end()) return false;
  const Fetch fetch = std::move(it->second);
  fetching_.erase(it);
  // What arrived before an error may do for part of the image.
  decode(*fetch.image, fetch.file);
  return true;
}

void ImageStore::decode(Image& image, std::span<const uint8_t> file) {
  if (file.empty() || !hasDecoder_) {
    image.state = Image::State::Failed;
    return;
  }
  const ipc::ImageRequestId request = ++tab_.lastImage;
  decoding_[request] = &image;
  tab_.host.decodeImage(request, file);
}

bool ImageStore::onDecoded(ipc::ImageDecoded& m) {
  const auto it = decoding_.find(m.request);
  if (it == decoding_.end()) return false;
  Image& image = *it->second;
  decoding_.erase(it);
  const uint64_t size = uint64_t{m.width} * m.height * 4;
  const bool ok = m.width > 0 && m.height > 0 && size == m.rgba.size &&
                  tab_.imageBytes + size <= kMaxTotalBytes && m.rgba.map(size);
  image.state = ok ? Image::State::Ready : Image::State::Failed;
  if (!ok) return true;
  bytes_ += size;
  tab_.imageBytes += size;
  image.id = m.request;
  image.width = m.width;
  image.height = m.height;
  image.rgba = std::move(m.rgba);
  return true;
}

void ImageStore::onDecoderGone() {
  hasDecoder_ = false;
  for (const auto& [request, image] : decoding_) image->state = Image::State::Failed;
  decoding_.clear();
}

}  // namespace twb::renderer
