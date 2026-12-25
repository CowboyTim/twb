#include <algorithm>
#include <png.h>

#include "decoder/codec.h"

namespace twb::decoder {
namespace {

constexpr uint32_t kMaxSourceSide = 1'000'000;

struct PngReader {
  explicit PngReader(const ImageLimits& l) : limits(l) {}
  ~PngReader() { png_destroy_read_struct(&png, &info, nullptr); }
  PngReader(const PngReader&) = delete;
  PngReader& operator=(const PngReader&) = delete;

  const ImageLimits& limits;
  png_structp png = nullptr;
  png_infop info = nullptr;
  std::jmp_buf env;
  DecodedImage image;
  bool anyRows = false;
};

[[noreturn]] void onError(png_structp png, png_const_charp) {
  std::longjmp(static_cast<PngReader*>(png_get_error_ptr(png))->env, 1);
}
void onWarning(png_structp, png_const_charp) {}

// All chunks before the pixels have been read.
void onInfo(png_structp png, png_infop info) {
  auto& reader = *static_cast<PngReader*>(png_get_progressive_ptr(png));
  const uint32_t width = png_get_image_width(png, info);
  const uint32_t height = png_get_image_height(png, info);
  if (!withinLimits(width, height, reader.limits)) png_error(png, "too large");

  // Whatever the file holds, produce 8-bit RGBA.
  png_set_expand(png);  // palettes, less than 8 bits, and tRNS
  png_set_scale_16(png);
  png_set_gray_to_rgb(png);
  png_set_add_alpha(png, 0xFF, PNG_FILLER_AFTER);
  png_set_interlace_handling(png);
  png_read_update_info(png, info);
  if (png_get_rowbytes(png, info) != size_t{width} * 4) png_error(png, "unexpected format");

  reader.image.width = width;
  reader.image.height = height;
  reader.image.rgba.resize(size_t{width} * height * 4);
}

void onRow(png_structp png, png_bytep pixels, png_uint_32 y, int /*pass*/) {
  auto& reader = *static_cast<PngReader*>(png_get_progressive_ptr(png));
  if (!pixels || y >= reader.image.height) return;
  // Early passes of an interlaced image also fill the pixels between theirs,
  // so that a file that was cut off gives a coarse image.
  png_progressive_combine_row(png, reader.image.rgba.data() + size_t{y} * reader.image.width * 4,
                              pixels);
  reader.anyRows = true;
}

void premultiply(std::vector<uint8_t>& rgba) {
  for (size_t i = 0; i < rgba.size(); i += 4) {
    const unsigned a = rgba[i + 3];
    if (a == 255) continue;
    for (size_t c = i; c < i + 3; ++c) rgba[c] = static_cast<uint8_t>((rgba[c] * a + 127) / 255);
  }
}

}  // namespace

std::optional<DecodedImage> decodePng(std::span<const uint8_t> file, const ImageLimits& limits) {
  PngReader reader(limits);
  const bool ok = guarded(reader.env, [&] {
    reader.png = png_create_read_struct(PNG_LIBPNG_VER_STRING, &reader, onError, onWarning);
    if (!reader.png) return;
    reader.info = png_create_info_struct(reader.png);
    if (!reader.info) return;
    png_set_user_limits(reader.png, kMaxSourceSide, kMaxSourceSide);
    png_set_chunk_cache_max(reader.png, 64);
    png_set_chunk_malloc_max(reader.png, 1 << 20);
    // Do not even parse what is not used. Several of these are compressed.
    static constexpr png_byte kUnused[] =
        "bKGD\0cHRM\0cICP\0cLLI\0eXIf\0gAMA\0hIST\0iCCP\0iTXt\0mDCV\0oFFs\0pCAL\0pHYs\0sBIT\0"
        "sCAL\0sPLT\0sRGB\0sTER\0tEXt\0tIME\0zTXt";
    png_set_keep_unknown_chunks(reader.png, PNG_HANDLE_CHUNK_NEVER, kUnused, sizeof kUnused / 5);
    // Being pushed data, libpng decodes all there is of a file that was cut off.
    png_set_progressive_read_fn(reader.png, &reader, onInfo, onRow, nullptr);
    // Wrong checksums are common, and no reason to show nothing. So the pixels go first: what
    // follows them are two of those, of 4 bytes each, and the 12 of the last chunk.
    const size_t end = file.size() - std::min<size_t>(file.size(), 20);
    png_process_data(reader.png, reader.info, const_cast<png_bytep>(file.data()), end);
    png_process_data(reader.png, reader.info, const_cast<png_bytep>(file.data()) + end, file.size() - end);
  });
  // A damaged file must have some pixels; one that was cut off need not.
  if (reader.image.rgba.empty() || (!ok && !reader.anyRows)) return std::nullopt;
  premultiply(reader.image.rgba);
  return std::move(reader.image);
}

}  // namespace twb::decoder
