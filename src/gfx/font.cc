#include "gfx/font.h"

#include <fcntl.h>
#include <ft2build.h>
#include <hb-ot.h>
#include <hb.h>
#include <sys/mman.h>
#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdlib>

#include "base/log.h"

#include FT_FREETYPE_H
#include FT_MULTIPLE_MASTERS_H
#include FT_OUTLINE_H
#include FT_TRUETYPE_TABLES_H

namespace twb::gfx {
namespace {

constexpr float kMaxSize = 512;
constexpr FT_ULong kMaxUnpacked = 100u << 20;
constexpr int kBoldPerEm = 24;    // stems get 1/24 em wider, as in FreeType
constexpr float kSlant = 0.25f;  // tan(14 degrees), as CSS has it for oblique

// A FreeType library. Each font keeps the one it was made with, so that the library outlives the
// faces of the font, whatever order the threads and statics are destroyed in.
struct Library {
  FT_Library lib = nullptr;
  Library() { TWB_CHECK(FT_Init_FreeType(&lib) == 0); }
  ~Library() {
    if (lib) FT_Done_FreeType(lib);
  }
  Library(const Library&) = delete;
  Library& operator=(const Library&) = delete;
};

// A library is not for two threads at once, so each thread has one of its own (a page and
// its workers). It is shared with the fonts made with it, which may outlive the thread.
std::shared_ptr<Library> library() {
  thread_local std::shared_ptr<Library> current;
  if (!current) current = std::make_shared<Library>();
  return current;
}

float clampSize(float size) { return std::min(std::max(size, 1.f), kMaxSize); }

// Returns the weight now in use, or 0 if the font has no such axis.
uint16_t setWeightAxis(FT_Library lib, FT_Face face, hb_font_t* hb, uint16_t weight) {
  FT_MM_Var* axes = nullptr;
  if (!FT_HAS_MULTIPLE_MASTERS(face) || FT_Get_MM_Var(face, &axes) != 0) return 0;
  constexpr FT_ULong kWeightTag = FT_MAKE_TAG('w', 'g', 'h', 't');
  std::vector<FT_Fixed> values(axes->num_axis);
  uint16_t used = 0;
  for (FT_UInt i = 0; i < axes->num_axis; ++i) {
    const FT_Var_Axis& axis = axes->axis[i];
    values[i] = axis.def;
    if (axis.tag != kWeightTag || axis.minimum > axis.maximum) continue;
    values[i] = std::clamp(FT_Fixed{weight} * 65536, axis.minimum, axis.maximum);
    used = static_cast<uint16_t>(std::clamp<FT_Fixed>(values[i] / 65536, 1, 1000));
  }
  // FreeType frees it with the library that the face was made with.
  FT_Done_MM_Var(lib, axes);
  const auto count = static_cast<FT_UInt>(values.size());
  if (used == 0 || FT_Set_Var_Design_Coordinates(face, count, values.data()) != 0) {
    return 0;
  }
  const hb_variation_t variation{HB_TAG('w', 'g', 'h', 't'), static_cast<float>(used)};
  hb_font_set_variations(hb, &variation, 1);
  return used;
}

}  // namespace

struct Font::Impl {
  void* mapped = MAP_FAILED;
  FontData owned;  // or this
  const uint8_t* data = nullptr;
  size_t size = 0;
  float sizeAdjust = 1;
  std::optional<float> ascent, descent, lineGap;
  // Shared with the other fonts of the thread, and freed after the faces, which need it.
  std::shared_ptr<Library> library;
  FT_Face face = nullptr;
  hb_font_t* hb = nullptr;
  uint16_t weight = 400;
  bool syntheticBold = false, syntheticItalic = false;

  float adjusted(float fontSize) const { return clampSize(fontSize * sizeAdjust); }
  // HarfBuzz works in font units here, so one hb_font_t serves every size.
  float scale(float fontSize) const {
    return adjusted(fontSize) / static_cast<float>(hb_face_get_upem(hb_font_get_face(hb)));
  }
  float metric(hb_ot_metrics_tag_t tag, float fontSize) const {
    hb_position_t value = 0;
    hb_ot_metrics_get_position_with_fallback(hb, tag, &value);
    return static_cast<float>(value) * scale(fontSize);
  }

