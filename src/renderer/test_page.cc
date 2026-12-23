#include "renderer/test_page.h"

namespace twb::renderer {
namespace {

using namespace gfx;

constexpr ImageId kPicture = 1;

// A colour wheel of sorts, fading out towards the right.
NewImage makePicture() {
  NewImage image{kPicture, 64, 64, {}};
  for (uint32_t y = 0; y < image.height; ++y) {
    for (uint32_t x = 0; x < image.width; ++x) {
      const uint32_t a = 255 - x * 3;
      const auto premultiplied = [a](uint32_t c) { return static_cast<uint8_t>(c * a / 255); };
      image.rgba.insert(image.rgba.end(), {premultiplied(x * 4), premultiplied(y * 4),
                                           premultiplied(255 - x * 2 - y * 2), static_cast<uint8_t>(a)});
    }
  }
  return image;
}

}  // namespace

Frame TestPage::paint(const ipc::Viewport& viewport) {
  const float s = viewport.scale;
  const auto width = static_cast<float>(viewport.width);
  Frame frame = recordFrame(glyphs_, [&](Canvas& c) {
    if (!imageSent_) c.addImage(makePicture());
    c.fillRect({0, 0, width, static_cast<float>(viewport.height)}, Color::rgb(0xF4F1EA));
    c.fillRect({0, 0, width, 72 * s}, Color::rgb(0x1F3A5F));

    const auto text = [&](float x, float y, float size, Color color, std::string_view t) {
      if (font_) c.drawText(*font_, size * s, x * s, y * s, color, font_->shape(t, size * s));
    };
    text(24, 46, 28, Color::rgb(0xFFFFFF), "TWB renderer");
    text(24, 110, 16, Color::rgb(0x222222), "Drawn in a sandboxed process, shown by the GPU process.");
    text(24, 136, 16, Color::rgb(0x222222), "Kerning: AVATAR Toledo. Accents: \u00e9 \u00fc \u00f1 \u0142 \u03a9 \u0416.");
    text(24, 158, 11, Color::rgb(0x666666), "Small text stays legible at eleven pixels, more or less.");

    const uint32_t colors[] = {0xC8553D, 0xF28F3B, 0x588B8B};
    for (int i = 0; i < 3; ++i) {
      c.fillRoundedRect({(24 + static_cast<float>(i) * 112) * s, 184 * s, 96 * s, 96 * s},
                        static_cast<float>(i) * 24 * s, Color::rgb(colors[i]));
    }
    c.drawImage({360 * s, 184 * s, 96 * s, 96 * s}, kPicture);

    // Overlapping translucent shapes, cut off by a clip.
    c.pushClip({24 * s, 304 * s, 432 * s, 60 * s});
    c.fillRoundedRect({24 * s, 304 * s, 200 * s, 120 * s}, 60 * s, {200, 85, 61, 128});
    c.fillRoundedRect({144 * s, 304 * s, 200 * s, 120 * s}, 60 * s, {31, 58, 95, 128});
    c.popClip();
  });
  imageSent_ = true;
  return frame;
}

}  // namespace twb::renderer
