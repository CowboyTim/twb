#include <cstddef>
#include <cstdio>
// These two need the above.
#include <jpeglib.h>
#include <jerror.h>

#include <algorithm>
#include <iterator>

#include "decoder/codec.h"

namespace twb::decoder {
namespace {

// Each scan of a progressive file can cost as much time as decoding the whole
// image, but take only a few bytes. Encoders write about ten.
constexpr int kMaxScans = 100;
constexpr long kMaxCoefficientMemory = 512l << 20;
constexpr JOCTET kEndOfImage[] = {0xFF, JPEG_EOI};

struct JpegReader {
  JpegReader() = default;
  ~JpegReader() { jpeg_destroy_decompress(&c); }  // fine if it was never created
  JpegReader(const JpegReader&) = delete;
  JpegReader& operator=(const JpegReader&) = delete;

  jpeg_decompress_struct c{};
  jpeg_error_mgr errors{};
  jpeg_source_mgr source{};
  jpeg_progress_mgr progress{};
  std::jmp_buf env;
  bool atEnd = false;            // of a file that was cut off
  JDIMENSION decodedRows = ~0u;  // in units of MCU rows, if cut off in the first scan
};

template <typename Common>
JpegReader& readerOf(Common c) {
  return *static_cast<JpegReader*>(c->client_data);
}

[[noreturn]] void onError(j_common_ptr c) { std::longjmp(readerOf(c).env, 1); }

void onMessage(j_common_ptr c, int level) {
  JpegReader& reader = readerOf(c);
  // The decoder ran out of data and goes on with grey.
  if (level < 0 && c->err->msg_code == JWRN_HIT_MARKER && reader.atEnd &&
      reader.c.input_scan_number <= 1) {
    reader.decodedRows = std::min(reader.decodedRows, reader.c.input_iMCU_row);
  }
}

boolean onNeedInput(j_decompress_ptr c) {
  JpegReader& reader = readerOf(c);
  reader.atEnd = true;
  // Outside a scan, suspend: what there is of the current segment is no use.
  if (c->input_iMCU_row >= c->total_iMCU_rows) return FALSE;
  reader.source.next_input_byte = kEndOfImage;
  reader.source.bytes_in_buffer = sizeof kEndOfImage;
  return TRUE;
}

void onSkipInput(j_decompress_ptr c, long count) {
  if (count <= 0) return;
  jpeg_source_mgr& source = *c->src;
  const size_t n = std::min(static_cast<size_t>(count), source.bytes_in_buffer);
  source.next_input_byte += n;
  source.bytes_in_buffer -= n;
}

void onProgress(j_common_ptr c) {
  if (readerOf(c).c.input_scan_number > kMaxScans) onError(c);
}

// The orientation in an APP1 segment, or 0 if it has none.
int exifOrientation(std::span<const uint8_t> d) {
  static constexpr uint8_t kExif[] = {'E', 'x', 'i', 'f', 0, 0};
  if (d.size() < 14 || !std::equal(std::begin(kExif), std::end(kExif), d.begin())) return 0;
  d = d.subspan(6);  // offsets count from here
  const bool little = d[0] == 'I' && d[1] == 'I';
  if (!little && !(d[0] == 'M' && d[1] == 'M')) return 0;
  const auto u16 = [&](size_t at) {
    const uint32_t a = d[at], b = d[at + 1];
    return little ? a | b << 8 : a << 8 | b;
  };
  const auto u32 = [&](size_t at) {
    return little ? u16(at) | u16(at + 2) << 16 : u16(at) << 16 | u16(at + 2);
  };
  const size_t directory = u32(4);
  if (u16(2) != 42 || directory > d.size() - 2) return 0;
  const size_t count = u16(directory);
  for (size_t i = 0; i < count; ++i) {
    const size_t entry = directory + 2 + i * 12;
    if (entry + 12 > d.size()) return 0;
    if (u16(entry) != 0x0112) continue;
    const uint32_t value = u16(entry + 8);
    const bool isShort = u16(entry + 2) == 3 && u32(entry + 4) == 1;
    return isShort && value >= 1 && value <= 8 ? static_cast<int>(value) : 0;
  }
  return 0;
}

// Adobe's software stores these inverted, and marks the file as its own.
void cmykToRgba(std::span<uint8_t> pixels, bool inverted) {
  const unsigned flip = inverted ? 0 : 255;
  for (size_t i = 0; i < pixels.size(); i += 4) {
    const unsigned k = pixels[i + 3] ^ flip;
    for (size_t j = i; j < i + 3; ++j) {
      pixels[j] = static_cast<uint8_t>(((pixels[j] ^ flip) * k + 127) / 255);
    }
    pixels[i + 3] = 255;
  }
}

}  // namespace

std::optional<DecodedImage> decodeJpeg(std::span<const uint8_t> file, const ImageLimits& limits,
                                       int& orientation) {
  JpegReader reader;
  jpeg_decompress_struct& c = reader.c;
  c.err = jpeg_std_error(&reader.errors);
  reader.errors.error_exit = onError;
  reader.errors.emit_message = onMessage;
  c.client_data = &reader;
  reader.source.next_input_byte = file.data();
  reader.source.bytes_in_buffer = file.size();
  reader.source.init_source = [](j_decompress_ptr) {};
  reader.source.fill_input_buffer = onNeedInput;
  reader.source.skip_input_data = onSkipInput;
  reader.source.resync_to_restart = jpeg_resync_to_restart;
  reader.source.term_source = [](j_decompress_ptr) {};
  reader.progress.progress_monitor = onProgress;

  bool haveHeader = false;
  guarded(reader.env, [&] {
    jpeg_create_decompress(&c);  // keeps err and client_data
    c.src = &reader.source;
    c.progress = &reader.progress;
    c.mem->max_memory_to_use = kMaxCoefficientMemory;
    jpeg_save_markers(&c, JPEG_APP0 + 1, 0xFFFF);
    if (jpeg_read_header(&c, TRUE) != JPEG_HEADER_OK) return;
    if (!withinLimits(c.image_width, c.image_height, limits)) return;
    const bool cmyk = c.jpeg_color_space == JCS_CMYK || c.jpeg_color_space == JCS_YCCK;
    c.out_color_space = cmyk ? JCS_CMYK : JCS_EXT_RGBA;
    // The inverse DCT can scale down by eighths, which saves time and memory.
    // The caller does the rest.
    const uint64_t side = std::max(c.image_width, c.image_height);
    c.scale_denom = 8;
    c.scale_num = 8;
    while (c.scale_num > 1 && side * (c.scale_num - 1) / 8 >= limits.maxSide) --c.scale_num;
    jpeg_calc_output_dimensions(&c);
    haveHeader = true;
  });
  if (!haveHeader) return std::nullopt;

  orientation = 0;
  for (auto* m = c.marker_list; m && orientation == 0; m = m->next) {
    orientation = exifOrientation({m->data, m->data_length});
  }

  DecodedImage image;
  image.width = c.output_width;
  image.height = c.output_height;
  const size_t stride = size_t{image.width} * 4;
  image.rgba.resize(stride * image.height);
  uint8_t* const pixels = image.rgba.data();

  const bool ok = guarded(reader.env, [&] {
    if (!jpeg_start_decompress(&c)) {
      // Cut off between two scans of a progressive file. Show those it has.
      c.unread_marker = 0;
      reader.source.next_input_byte = kEndOfImage;
      reader.source.bytes_in_buffer = sizeof kEndOfImage;
      if (!jpeg_start_decompress(&c)) onError(reinterpret_cast<j_common_ptr>(&c));
    }
    while (c.output_scanline < c.output_height) {
      JSAMPROW row = pixels + c.output_scanline * stride;
      if (jpeg_read_scanlines(&c, &row, 1) != 1) break;
    }
  });
  // As for PNG, a damaged file must have some pixels.
  if (!ok && c.output_scanline == 0) return std::nullopt;

  uint64_t rows = c.output_scanline;
  if (reader.decodedRows != ~0u) {
    const auto rowsPerMcu = static_cast<unsigned>(c.max_v_samp_factor * c.min_DCT_scaled_size);
    rows = std::min(rows, uint64_t{reader.decodedRows} * rowsPerMcu);
  }
  const std::span<uint8_t> all(image.rgba);
  if (c.out_color_space == JCS_CMYK) cmykToRgba(all.first(rows * stride), c.saw_Adobe_marker);
  std::ranges::fill(all.subspan(rows * stride), uint8_t{0});
  return image;
}

}  // namespace twb::decoder