  // With the synthetic styles; belongs to the face. Null if there is none.
  FT_Outline* loadOutline(uint32_t glyph, float fontSize) const;

  ~Impl() {
    if (hb) hb_font_destroy(hb);
    if (face) FT_Done_Face(face);
    if (mapped != MAP_FAILED) ::munmap(mapped, size);
  }
};

Font::Font(std::unique_ptr<Impl> impl) : impl_(std::move(impl)) {
  // Fonts are made by the page and by its workers, at the same time.
  static std::atomic<uint32_t> next{1};
  id_ = next++;
}

Font::~Font() = default;

std::unique_ptr<Font> Font::create(const UniqueFd& file, int faceIndex) {
  FontOptions options;
  options.faceIndex = faceIndex;
  return create(file, options);
}

std::unique_ptr<Font> Font::create(const UniqueFd& file, const FontOptions& options) {
  auto impl = std::make_unique<Impl>();
  const off_t size = ::lseek(file.get(), 0, SEEK_END);
  if (size <= 0) return nullptr;
  impl->size = static_cast<size_t>(size);
  impl->mapped = ::mmap(nullptr, impl->size, PROT_READ, MAP_PRIVATE, file.get(), 0);
  if (impl->mapped == MAP_FAILED) return nullptr;
  impl->data = static_cast<const uint8_t*>(impl->mapped);
  return create(std::move(impl), options);
}

std::unique_ptr<Font> Font::create(FontData data, const FontOptions& options) {
  if (!data || data->empty()) return nullptr;
  auto impl = std::make_unique<Impl>();
  impl->owned = std::move(data);
  impl->data = impl->owned->data();
  impl->size = impl->owned->size();
  return create(std::move(impl), options);
}

FontData Font::unpack(std::vector<uint8_t> file) {
  if (file.size() < 12) return nullptr;
  const std::string_view signature(reinterpret_cast<const char*>(file.data()), 4);
  if (signature != "wOFF" && signature != "wOF2") return std::make_shared<const std::vector<uint8_t>>(std::move(file));
  // Opened only to look at it, so with the library of this thread.
  const auto lib = library();
  FT_Face face = nullptr;
  if (FT_New_Memory_Face(lib->lib, file.data(), static_cast<FT_Long>(file.size()), 0, &face) != 0) return nullptr;
  std::vector<uint8_t> out;
  FT_ULong size = 0;
  // Table 0 is all of the font, which FreeType has unpacked by now.
  if (FT_Load_Sfnt_Table(face, 0, 0, nullptr, &size) == 0 && size > 0 && size <= kMaxUnpacked) {
    out.resize(size);
    if (FT_Load_Sfnt_Table(face, 0, 0, out.data(), &size) != 0) out.clear();
  }
  FT_Done_Face(face);
  if (out.empty()) return nullptr;
  return std::make_shared<const std::vector<uint8_t>>(std::move(out));
}

std::unique_ptr<Font> Font::create(std::unique_ptr<Impl> impl, const FontOptions& options) {
  // FreeType gives higher and negative numbers other meanings.
  if (options.faceIndex < 0 || options.faceIndex > 0xFFFF) return nullptr;
  impl->library = library();
  if (FT_New_Memory_Face(impl->library->lib, impl->data, static_cast<FT_Long>(impl->size), options.faceIndex, &impl->face) != 0 ||
      !FT_IS_SCALABLE(impl->face) || !FT_IS_SFNT(impl->face) || impl->face->units_per_EM == 0) {
    return nullptr;
  }
  impl->sizeAdjust = options.sizeAdjust;
  impl->ascent = options.ascent;
  impl->descent = options.descent;
  impl->lineGap = options.lineGap;
  hb_blob_t* blob = hb_blob_create(reinterpret_cast<const char*>(impl->data),
                                   static_cast<unsigned>(impl->size), HB_MEMORY_MODE_READONLY, nullptr,
                                   nullptr);
  hb_face_t* face = hb_face_create(blob, static_cast<unsigned>(options.faceIndex));
  impl->hb = hb_font_create(face);
  hb_face_destroy(face);
  hb_blob_destroy(blob);

  const auto* os2 = static_cast<const TT_OS2*>(FT_Get_Sfnt_Table(impl->face, FT_SFNT_OS2));
  if (os2 && os2->usWeightClass >= 1 && os2->usWeightClass <= 1000) {
    impl->weight = os2->usWeightClass;
  } else if (impl->face->style_flags & FT_STYLE_FLAG_BOLD) {
    impl->weight = 700;
  }
  if (const uint16_t w = setWeightAxis(impl->library->lib, impl->face, impl->hb, options.weight)) impl->weight = w;

  impl->syntheticBold = options.syntheticBold;
  impl->syntheticItalic = options.syntheticItalic;
  // These adjust advances and the placement of marks. rasterize() does the rest.
  if (impl->syntheticBold) {
    hb_font_set_synthetic_bold(impl->hb, 1.f / kBoldPerEm, 1.f / kBoldPerEm, false);
  }
  if (impl->syntheticItalic) hb_font_set_synthetic_slant(impl->hb, kSlant);
  return std::unique_ptr<Font>(new Font(std::move(impl)));
}

uint16_t Font::weight() const { return impl_->weight; }

bool Font::italic() const { return (impl_->face->style_flags & FT_STYLE_FLAG_ITALIC) != 0; }

bool Font::hasGlyph(char32_t codepoint) const {
  hb_codepoint_t glyph = 0;
  return hb_font_get_nominal_glyph(impl_->hb, codepoint, &glyph) && glyph != 0;
}

ShapedText Font::shape(std::string_view utf8, float size, bool rtl) const {
  const float scale = impl_->scale(size);
  hb_buffer_t* buffer = hb_buffer_create();
  hb_buffer_add_utf8(buffer, utf8.data(), static_cast<int>(utf8.size()), 0, -1);
  hb_buffer_set_direction(buffer, rtl ? HB_DIRECTION_RTL : HB_DIRECTION_LTR);
  // Fills in what is not set yet: the script and the language.
  hb_buffer_guess_segment_properties(buffer);
  hb_shape(impl_->hb, buffer, nullptr, 0);

  ShapedText out;
  unsigned count = 0;
  const hb_glyph_info_t* info = hb_buffer_get_glyph_infos(buffer, &count);
  const hb_glyph_position_t* pos = hb_buffer_get_glyph_positions(buffer, &count);
  float x = 0, y = 0;
  out.glyphs.reserve(count);
  for (unsigned i = 0; i < count; ++i) {
    const float advance = static_cast<float>(pos[i].x_advance) * scale;
    out.glyphs.push_back({info[i].codepoint, x + static_cast<float>(pos[i].x_offset) * scale,
                          y - static_cast<float>(pos[i].y_offset) * scale,
                          info[i].cluster, advance});
    x += advance;
    y -= static_cast<float>(pos[i].y_advance) * scale;
  }
  out.width = x;
  hb_buffer_destroy(buffer);
  return out;
}

FT_Outline* Font::Impl::loadOutline(uint32_t glyph, float fontSize) const {
  const auto size26 = static_cast<FT_F26Dot6>(std::lround(adjusted(fontSize) * 64));
  // No hinting: glyphs sit at fractional positions, and keep their shape.
  if (FT_Set_Char_Size(face, 0, size26, 72, 72) != 0 ||
      FT_Load_Glyph(face, glyph, FT_LOAD_NO_HINTING | FT_LOAD_NO_BITMAP) != 0 ||
      face->glyph->format != FT_GLYPH_FORMAT_OUTLINE) {
    return nullptr;
  }
  FT_Outline* shape = &face->glyph->outline;
  if (syntheticBold) FT_Outline_Embolden(shape, size26 / kBoldPerEm);
  if (syntheticItalic) {
    const FT_Matrix slant{0x10000, static_cast<FT_Fixed>(kSlant * 0x10000), 0, 0x10000};
    FT_Outline_Transform(shape, &slant);
  }
  return shape;
}

Path Font::outline(uint32_t glyph, float size) const {
  Path path;
  FT_Outline* shape = impl_->loadOutline(glyph, size);
  if (!shape) return path;
  static constexpr auto at = [](const FT_Vector* v) { return Point{static_cast<double>(v->x) / 64, static_cast<double>(v->y) / -64}; };
  FT_Outline_Funcs to = {};
  to.move_to = [](const FT_Vector* p, void* user) {
    static_cast<Path*>(user)->close();
    static_cast<Path*>(user)->moveTo(at(p));
    return 0;
  };
  to.line_to = [](const FT_Vector* p, void* user) { return static_cast<Path*>(user)->lineTo(at(p)), 0; };
  to.conic_to = [](const FT_Vector* c, const FT_Vector* p, void* user) { return static_cast<Path*>(user)->quadTo(at(c), at(p)), 0; };
  to.cubic_to = [](const FT_Vector* a, const FT_Vector* b, const FT_Vector* p, void* user) {
    return static_cast<Path*>(user)->cubicTo(at(a), at(b), at(p)), 0;
  };
  if (FT_Outline_Decompose(shape, &to, &path) != 0) return {};
  path.close();
  return path;
}

std::optional<GlyphBitmap> Font::rasterize(uint32_t glyph, float size, float subpixel) const {
  FT_Face face = impl_->face;
  FT_Outline* outline = impl_->loadOutline(glyph, size);
  if (!outline) return std::nullopt;
  FT_Outline_Translate(outline, std::lround(subpixel * 64), 0);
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
  if (impl_->ascent) return *impl_->ascent * impl_->adjusted(size);
  return static_cast<float>(impl_->face->ascender) * impl_->adjusted(size) /
         static_cast<float>(impl_->face->units_per_EM);
}

float Font::descent(float size) const {
  if (impl_->descent) return *impl_->descent * impl_->adjusted(size);
  return -static_cast<float>(impl_->face->descender) * impl_->adjusted(size) /
         static_cast<float>(impl_->face->units_per_EM);
}

float Font::emAscent(float size) const {
  const auto* os2 = static_cast<const TT_OS2*>(FT_Get_Sfnt_Table(impl_->face, FT_SFNT_OS2));
  float up = os2 ? os2->sTypoAscender : 0, down = os2 ? -static_cast<float>(os2->sTypoDescender) : 0;
  if (!(up + down > 0)) up = impl_->face->ascender, down = -static_cast<float>(impl_->face->descender);
  return up + down > 0 ? size * up / (up + down) : size;
}

float Font::hangingBaseline(float size) const {
  hb_position_t out = 0;
  hb_ot_layout_get_baseline_with_fallback(impl_->hb, HB_OT_LAYOUT_BASELINE_TAG_HANGING, HB_DIRECTION_LTR, HB_SCRIPT_LATIN, HB_TAG_NONE, &out);
  return static_cast<float>(out) * impl_->scale(size);
}
float Font::ideographicBaseline(float size) const {
  hb_position_t out = 0;
  hb_ot_layout_get_baseline_with_fallback(impl_->hb, HB_OT_LAYOUT_BASELINE_TAG_IDEO_EMBOX_BOTTOM_OR_LEFT, HB_DIRECTION_LTR, HB_SCRIPT_LATIN, HB_TAG_NONE, &out);
  return static_cast<float>(out) * impl_->scale(size);
}

float Font::lineHeight(float size) const {
  const float height = static_cast<float>(impl_->face->height) * impl_->adjusted(size) /
                       static_cast<float>(impl_->face->units_per_EM);
  if (!impl_->ascent && !impl_->descent && !impl_->lineGap) return height;
  const float own = static_cast<float>(impl_->face->ascender - impl_->face->descender) * impl_->adjusted(size) /
                    static_cast<float>(impl_->face->units_per_EM);
  const float gap = impl_->lineGap ? *impl_->lineGap * impl_->adjusted(size) : std::max(0.f, height - own);
  return ascent(size) + descent(size) + gap;
}

float Font::xHeight(float size) const { return impl_->metric(HB_OT_METRICS_TAG_X_HEIGHT, size); }

float Font::underlinePosition(float size) const {
  return -impl_->metric(HB_OT_METRICS_TAG_UNDERLINE_OFFSET, size);
}

float Font::underlineThickness(float size) const {
  return impl_->metric(HB_OT_METRICS_TAG_UNDERLINE_SIZE, size);
}

UniqueFd openSystemFont() {
  // A fixed list, for what needs a font but no choice. See also FontMatcher.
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
