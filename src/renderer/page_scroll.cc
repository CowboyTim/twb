// Moving the page, and the contents of elements.

#include <algorithm>
#include <cmath>

#include "base/strings.h"
#include "dom/forms.h"
#include "renderer/page.h"
#include "url/url.h"

namespace twb::renderer {

using dom::Element;

namespace {

// Whole device pixels, so that text looks the same everywhere.
float snapped(float p, float scale) { return std::round(p * scale) / scale; }

// How far to go so that [at, at + size] is within [0, room].
float missing(Page::Edge edge, float at, float size, float room) {
  switch (edge) {
    case Page::Edge::Same: return 0;
    case Page::Edge::Start: return at;
    case Page::Edge::Center: return at - (room - size) / 2;
    case Page::Edge::End: return at + size - room;
    case Page::Edge::Nearest: break;
  }
  if (at >= 0 && at + size <= room) return 0;
  if (at < 0 && at + size > room) return 0;
  return (at < 0) == (size <= room) ? at : at + size - room;
}

std::string percentDecoded(const std::string& s) {
  const auto digit = [](char c) {
    return c >= '0' && c <= '9'   ? c - '0'
           : c >= 'a' && c <= 'f' ? c - 'a' + 10
           : c >= 'A' && c <= 'F' ? c - 'A' + 10
                                  : -1;
  };
  std::string out;
  for (size_t i = 0; i < s.size(); ++i) {
    if (s[i] == '%' && i + 2 < s.size() && digit(s[i + 1]) >= 0 && digit(s[i + 2]) >= 0) {
      out += static_cast<char>(digit(s[i + 1]) * 16 + digit(s[i + 2]));
      i += 2;
    } else {
      out += s[i];
    }
  }
  return out;
}

}  // namespace

void Page::moveTo(float x, float y) {
  if (!layout_) return;
  const css::Viewport v = cssViewport();
  // Whole device pixels, so that text looks the same everywhere.
  const auto snap = [&](float p) { return std::round(p * v.scale) / v.scale; };
  x = snap(std::clamp(x, 0.f, std::max(0.f, layout_->width() - v.width)));
  y = snap(std::clamp(y, 0.f, std::max(0.f, layout_->height() - v.height)));
  layout_->scrollPage(x, y);
  if (x == scrollX_ && y == scrollY_) return;
  scrollX_ = x;
  scrollY_ = y;
  needsPaint_ = true;
  host_.scheduleFrame();
  hoverIsOld_ = true;
  tellScrolled(nullptr);
}

bool Page::scrollToFragment(const std::string& fragment) {
  if (!layout_) return false;
  const std::string decoded = percentDecoded(fragment);
  const dom::Element* target = document_.elementById(fragment);
  if (!target) target = document_.elementById(decoded);
  for (const dom::Node* n = document_.firstChild(); n && !target; n = n->next(&document_)) {
    const dom::Element* e = dom::asElement(n);
    const std::string* name = e && e->isHtml("a") ? e->attribute("name") : nullptr;
    if (name && *name == decoded) target = e;
  }
  if (target) {
    const auto bounds = layout_->boundsOf(*target);
    if (bounds) reveal(*target, Edge::Same, Edge::Start);
    return bounds.has_value();
  }
  if (!decoded.empty() && toAsciiLower(decoded) != "top") return false;
  moveTo(scrollX_, 0);
  return true;
}

void Page::scrollLater(float x, float y) {
  if (x > 0 || y > 0) scrollGoal_ = {x, y};
}

// Events are sent once for all that happens in a task.
void Page::tellScrolled(Element* e) {
  if (!context_) return;
  if (std::find(scrolled_.begin(), scrolled_.end(), e) != scrolled_.end()) return;
  scrolled_.push_back(e);
  if (scrolled_.size() > 1) return;
  context_->post([this] {
    for (Element* one : std::exchange(scrolled_, {})) {
      for (const char* type : {"scroll", "scrollend"}) {
        if (one) {
          if (one->isConnected()) send(type, *one, false);
        } else {
          send(type, document_, true);
        }
      }
    }
  });
}

// ---- Elements ----

bool Page::moveContents(Element& e, float x, float y) {
  if (!layout_) return false;
  bool hasMoved = false;
  if (dom::isTextControl(e)) {
    dom::ControlState& c = e.control();
    const auto before = std::pair(c.scrollX, c.scrollY);
    std::tie(c.scrollX, c.scrollY) = layout_->scrollControl(e, x, y);
    hasMoved = before != std::pair(c.scrollX, c.scrollY);
    scrolledControls_.insert(&e);
  } else {
    const float s = cssViewport().scale;
    hasMoved = layout_->scrollTo(e, snapped(x, s), snapped(y, s));
    const auto now = layout_->scrollOf(e);
    if (now && (now->x != 0 || now->y != 0)) {
      scrolls_[&e] = {now->x, now->y};
    } else {
      scrolls_.erase(&e);
    }
  }
  if (!hasMoved) return false;
  needsPaint_ = true;
  hoverIsOld_ = true;
  host_.scheduleFrame();
  tellScrolled(&e);
  return true;
}

// After a new layout, in which everything is at its start.
void Page::restoreScroll() {
  for (auto it = scrolls_.begin(); it != scrolls_.end();) {
    auto& [e, at] = *it;
    const bool isThere = e->isConnected() && layout_->scrollOf(*e);
    if (isThere) {
      layout_->scrollTo(*e, at.first, at.second);
      const auto now = layout_->scrollOf(*e);
      if (now->x != at.first || now->y != at.second) tellScrolled(e);
      at = {now->x, now->y};
    }
    // What is not shown forgets where it was.
    it = isThere ? std::next(it) : scrolls_.erase(it);
  }
}

bool Page::scrollBy(const Element* from, float dx, float dy) {
  ensureLayout();
  if (!layout_) return false;
  if (from) {
    for (const Element* e : layout_->scrollersAround(*from)) {
      const auto s = layout_->scrollOf(*e);
      const float x = s->isForUsersX ? dx : 0, y = s->isForUsersY ? dy : 0;
      if ((x != 0 || y != 0) && moveContents(const_cast<Element&>(*e), s->x + x, s->y + y)) return true;
      if (((dx == 0) || s->staysX) && ((dy == 0) || s->staysY) && (s->isForUsersX || s->isForUsersY)) return true;
    }
  }
  hasScrolled_ = true;
  const auto [mayX, mayY] = layout_->pageScrolls();
  const float x = scrollX_, y = scrollY_;
  moveTo(x + (mayX ? dx : 0), y + (mayY ? dy : 0));
  return x != scrollX_ || y != scrollY_;
}

void Page::scrollTo(const Element& e, float x, float y) {
  ensureLayout();
  moveContents(const_cast<Element&>(e), x, y);
}

std::pair<float, float> Page::scrollPosition(const Element& e) {
  ensureLayout();
  if (dom::isTextControl(e)) return e.controlState() ? std::pair(e.controlState()->scrollX, e.controlState()->scrollY) : std::pair(0.f, 0.f);
  const auto s = layout_ ? layout_->scrollOf(e) : std::nullopt;
  return s ? std::pair(s->x, s->y) : std::pair(0.f, 0.f);
}

void Page::reveal(const Element& e, Edge x, Edge y) {
  ensureLayout();
  if (!layout_) return;
  // Sticky boxes count as where they are without that, for the innermost that scrolls.
  std::optional<std::pair<float, float>> stuck = layout_->stuckBy(e);
  const auto place = [&] {
    auto r = layout_->boundsOf(e);
    if (r && stuck) r = r->translated(-stuck->first, -stuck->second);
    stuck.reset();
    return r;
  };
  for (const Element* around : layout_->scrollersAround(e)) {
    if (around == &e) continue;
    const auto r = place();
    const layout::Layout::Found* f = layout_->find(*around);
    if (!r || !f) return;
    const layout::Box& b = *f->box;
    const float left = f->rect.x + b.borderWidth.left, top = f->rect.y + b.borderWidth.top;
    const float dx = missing(x, r->x - left, r->w, b.width - b.borderWidth.left - b.borderWidth.right);
    const float dy = missing(y, r->y - top, r->h, b.height - b.borderWidth.top - b.borderWidth.bottom);
    if (dx != 0 || dy != 0) moveContents(const_cast<Element&>(*around), b.scrollX + dx, b.scrollY + dy);
  }
  const auto r = place();
  const layout::Layout::Found* f = layout_->find(e);
  if (!r || (f && f->isFixed)) return;
  const css::Viewport v = cssViewport();
  moveTo(scrollX_ + missing(x, r->x - scrollX_, r->w, v.width), scrollY_ + missing(y, r->y - scrollY_, r->h, v.height));
}

void Page::scrollIntoView(const Element& e, bindings::ScrollTo x, bindings::ScrollTo y) {
  hasScrolled_ = true;
  const auto edge = [](bindings::ScrollTo to) {
    using To = bindings::ScrollTo;
    return to == To::Start ? Edge::Start : to == To::Center ? Edge::Center : to == To::End ? Edge::End : Edge::Nearest;
  };
  reveal(e, edge(x), edge(y));
}

}  // namespace twb::renderer
