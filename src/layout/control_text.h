#pragma once

#include <cmath>
#include <string>

#include "layout/box.h"
#include "layout/placed.h"

// The text in <input> and <textarea>, which can be selected and changed.
// Offsets are bytes into the control's value.

namespace twb::layout {

// What the control shows for its value: dots for a password.
std::string shownText(const dom::Element& control);
size_t toShownOffset(const dom::Element& control, size_t offset);
size_t fromShownOffset(const dom::Element& control, size_t shown);

// Where the cursor is for an offset, on the page. The box is the control's own.
gfx::Rect caretIn(const Placed& control, size_t offset);
size_t offsetIn(const Placed& control, float x, float y);
// Calls visit(rect) for each part of the text between two offsets.
template <typename Visit>
void eachSelected(const Placed& control, size_t from, size_t to, Visit visit);

// Moves everything within the box.
void shiftContents(Box& box, float dx, float dy);

// ---- Details ----

// The distance from the start of the fragment to the character at a shown offset.
float distanceTo(const Fragment& f, uint32_t source);
// The character that begins or ends nearest to there, from the start of the fragment.
uint32_t sourceNear(const Fragment& f, float x);

template <typename Visit>
void eachSelected(const Placed& control, size_t from, size_t to, Visit visit) {
  const auto& e = *dom::asElement(control.box->node);
  const auto begin = static_cast<uint32_t>(toShownOffset(e, from));
  const auto end = static_cast<uint32_t>(toShownOffset(e, to));
  if (begin >= end) return;
  for (const Line& line : control.box->lines) {
    const float top = control.y + line.top;
    for (const Fragment& f : line.fragments) {
      if (!f.hasSource()) continue;
      const uint32_t a = std::max(begin, f.sourceBegin()), b = std::min(end, f.sourceEnd());
      if (a >= b) continue;
      const float x1 = distanceTo(f, a), x2 = distanceTo(f, b);
      visit(gfx::Rect{control.x + f.rect.x + std::min(x1, x2), top, std::abs(x2 - x1), line.height});
    }
    // An empty line, or its end, that is selected along with the next one.
    if (line.sourceEnd >= begin && line.sourceEnd < end && line.endsHard) {
      const gfx::Rect r = caretIn(control, fromShownOffset(e, line.sourceEnd));
      visit(gfx::Rect{r.x, top, 4, line.height});
    }
  }
}

}  // namespace twb::layout
