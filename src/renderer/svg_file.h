#pragma once

#include <memory>
#include <span>
#include <string_view>
#include <vector>

#include "css/style_engine.h"
#include "dom/dom.h"
#include "layout/svg.h"
#include "renderer/font_set.h"

namespace twb::renderer {

// An SVG file that is used as an image. It has a document of its own, in which no
// scripts run and that loads nothing, other than what is in the file itself.
class SvgFile final : public layout::ScalableImage {
 public:
  // Null if it is not well-formed, or something else.
  static std::shared_ptr<SvgFile> read(std::span<const uint8_t> file, std::string_view charset, FontSet& fonts, layout::ImageProvider& images);
  ~SvgFile() override;

  // How large it is by itself. `id` is still missing.
  layout::ImageInfo info() const;
  std::shared_ptr<const layout::SvgPicture> at(float width, float height) override;
  // For taking single elements out of it.
  layout::ImageProvider::Shapes shapes();
  // One of the images in it may have arrived.
  void imagesChanged();

 private:
  class OwnImages;
  SvgFile(FontSet& fonts, layout::ImageProvider& images);

  dom::Document document_;
  css::StyleEngine styles_;
  FontSet& fonts_;
  std::unique_ptr<OwnImages> images_;
  std::vector<std::shared_ptr<const layout::SvgPicture>> known_;  // at the sizes asked for last
};

}  // namespace twb::renderer
