#include "renderer/image_store.h"

#include <algorithm>
#include <cstring>

#include "base/strings.h"
#include "bindings/canvas.h"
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

// Blobs do not come with their type here.
bool looksLikeSvg(std::string_view file) {
  file = file.substr(0, 1024);
  const size_t begin = file.find_first_not_of("\xEF\xBB\xBF \t\r\n");
  return begin != std::string_view::npos && file[begin] == '<' && file.find("<svg") != std::string_view::npos;
}

}  // namespace

ImageStore::~ImageStore() {
  for (const auto& [request, image] : animations_) tab_.host.closeImage(request);
  for (const auto& [url, image] : images_) {
    if (image.isSent) tab_.goneImages.push_back(image.id);
  }
  for (const auto& [element, canvas] : canvases_) {
    if (canvas.isSent) tab_.goneImages.push_back(canvas.id);
  }
  for (const Drawing& d : drawings_) {
    if (d.isSent) tab_.goneImages.push_back(d.id);
    tab_.imageBytes -= d.bitmap->bytes().size();
  }
  tab_.images -= drawings_.size();
  tab_.images -= canvases_.size();
  tab_.images -= images_.size();
  tab_.imageBytes -= bytes_;
}

void ImageStore::provide(const std::string& url, std::span<const uint8_t> file) {
  if (images_.try_emplace(url).second) ++tab_.images;
  decode(images_[url], file, "");
}

layout::ImageInfo ImageStore::imageFor(const dom::Element& img) {
  if (img.isHtml("canvas")) return canvasFor(img);
  Image* const image = find(img);
  return image ? infoOf(image) : layout::ImageInfo{0, 0, 0, true};
}

