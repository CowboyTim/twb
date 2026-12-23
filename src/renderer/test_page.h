#pragma once

#include "gfx/canvas.h"
#include "ipc/messages.h"

namespace twb::renderer {

// Stands in for web content until the HTML engine exists (M2).
class TestPage {
 public:
  explicit TestPage(std::unique_ptr<gfx::Font> font) : font_(std::move(font)) {}
  gfx::Frame paint(const ipc::Viewport& viewport);

 private:
  std::unique_ptr<gfx::Font> font_;  // null if there is none
  gfx::GlyphCache glyphs_;
  bool imageSent_ = false;
};

}  // namespace twb::renderer
