#include "gfx/font.h"

#include <fcntl.h>
#include <ft2build.h>
#include <hb.h>
#include <sys/mman.h>
#include <unistd.h>

#include <cmath>
#include <cstdlib>

#include "base/log.h"

#include FT_FREETYPE_H
#include FT_OUTLINE_H

namespace twb::gfx {
namespace {

constexpr float kMaxSize = 512;

FT_Library library() {
  static FT_Library lib = [] {
    FT_Library l = nullptr;
    TWB_CHECK(FT_Init_FreeType(&l) == 0);
    return l;
  }();
  return lib;
}

float clampSize(float size) { return std::min(std::max(size, 1.f), kMaxSize); }

}  // namespace

struct Font::Impl {
  void* data = MAP_FAILED;
  size_t size = 0;
  FT_Face face = nullptr;
  hb_font_t* hb = nullptr;

  ~Impl() {
    if (hb) hb_font_destroy(hb);
    if (face) FT_Done_Face(face);
    if (data != MAP_FAILED) ::munmap(data, size);
  }
};

Font::Font(std::unique_ptr<Impl> impl) : impl_(std::move(impl)) {
  static uint32_t next = 1;
  id_ = next++;
}

Font::~Font() = default;

std::unique_ptr<Font> Font::create(const UniqueFd& file) {
  auto impl = std::make_unique<Impl>();
  const off_t size = ::lseek(file.get(), 0, SEEK_END);
  if (size <= 0) return nullptr;
  impl->size = static_cast<size_t>(size);
  impl->data = ::mmap(nullptr, impl->size, PROT_READ, MAP_PRIVATE, file.get(), 0);
  if (impl->data == MAP_FAILED) return nullptr;

  if (FT_New_Memory_Face(library(), static_cast<const FT_Byte*>(impl->data),
                         static_cast<FT_Long>(size), 0, &impl->face) != 0 ||
      !FT_IS_SCALABLE(impl->face)) {
    return nullptr;
  }
  hb_blob_t* blob = hb_blob_create(static_cast<const char*>(impl->data),
                                   static_cast<unsigned>(size), HB_MEMORY_MODE_READONLY, nullptr,
                                   nullptr);
  hb_face_t* face = hb_face_create(blob, 0);
  impl->hb = hb_font_create(face);
  hb_face_destroy(face);
  hb_blob_destroy(blob);
  return std::unique_ptr<Font>(new Font(std::move(impl)));
}

ShapedText Font::shape(std::string_view utf8, float size) const {
  // HarfBuzz works in font units here, so one hb_font_t serves every size.
  const float scale = clampSize(size) / static_cast<float>(hb_face_get_upem(hb_font_get_face(impl_->hb)));
  hb_buffer_t* buffer = hb_buffer_create();
  hb_buffer_add_utf8(buffer, utf8.data(), static_cast<int>(utf8.size()), 0, -1);
  hb_buffer_guess_segment_properties(buffer);
  hb_shape(impl_->hb, buffer, nullptr, 0);

  ShapedText out;
  unsigned count = 0;
  const hb_glyph_info_t* info = hb_buffer_get_glyph_infos(buffer, &count);
  const hb_glyph_position_t* pos = hb_buffer_get_glyph_positions(buffer, &count);
  float x = 0, y = 0;
  for (unsigned i = 0; i < count; ++i) {
    out.glyphs.push_back({info[i].codepoint, x + static_cast<float>(pos[i].x_offset) * scale,
                          y - static_cast<float>(pos[i].y_offset) * scale});
    x += static_cast<float>(pos[i].x_advance) * scale;
    y -= static_cast<float>(pos[i].y_advance) * scale;
  }
  out.width = x;
  hb_buffer_destroy(buffer);
  return out;
}

std::optional<GlyphBitmap> Font::rasterize(uint32_t glyph, float size, float subpixel) const {
  FT_Face face = impl_->face;
  const auto size26 = static_cast<FT_F26Dot6>(std::lround(clampSize(size) * 64));
  // No hinting: glyphs sit at fractional positions, and keep their shape.
  if (FT_Set_Char_Size(face, 0, size26, 72, 72) != 0 ||
      FT_Load_Glyph(face, glyph, FT_LOAD_NO_HINTING | FT_LOAD_NO_BITMAP) != 0 ||
      face->glyph->format != FT_GLYPH_FORMAT_OUTLINE) {
    return std::nullopt;
  }
  FT_Outline_Translate(&face->glyph->outline, std::lround(subpixel * 64), 0);
  if (FT_Render_Glyph(face->glyph, FT_RENDER_MODE_NORMAL) != 0) return std::nullopt;

  const FT_Bitmap& bitmap = face->glyph->bitmap;
  GlyphBitmap out;
  out.left = face->glyph->bitmap_left;
  out.top = -face->glyph->bitmap_top;
  out.width = static_cast<uint16_t>(bitmap.width);
  out.height = static_cast<uint16_t>(bitmap.rows);
  for (unsigned row = 0; row < bitmap.rows; ++row) {
    const unsigned char* line = bitmap.buffer + static_cast<ptrdiff_t>(row) * bitmap.pitch;
    out.coverage.insert(out.coverage.end(), line, line + bitmap.width);
  }
  return out;
}

float Font::ascent(float size) const {
  return static_cast<float>(impl_->face->ascender) * clampSize(size) /
         static_cast<float>(impl_->face->units_per_EM);
}

float Font::lineHeight(float size) const {
  return static_cast<float>(impl_->face->height) * clampSize(size) /
         static_cast<float>(impl_->face->units_per_EM);
}

UniqueFd openSystemFont() {
  // A fixed list until CSS font matching arrives, which will use fontconfig.
  std::vector<std::string> paths = {
      "/usr/share/fonts/truetype/dejavu/DejaVuSans.ttf",
      "/usr/share/fonts/dejavu-sans-fonts/DejaVuSans.ttf",
      "/usr/share/fonts/TTF/DejaVuSans.ttf",
      "/usr/share/fonts/truetype/liberation/LiberationSans-Regular.ttf",
      "/usr/share/fonts/liberation-sans/LiberationSans-Regular.ttf",
      "/usr/share/fonts/truetype/noto/NotoSans-Regular.ttf",
      "/usr/share/fonts/noto/NotoSans-Regular.ttf",
  };
  if (const char* path = std::getenv("TWB_FONT")) paths.insert(paths.begin(), path);
  for (const std::string& path : paths) {
    UniqueFd fd(::open(path.c_str(), O_RDONLY | O_CLOEXEC));
    if (fd) return fd;
  }
  TWB_LOG(Error) << "no font found; set TWB_FONT to a .ttf or .otf file";
  return {};
}

}  // namespace twb::gfx
