// ImageData and ImageBitmap.

#include <algorithm>
#include <cmath>
#include <cstring>

#include "bindings/canvas.h"
#include "bindings/glue.h"

namespace twb::bindings {

using namespace js;

namespace {

constexpr double kMaxBytes = 1u << 30;

ImageData* makeData(Context& c, double width, double height, const std::string& space) {
  VM& vm = c.vm();
  const double size = width * height * 4;
  if (size > kMaxBytes || !vm.heap().hasRoomFor(static_cast<size_t>(size))) return vm.throwRangeError("the image is too large"), nullptr;
  TRY(ArrayBuffer* b, ArrayBuffer::make(vm, vm.rootShape(vm.intrinsic(Intrinsic::ArrayBufferPrototype)), size));
  const auto prototype = static_cast<Intrinsic>(static_cast<size_t>(Intrinsic::Int8ArrayPrototype) + static_cast<size_t>(ElementType::Uint8Clamped));
  auto* data = vm.heap().make<TypedArray>(vm.rootShape(vm.intrinsic(prototype)), ElementType::Uint8Clamped, b, size_t{0}, static_cast<size_t>(size), false);
  return c.make<ImageData>(Id::ImageData, static_cast<uint32_t>(width), static_cast<uint32_t>(height), data, space);
}

// The members of ImageDataSettings. False if it has thrown.
bool readSettings(Context& c, Value settings, std::string& space) {
  VM& vm = c.vm();
  if (settings.isNullish()) return true;
  if (!settings.isObject()) return typeError(c, "the settings are no object"), false;
  const Value v = member(vm, settings, "colorSpace");
  if (vm.hasException()) return false;
  if (!v.isUndefined()) {
    space = toText(vm, v);
    if (vm.hasException()) return false;
    if (space != "srgb" && space != "display-p3") return typeError(c, "there is no such color space"), false;
  }
  const Value format = member(vm, settings, "pixelFormat");
  if (vm.hasException() || format.isUndefined()) return !vm.hasException();
  const std::string text = toText(vm, format);
  if (vm.hasException()) return false;
  if (text != "rgba-unorm8") return typeError(c, "there is no such pixel format"), false;
  return true;
}

std::shared_ptr<gfx::Bitmap> bitmapOf(const ImageData& d) {
  if (d.data->length() < size_t{d.width} * d.height * 4) return nullptr;
  auto out = std::make_shared<gfx::Bitmap>(static_cast<int>(d.width), static_cast<int>(d.height));
  const uint8_t* from = d.data->data();
  for (gfx::Pixel& p : out->pixels()) {
    p = gfx::premultiplied({from[0], from[1], from[2], from[3]});
    from += 4;
  }
  return out;
}

}  // namespace

ImageData* ImageData_new(Context& c, Value first, Value second, Value third, Value fourth) {
  VM& vm = c.vm();
  auto* const array = first.isObject() ? as<TypedArray>(first.asObject()) : nullptr;
  if (!array && first.isObject()) return typeError(c, "this is no Uint8ClampedArray"), nullptr;
  std::string space = "srgb";
  if (!array) {
    TRY(const uint32_t w, toUnsignedLong(vm, first));
    TRY(const uint32_t h, toUnsignedLong(vm, second));
    if (!readSettings(c, third, space)) return nullptr;
    if (w == 0 || h == 0) return domError(c, "IndexSizeError", "the image is empty"), nullptr;
    if (static_cast<double>(w) * h > 4294967295.0) return domError(c, "IndexSizeError", "the image is too large"), nullptr;
    return makeData(c, w, h, space);
  }
  if (array->type != ElementType::Uint8Clamped) return typeError(c, "this is no Uint8ClampedArray"), nullptr;
  TRY(const uint32_t w, toUnsignedLong(vm, second));
  std::optional<uint32_t> h;
  if (!third.isUndefined()) {
    TRY(const uint32_t given, toUnsignedLong(vm, third));
    h = given;
  }
  if (!readSettings(c, fourth, space)) return nullptr;
  const size_t length = array->length();
  if (length == 0 || length % 4 != 0) return domError(c, "InvalidStateError", "there must be 4 values for each pixel"), nullptr;
  const size_t pixels = length / 4;
  if (w == 0 || pixels % w != 0) return domError(c, "IndexSizeError", "the rows are not complete"), nullptr;
  if (h && *h != pixels / w) return domError(c, "IndexSizeError", "the height does not fit the values"), nullptr;
  return c.make<ImageData>(Id::ImageData, w, static_cast<uint32_t>(pixels / w), array, space);
}
uint32_t ImageData_width(Context&, ImageData& self) { return self.width; }
uint32_t ImageData_height(Context&, ImageData& self) { return self.height; }
Value ImageData_data(Context&, ImageData& self) { return self.data; }
std::string ImageData_colorSpace(Context&, ImageData& self) { return self.colorSpace; }
std::string ImageData_pixelFormat(Context&, ImageData&) { return "rgba-unorm8"; }

ImageData* Canvas2D_createImageData(Context& c, CanvasContext& self, Value width, Value height, Value settings) {
  VM& vm = c.vm();
  if (height.isUndefined()) {
    const auto* other = objectOf<ImageData>(c, width, Id::ImageData);
    if (!other) return typeError(c, "this is no ImageData"), nullptr;
    return makeData(c, other->width, other->height, other->colorSpace);
  }
  TRY(const double w, static_cast<double>(toLongInRange(vm, width)));
  TRY(const double h, static_cast<double>(toLongInRange(vm, height)));
  std::string space = self.colorSpace;
  if (!readSettings(c, settings, space)) return nullptr;
  if (w == 0 || h == 0) return domError(c, "IndexSizeError", "the image is empty"), nullptr;
  return makeData(c, std::abs(w), std::abs(h), space);
}

ImageData* Canvas2D_getImageData(Context& c, CanvasContext& self, int32_t sx, int32_t sy, int32_t sw, int32_t sh, Value settings) {
  std::string space = self.colorSpace;
  if (!readSettings(c, settings, space)) return nullptr;
  if (sw == 0 || sh == 0) return domError(c, "IndexSizeError", "the image is empty"), nullptr;
  if (!self.buffer->isClean) return domError(c, "SecurityError", "the canvas shows something of another origin"), nullptr;
  const int64_t w = std::abs(int64_t{sw}), h = std::abs(int64_t{sh}), x = sw < 0 ? int64_t{sx} - w : sx, y = sh < 0 ? int64_t{sy} - h : sy;
  ImageData* out = makeData(c, static_cast<double>(w), static_cast<double>(h), space);
  if (!out) return nullptr;
  const auto from = self.buffer->pixels();
  if (!from) return out;
  uint8_t* const data = out->data->data();
  for (int64_t row = std::max<int64_t>(y, 0); row < std::min<int64_t>(y + h, from->height()); ++row) {
    const gfx::Pixel* source = from->row(static_cast<int>(row));
    for (int64_t column = std::max<int64_t>(x, 0); column < std::min<int64_t>(x + w, from->width()); ++column) {
      const gfx::Color color = gfx::straight(source[column]);
      uint8_t* to = data + ((row - y) * w + (column - x)) * 4;
      to[0] = color.r;
      to[1] = color.g;
      to[2] = color.b;
      to[3] = color.a;
    }
  }
  return out;
}

void Canvas2D_putImageData(Context& c, CanvasContext& self, ImageData* image, int32_t dx, int32_t dy, const std::optional<int32_t>& dirtyX,
                           const std::optional<int32_t>& dirtyY, const std::optional<int32_t>& dirtyWidth, const std::optional<int32_t>& dirtyHeight) {
  if (image->data->isOutOfBounds()) return domError(c, "InvalidStateError", "the values are gone");
  gfx::Bitmap* const to = self.buffer->writable();
  if (!to || image->data->length() < size_t{image->width} * image->height * 4) return;
  int64_t x = 0, y = 0, w = image->width, h = image->height;
  if (dirtyX && dirtyY && dirtyWidth && dirtyHeight) {
    x = *dirtyX, y = *dirtyY, w = *dirtyWidth, h = *dirtyHeight;
    if (w < 0) x += w, w = -w;
    if (h < 0) y += h, h = -h;
  }
  const int64_t left = std::max<int64_t>({x, 0, -int64_t{dx}}), top = std::max<int64_t>({y, 0, -int64_t{dy}});
  const int64_t right = std::min<int64_t>({x + w, image->width, int64_t{to->width()} - dx}), bottom = std::min<int64_t>({y + h, image->height, int64_t{to->height()} - dy});
  if (left >= right || top >= bottom) return;
  const uint8_t* const data = image->data->data();
  for (int64_t row = top; row < bottom; ++row) {
    gfx::Pixel* out = to->row(static_cast<int>(row + dy));
    for (int64_t column = left; column < right; ++column) {
      const uint8_t* v = data + (row * image->width + column) * 4;
      gfx::Pixel p = gfx::premultiplied({v[0], v[1], v[2], v[3]});
      if (self.buffer->isOpaque) p.a = 255;
      out[column + dx] = p;
    }
  }
  ++self.buffer->version;
  canvasChanged(c, self.owner);
}

// ---- ImageBitmap ----

uint32_t ImageBitmap_width(Context&, ImageBitmap& self) { return self.bitmap ? static_cast<uint32_t>(self.bitmap->width()) : 0; }
uint32_t ImageBitmap_height(Context&, ImageBitmap& self) { return self.bitmap ? static_cast<uint32_t>(self.bitmap->height()) : 0; }
void ImageBitmap_close(Context&, ImageBitmap& self) { self.bitmap = nullptr; }

namespace {

struct BitmapOptions {
  std::optional<gfx::IntRect> part;  // may go the other way
  int width = 0, height = 0;         // 0: as the part, or by its ratio
  bool isFlipped = false, isSharp = false;
};

bool readOptions(Context& c, Value v, BitmapOptions& out) {
  VM& vm = c.vm();
  if (v.isNullish()) return true;
  if (!v.isObject()) return typeError(c, "the options are no object"), false;
  const auto word = [&](const char* name, std::initializer_list<std::string_view> words, std::string& to) {
    const Value one = member(vm, v, name);
    if (vm.hasException()) return false;
    if (one.isUndefined()) return true;
    to = toText(vm, one);
    if (vm.hasException()) return false;
    if (std::find(words.begin(), words.end(), to) == words.end()) return typeError(c, std::string("the ") + name + " is not valid"), false;
    return true;
  };
  const auto size = [&](const char* name, int& to) {
    const Value one = member(vm, v, name);
    if (vm.hasException()) return false;
    if (one.isUndefined()) return true;
    const double d = std::trunc(toDouble(vm, one));
    if (vm.hasException()) return false;
    if (!(d >= 0 && d <= 4294967295.0)) return typeError(c, "this is not a size"), false;
    if (d == 0 || d > 32767) return domError(c, "InvalidStateError", "this size is not possible"), false;
    to = static_cast<int>(d);
    return true;
  };
  std::string orientation, alpha, conversion, quality;
  if (!word("colorSpaceConversion", {"none", "default"}, conversion) || !word("imageOrientation", {"from-image", "flipY", "none"}, orientation) ||
      !word("premultiplyAlpha", {"none", "premultiply", "default"}, alpha) || !size("resizeHeight", out.height) ||
      !word("resizeQuality", {"pixelated", "low", "medium", "high"}, quality) || !size("resizeWidth", out.width)) {
    return false;
  }
  out.isFlipped = orientation == "flipY";
  out.isSharp = quality == "pixelated";
  return true;
}

// Null if it would be too large.
std::shared_ptr<const gfx::Bitmap> cut(const std::shared_ptr<const gfx::Bitmap>& from, const BitmapOptions& o) {
  gfx::IntRect part = o.part.value_or(from->area());
  if (part.w < 0) part.x += part.w, part.w = -part.w;
  if (part.h < 0) part.y += part.h, part.h = -part.h;
  int w = o.width, h = o.height;
  if (w == 0) w = h == 0 ? part.w : static_cast<int>(std::ceil(static_cast<double>(part.w) * h / part.h));
  if (h == 0) h = o.width == 0 ? part.h : static_cast<int>(std::ceil(static_cast<double>(part.h) * w / part.w));
  if (part == from->area() && w == part.w && h == part.h && !o.isFlipped) return from;
  if (w <= 0 || h <= 0 || static_cast<double>(w) * h * 4 > kMaxBytes) return nullptr;
  auto out = std::make_shared<gfx::Bitmap>(w, h);
  gfx::Paint p;
  p.kind = gfx::Paint::Kind::Image;
  p.image = from;
  p.isSmooth = !o.isSharp;
  const double byX = static_cast<double>(w) / part.w, byY = static_cast<double>(h) / part.h;
  p.transform = gfx::Affine::scaling(byX, byY) * gfx::Affine::translation(-part.x, -part.y);
  if (o.isFlipped) p.transform = gfx::Affine{1, 0, 0, -1, 0, static_cast<double>(h)} * p.transform;
  gfx::Path all;
  all.addRect(0, 0, w, h);
  // Edges are not mixed with what is not there.
  if (part == from->area()) p.part = {0, 0, static_cast<float>(part.w), static_cast<float>(part.h)};
  gfx::fill(*out, all.flatten(1), gfx::FillRule::NonZero, p);
  return out;
}

}  // namespace

Value WindowOrWorker_createImageBitmap(Context& c, EventTarget&, Value image, std::span<const Value> more) {
  VM& vm = c.vm();
  PromiseObject* p = newPromise(vm);
  BitmapOptions options;
  Value last = more.empty() ? Value() : more[0];
  if (more.size() >= 4) {
    int32_t v[4];
    for (size_t i = 0; i < 4; ++i) {
      v[i] = toLong(vm, more[i]);
      if (vm.hasException()) return {};
    }
    options.part = gfx::IntRect{v[0], v[1], v[2], v[3]};
    last = more.size() > 4 ? more[4] : Value();
    if (v[2] == 0 || v[3] == 0) return vm.throwRangeError("the part is empty"), Value();
  } else if (more.size() > 1) {
    return typeError(c, "createImageBitmap() takes 1, 2, 5 or 6 arguments"), Value();
  }
  if (!readOptions(c, last, options)) return {};

  const auto reject = [](Context& at, PromiseObject* promise) {
    rejectPromise(at.vm(), promise, at.domException("InvalidStateError", "there is no image in there"));
  };
  if (const auto* blob = objectOf<Blob>(c, image, Id::Blob)) {
    auto promise = std::make_shared<Handle<PromiseObject>>(vm, p);
    const auto file = blob->content.all(kMaxBody);
    if (!file) return reject(c, p), p;
    c.client().decodeImage(*file, [&c, promise, options, reject, alive = c.alive()](std::shared_ptr<const gfx::Bitmap> bitmap) {
      if (alive.expired()) return;
      const Context::Entry entry(c);
      const auto out = bitmap ? cut(bitmap, options) : nullptr;
      if (!out) return reject(c, promise->get());
      resolvePromise(c.vm(), promise->get(), c.make<ImageBitmap>(Id::ImageBitmap, out, true));
    });
    return p;
  }
  Picture picture;
  if (const auto* data = objectOf<ImageData>(c, image, Id::ImageData)) {
    if (data->data->isOutOfBounds()) return domError(c, "InvalidStateError", "the values are gone"), Value();
    picture.state = Picture::State::Good;
    picture.bitmap = bitmapOf(*data);
  } else {
    picture = pictureFrom(c, image);
    if (picture.state == Picture::State::Threw) return {};
  }
  const auto out = picture.bitmap ? cut(picture.bitmap, options) : nullptr;
  if (!out) {
    reject(c, p);
  } else {
    resolvePromise(vm, p, c.make<ImageBitmap>(Id::ImageBitmap, out, picture.isClean));
  }
  return p;
}

}  // namespace twb::bindings