ImageStore::Image* ImageStore::find(const dom::Element& img) {
  std::string source;
  if (const std::string* src = img.attribute("src")) source = *src;
  if (source.empty()) {
    if (const std::string* srcset = img.attribute("srcset")) source = firstCandidate(*srcset);
  }
  const auto url = source.empty() ? std::nullopt : url::Url::parse(source, base_ ? &*base_ : nullptr);
  if (!url) return nullptr;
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

bindings::ImagePixels ImageStore::pixelsOf(const dom::Element& img) {
  Image* const image = find(img);
  if (!image || image->state != Image::State::Ready) return {};
  return {bitmapOf(*image), image->isClean};
}

std::shared_ptr<const gfx::Bitmap> ImageStore::bitmapOf(Image& image) {
  if (!image.bitmap && image.svg) {
    const layout::ImageInfo info = image.svg->info();
    const auto side = [](float v) { return static_cast<int>(std::clamp(std::round(v), 1.f, 4096.f)); };
    const auto picture = image.svg->at(info.width, info.height);
    const int w = side(info.width), h = side(info.height);
    // What is in there may still be on its way, so this is not kept.
    return std::make_shared<gfx::Bitmap>(picture ? layout::paintSvg(*picture, {0, 0, info.width, info.height}, w, h) : gfx::Bitmap(w, h));
  }
  if (!image.bitmap) {
    auto bitmap = std::make_shared<gfx::Bitmap>(static_cast<int>(image.width), static_cast<int>(image.height));
    const auto map = image.rgba.map(bitmap->bytes().size());  // checked when it arrived
    std::memcpy(bitmap->pixels().data(), map->bytes().data(), bitmap->bytes().size());
    image.bitmap = std::move(bitmap);
  }
  return image.bitmap;
}

layout::ImageProvider::Pixels ImageStore::pixelsAt(const std::string& address, const dom::Element& from) {
  const auto url = url::Url::parse(address, base_ ? &*base_ : nullptr);
  if (!url) return {};
  ipc::StartFetch request{.kind = ipc::FetchKind::Image, .url = url->href(false)};
  if (const std::string* cors = from.attribute("crossorigin")) {
    request.mode = ipc::RequestMode::Cors;
    request.credentials = equalsIgnoreAsciiCase(*cors, "use-credentials") ? ipc::Credentials::Include : ipc::Credentials::SameOrigin;
  }
  Image* const image = load(std::move(request));
  if (!image || image->state != Image::State::Ready) return {};
  if (image->svg) return {nullptr, infoOfSvg(*image)};
  return {bitmapOf(*image)};
}

layout::ImageProvider::Shapes ImageStore::shapesAt(const std::string& address) {
  const auto url = url::Url::parse(address, base_ ? &*base_ : nullptr);
  if (!url || !url->isHttp()) return {};
  Image* const image = load({.kind = ipc::FetchKind::Image, .url = url->href(false), .mode = ipc::RequestMode::SameOrigin});
  return image && image->svg ? image->svg->shapes() : layout::ImageProvider::Shapes{};
}

layout::ImageInfo ImageStore::pictureFor(const std::shared_ptr<const layout::SvgPicture>& picture, const gfx::Rect& area, int width, int height) {
  if (!painting_ || width <= 0 || height <= 0) return {};
  const auto known = std::find_if(drawings_.begin(), drawings_.end(), [&](const Drawing& d) {
    return d.fingerprint == picture->fingerprint && d.width == width && d.height == height && d.area.x == area.x && d.area.y == area.y && d.area.w == area.w && d.area.h == area.h;
  });
  if (known != drawings_.end()) {
    known->unused = 0;
    return {known->id, area.w, area.h, false};
  }
  const uint64_t bytes = uint64_t{4} * static_cast<uint64_t>(width) * static_cast<uint64_t>(height);
  if (tab_.images >= kMaxImages || tab_.imageBytes + bytes > kMaxTotalBytes) return {};
  Drawing& d = drawings_.emplace_back(Drawing{.fingerprint = picture->fingerprint, .area = area, .width = width, .height = height, .id = ++tab_.lastImage});
  d.bitmap = std::make_shared<gfx::Bitmap>(layout::paintSvg(*picture, area, width, height));
  ++tab_.images;
  tab_.imageBytes += bytes;
  return {d.id, area.w, area.h, false};
}

void ImageStore::decodeFor(std::span<const uint8_t> file, std::function<void(std::shared_ptr<const gfx::Bitmap>)> then) {
  const ipc::ImageRequestId request = ++tab_.lastImage;
  decodingFor_[request] = std::move(then);
  if (file.empty() || !hasDecoder_) {
    return tab_.host.runAfter(std::chrono::milliseconds(0), [answer = std::move(decodingFor_.extract(request).mapped())] { answer(nullptr); });
  }
  tab_.host.decodeImage(request, file);
}

layout::ImageInfo ImageStore::canvasFor(const dom::Element& canvas) {
  const auto buffer = findCanvas_(canvas);
  if (!buffer || !buffer->isUsable() || buffer->version == 0) return {};
  CanvasImage& c = canvases_[&canvas];
  if (c.buffer.lock() != buffer) {
    if (c.id == 0) ++tab_.images;
    if (c.isSent) tab_.goneImages.push_back(c.id);
    c = {.buffer = buffer, .id = ++tab_.lastImage};
  }
  if (painting_) c.isDrawn = true;
  return {c.id, static_cast<float>(buffer->width), static_cast<float>(buffer->height), false};
}

layout::ImageInfo ImageStore::backgroundFor(const std::string& url) {
  Image* const image = load({.kind = ipc::FetchKind::Image, .url = url});
  return image ? infoOf(image) : layout::ImageInfo{0, 0, 0, true};
}

ImageStore::Image* ImageStore::load(ipc::StartFetch request) {
  const std::string key = request.mode == ipc::RequestMode::NoCors             ? request.url
                          : request.mode == ipc::RequestMode::SameOrigin     ? request.url + " ="
                          : request.credentials == ipc::Credentials::Include ? request.url + " +"
                                                                               : request.url + " -";
  auto it = images_.find(key);
  if (it == images_.end()) {
    if (tab_.images >= kMaxImages) return nullptr;
    it = images_.try_emplace(key).first;
    ++tab_.images;
    Image& added = it->second;
    const auto parsed = url::Url::parse(request.url);
    if (parsed && parsed->isHttp()) {
      fetching_[fetch_(std::move(request))].image = &added;
    } else if (const auto data = parsed && parsed->scheme() == "data" && mayLoad_(request) ? parseDataUrl(*parsed) : std::nullopt) {
      decode(added, data->bytes, data->mimeType, data->charset);
    } else if (const auto blob = parsed && parsed->scheme() == "blob" && mayLoad_(request) ? blobs_(parsed->href(false)) : nullptr) {
      decode(added, {reinterpret_cast<const uint8_t*>(blob->data()), blob->size()}, looksLikeSvg(*blob) ? "image/svg+xml" : "");
    } else {
      added.state = Image::State::Failed;
    }
  }
  return &it->second;
}

layout::ImageInfo ImageStore::infoOf(Image* found) {
  Image& image = *found;
  if (image.state != Image::State::Ready) return {0, 0, 0, image.state == Image::State::Failed};
  if (image.svg) return infoOfSvg(image);
  if (painting_) {
    image.isDrawn = true;
    if (image.animation) image.animation->isSeen = true;
  }
  return {image.id, static_cast<float>(image.width), static_cast<float>(image.height), false};
}

layout::ImageInfo ImageStore::infoOfSvg(const Image& image) {
  layout::ImageInfo info = image.svg->info();
  info.id = image.id;
  info.scalable = image.svg;
  return info;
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
  std::erase_if(canvases_, [&](const auto& entry) {
    if (!entry.second.buffer.expired()) return false;
    if (entry.second.isSent) frame.removedImages.push_back(entry.second.id);
    --tab_.images;
    return true;
  });
  // Animations leave many of them behind.
  constexpr unsigned kKeptFrames = 8;
  std::erase_if(drawings_, [&](const Drawing& d) {
    if (d.unused < kKeptFrames) return false;
    if (d.isSent) frame.removedImages.push_back(d.id);
    --tab_.images;
    tab_.imageBytes -= d.bitmap->bytes().size();
    return true;
  });
  for (Drawing& d : drawings_) {
    ++d.unused;
    if (std::exchange(d.isSent, true)) continue;
    const auto bytes = d.bitmap->bytes();
    frame.newImages.push_back({d.id, static_cast<uint32_t>(d.width), static_cast<uint32_t>(d.height), {bytes.begin(), bytes.end()}});
  }
  for (auto& [element, canvas] : canvases_) {
    if (!std::exchange(canvas.isDrawn, false)) continue;
    const auto buffer = canvas.buffer.lock();
    if (canvas.isSent && canvas.sent == buffer->version) continue;
    if (std::exchange(canvas.isSent, true)) frame.removedImages.push_back(canvas.id);
    canvas.sent = buffer->version;
    const auto pixels = buffer->pixels();
    const auto bytes = pixels->bytes();
    frame.newImages.push_back({canvas.id, static_cast<uint32_t>(pixels->width()), static_cast<uint32_t>(pixels->height()), {bytes.begin(), bytes.end()}});
  }
}

void ImageStore::setPainting(bool on) {
  painting_ = on;
  if (on) {
    for (const auto& [request, image] : animations_) image->animation->isSeen = false;
    return;
  }
  for (const auto& [request, image] : animations_) {
    Animation& a = *image->animation;
    if (!a.isSeen) continue;
    if (!a.due) a.due = Clock::now() + std::chrono::milliseconds(a.duration);
    if (!a.next && !std::exchange(a.isAsked, true)) tab_.host.nextFrame(request);
  }
}

std::optional<ImageStore::Clock::time_point> ImageStore::nextFrameDue() const {
  std::optional<Clock::time_point> out;
  for (const auto& [request, image] : animations_) {
    const Animation& a = *image->animation;
    if (a.isSeen && a.next && a.due && (!out || *a.due < *out)) out = a.due;
  }
  return out;
}

bool ImageStore::advance(Clock::time_point now) {
  std::vector<Image*> late;
  for (const auto& [request, image] : animations_) {
    const Animation& a = *image->animation;
    if (a.isSeen && a.next && a.due && *a.due <= now) late.push_back(image);
  }
  bool isNew = false;
  for (Image* const image : late) {
    Animation& a = *image->animation;
    if (a.next->frame == 0 && a.plays > 0 && --a.plays == 0) {
      stop(*image);
      continue;
    }
    if (std::exchange(image->isSent, false)) tab_.goneImages.push_back(image->id);
    image->id = ++tab_.lastImage;
    image->rgba = std::move(a.next->rgba);
    image->bitmap = nullptr;
    a.duration = a.next->duration;
    a.next.reset();
    // Without trying to catch up, if it was out of sight.
    a.due = std::max(*a.due + std::chrono::milliseconds(a.duration), now);
    isNew = true;
  }
  return isNew;
}

void ImageStore::stop(Image& image) {
  const uint32_t request = image.animation->request;
  animations_.erase(request);
  image.animation = nullptr;
  tab_.host.closeImage(request);
}

void ImageStore::onFrame(Image& image, ipc::ImageDecoded& m) {
  Animation& a = *image.animation;
  const uint64_t size = uint64_t{m.width} * m.height * 4;
  if (!std::exchange(a.isAsked, false) || m.width != image.width || m.height != image.height || m.rgba.size != size || m.duration == 0 || !m.rgba.map(size)) return stop(image);
  a.next = std::move(m);
}

void ImageStore::surfaceLost() {
  for (Drawing& d : drawings_) d.isSent = false;
  for (auto& [url, image] : images_) image.isSent = false;
  for (auto& [element, canvas] : canvases_) canvas.isSent = false;
}

bool ImageStore::onResponseStart(const ipc::ResponseStart& m) {
  // Error responses may still carry an image, which browsers show.
  const auto it = fetching_.find(m.fetch);
  if (it == fetching_.end()) return false;
  it->second.image->isClean = !m.isOpaque;
  it->second.type = m.mimeType;
  it->second.charset = m.charset;
  return true;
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
  decode(*fetch.image, fetch.file, fetch.type, fetch.charset);
  return true;
}

void ImageStore::decode(Image& image, std::span<const uint8_t> file, std::string_view type, std::string_view charset) {
  if (equalsIgnoreAsciiCase(type, "image/svg+xml")) {
    image.svg = SvgFile::read(file, charset, fonts_, *this);
    image.state = image.svg ? Image::State::Ready : Image::State::Failed;
    image.id = ++tab_.lastImage;  // never drawn, but says that there is one
    return;
  }
  if (file.empty() || !hasDecoder_) {
    image.state = Image::State::Failed;
    return;
  }
  const ipc::ImageRequestId request = ++tab_.lastImage;
  decoding_[request] = &image;
  tab_.host.decodeImage(request, file);
}

bool ImageStore::onDecoded(ipc::ImageDecoded& m) {
  if (const auto asked = decodingFor_.find(m.request); asked != decodingFor_.end()) {
    const auto then = std::move(asked->second);
    decodingFor_.erase(asked);
    const uint64_t size = uint64_t{m.width} * m.height * 4;
    const auto map = m.width > 0 && m.height > 0 && size == m.rgba.size && size <= kMaxTotalBytes ? m.rgba.map(size) : std::nullopt;
    if (!map) return then(nullptr), true;
    auto bitmap = std::make_shared<gfx::Bitmap>(static_cast<int>(m.width), static_cast<int>(m.height));
    std::memcpy(bitmap->pixels().data(), map->bytes().data(), size);
    then(std::move(bitmap));
    return true;
  }
  if (const auto running = animations_.find(m.request); running != animations_.end()) {
    onFrame(*running->second, m);
    return true;
  }
  const auto it = decoding_.find(m.request);
  if (it == decoding_.end()) return false;
  Image& image = *it->second;
  decoding_.erase(it);
  for (const auto& [url, other] : images_) {
    if (other.svg) other.svg->imagesChanged();
  }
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
  if (m.duration > 0) {
    image.animation = std::make_unique<Animation>(Animation{.request = m.request, .plays = m.plays, .duration = m.duration});
    animations_[m.request] = &image;
  }
  return true;
}

void ImageStore::onDecoderGone() {
  hasDecoder_ = false;
  for (const auto& [request, image] : decoding_) image->state = Image::State::Failed;
  decoding_.clear();
  for (const auto& [request, image] : animations_) image->animation = nullptr;
  animations_.clear();
  for (auto& [request, then] : std::exchange(decodingFor_, {})) then(nullptr);
}

}  // namespace twb::renderer
