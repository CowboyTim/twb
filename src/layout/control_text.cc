#include "layout/control_text.h"

#include <cmath>
#include <limits>

#include "dom/forms.h"

namespace twb::layout {
namespace {

constexpr std::string_view kDot = "\u2022";

bool isContinuation(char c) { return (static_cast<uint8_t>(c) & 0xC0) == 0x80; }

}  // namespace

std::string shownText(const dom::Element& control) {
  std::string value = dom::textOf(control);
  if (!dom::isInput(control, dom::InputType::Password)) return value;
  std::string out;
  for (const char c : value) {
    if (!isContinuation(c)) out += kDot;
  }
  return out;
}

size_t toShownOffset(const dom::Element& control, size_t offset) {
  if (!dom::isInput(control, dom::InputType::Password)) return offset;
  const std::string value = dom::textOf(control);
  size_t characters = 0;
  for (size_t i = 0; i < std::min(offset, value.size()); ++i) characters += !isContinuation(value[i]);
  return characters * kDot.size();
}

size_t fromShownOffset(const dom::Element& control, size_t shown) {
  if (!dom::isInput(control, dom::InputType::Password)) return shown;
  const std::string value = dom::textOf(control);
  size_t characters = shown / kDot.size(), at = 0;
  for (; at < value.size() && characters > 0; --characters) {
    ++at;
    while (at < value.size() && isContinuation(value[at])) ++at;
  }
  return at;
}

float distanceTo(const Fragment& f, uint32_t source) {
  if (f.rtl) {
    float x = f.rect.w;
    for (auto g = f.shaped.glyphs.rbegin(); g != f.shaped.glyphs.rend(); ++g) {
      if (f.sourceAt(g->cluster) >= source) return x;
      x -= g->advance;
    }
    return 0;
  }
  float x = 0;
  for (const gfx::ShapedGlyph& g : f.shaped.glyphs) {
    if (f.sourceAt(g.cluster) >= source) return x;
    x += g.advance;
  }
  return x;
}

namespace {

// Calls visit(source, x) for each place in there that a cursor can be at.
template <typename Visit>
void eachPlace(const Fragment& f, Visit visit) {
  const auto& glyphs = f.shaped.glyphs;
  float at = f.rtl ? f.rect.w : 0;
  for (size_t i = 0; i < glyphs.size(); ++i) {
    const gfx::ShapedGlyph& g = glyphs[f.rtl ? glyphs.size() - 1 - i : i];
    // The first of several that stand for the same character has its edge.
    visit(f.sourceAt(g.cluster), at);
    at += f.rtl ? -g.advance : g.advance;
  }
  visit(f.sourceEnd(), at);
}

}  // namespace

uint32_t sourceNear(const Fragment& f, float x) {
  uint32_t best = f.sourceBegin();
  float distance = std::numeric_limits<float>::max();
  eachPlace(f, [&](uint32_t source, float at) {
    if (std::abs(x - at) >= distance) return;
    distance = std::abs(x - at);
    best = source;
  });
  return best;
}

gfx::Rect caretIn(const Placed& control, size_t offset) {
  const Box& box = *control.box;
  const auto& e = *dom::asElement(box.node);
  const auto shown = static_cast<uint32_t>(toShownOffset(e, offset));
  const Line* line = nullptr;
  for (const Line& l : box.lines) {
    if (!line || l.sourceBegin <= shown) line = &l;
  }
  if (!line) return {control.x + box.contentX(), control.y + box.contentY(), 1, box.style->fontSize * 1.2f};
  const Fragment* last = nullptr;
  for (const Fragment& f : line->fragments) {
    if (!f.hasSource()) continue;
    if (shown >= f.sourceBegin() && shown <= f.sourceEnd()) {
      // Where two meet, the second one has the character after the cursor.
      last = &f;
      if (shown < f.sourceEnd()) break;
    }
  }
  const float x = last ? last->rect.x + distanceTo(*last, shown) : line->startX;
  return {control.x + x, control.y + line->top, 1, line->height};
}

size_t offsetIn(const Placed& control, float x, float y) {
  const Box& box = *control.box;
  const auto& e = *dom::asElement(box.node);
  if (box.lines.empty()) return 0;
  const Line* line = &box.lines.back();
  for (const Line& l : box.lines) {
    if (y < control.y + l.top + l.height) {
      line = &l;
      break;
    }
  }
  uint32_t best = line->sourceBegin;
  float distance = std::numeric_limits<float>::max();
  const auto consider = [&](uint32_t source, float at) {
    if (std::abs(x - at) >= distance) return;
    distance = std::abs(x - at);
    best = source;
  };
  for (const Fragment& f : line->fragments) {
    if (!f.hasSource()) continue;
    const float left = control.x + f.rect.x;
    eachPlace(f, [&](uint32_t source, float at) { consider(source, left + at); });
  }
  return fromShownOffset(e, best);
}

void shiftContents(Box& box, float dx, float dy) {
  for (Line& line : box.lines) {
    line.top += dy;
    line.baseline += dy;
    line.startX += dx;
    for (Fragment& f : line.fragments) {
      f.rect = f.rect.translated(dx, dy);
      f.baseline += dy;
      if (f.kind == Fragment::Kind::Atomic) {
        f.box->x += dx;
        f.box->y += dy;
      }
    }
  }
  for (auto* list : {&box.blocks, &box.floats}) {
    for (Box* b : *list) {
      b->x += dx;
      b->y += dy;
    }
  }
}

}  // namespace twb::layout
