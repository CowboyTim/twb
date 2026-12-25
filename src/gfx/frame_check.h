#pragma once

#include <functional>
#include <span>

#include "gfx/display_list.h"

namespace twb::gfx {

// Whether the GPU process may draw these. A process that sends anything else is ended.
bool areValid(std::span<const DisplayItem> items, const std::function<bool(ImageId)>& hasImage, bool hasAtlas, bool mayEmbed);

}  // namespace twb::gfx
