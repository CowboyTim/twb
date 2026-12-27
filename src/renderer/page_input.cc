// What the user does with a page.

#include <algorithm>
#include <cmath>
#include <functional>
#include <span>

#include "base/strings.h"
#include "bindings/form_util.h"
#include "bindings/glue.h"
#include "csp/sandbox.h"
#include "dom/editing.h"
#include "renderer/child_frame.h"
#include "renderer/data_url.h"
#include "renderer/page.h"
#include "renderer/text_edit.h"

namespace twb::renderer {
namespace {

using bindings::Id;
using dom::Element;
using ipc::Key;
using js::Value;

constexpr float kLineStep = 40;

// In the tree that is shown, as all that has to do with the pointer.
bool isInside(const dom::Node& node, const dom::Node& ancestor) {
  for (const dom::Node* n = &node; n; n = n->flatParent()) {
    if (n == &ancestor) return true;
  }
  return false;
}

template <typename Test>
Element* closest(Element* e, Test test) {
  while (e && !test(*e)) e = e->flatParent();
  return e;
}

// A control that does not react to anything, or null.
Element* disabledAround(Element& e) {
  return closest(&e, [](const Element& p) { return dom::isListed(p) && !p.isHtml("fieldset") && dom::isDisabled(p); });
}

bool isLink(const Element& e) { return dom::linkAddress(e) != nullptr; }

// The one that opens and closes its <details>.
bool isActiveSummary(const Element& e) {
  const Element* details = e.parentElement();
  if (!e.isHtml("summary") || !details || !details->isHtml("details")) return false;
  const Element* first = details->firstElementChild();
  while (first && !first->isHtml("summary")) first = first->nextElement();
  return first == &e;
}

std::optional<int> tabIndexOf(const Element& e) {
  const std::string* text = e.attribute("tabindex");
  const auto n = text ? dom::parseNumber(*text) : std::nullopt;
  return n && std::abs(*n) < 1e6 ? std::optional(static_cast<int>(*n)) : std::nullopt;
}

std::string utf8Of(uint32_t c) {
  std::string out;
  if (c < 0x80) return {static_cast<char>(c)};
  if (c < 0x800) return {static_cast<char>(0xC0 | c >> 6), static_cast<char>(0x80 | (c & 63))};
  if (c < 0x10000) {
    return {static_cast<char>(0xE0 | c >> 12), static_cast<char>(0x80 | (c >> 6 & 63)), static_cast<char>(0x80 | (c & 63))};
  }
  return {static_cast<char>(0xF0 | (c >> 18 & 7)), static_cast<char>(0x80 | (c >> 12 & 63)),
          static_cast<char>(0x80 | (c >> 6 & 63)), static_cast<char>(0x80 | (c & 63))};
}

struct KeyNames {
  Key key;
  const char *name, *code;
  int number;  // keyCode
};
constexpr KeyNames kKeys[] = {
    {Key::Space, " ", "Space", 32},           {Key::Enter, "Enter", "Enter", 13},
    {Key::Escape, "Escape", "Escape", 27},    {Key::Tab, "Tab", "Tab", 9},
    {Key::Backspace, "Backspace", "Backspace", 8}, {Key::Delete, "Delete", "Delete", 46},
    {Key::Up, "ArrowUp", "ArrowUp", 38},      {Key::Down, "ArrowDown", "ArrowDown", 40},
    {Key::Left, "ArrowLeft", "ArrowLeft", 37}, {Key::Right, "ArrowRight", "ArrowRight", 39},
    {Key::PageUp, "PageUp", "PageUp", 33},    {Key::PageDown, "PageDown", "PageDown", 34},
    {Key::Home, "Home", "Home", 36},          {Key::End, "End", "End", 35},
    {Key::F5, "F5", "F5", 116},               {Key::F6, "F6", "F6", 117}};

struct KeyDescription {
  std::string name, code;
  int number = 0;
};
KeyDescription describe(const ipc::KeyPressed& m) {
  for (const KeyNames& k : kKeys) {
    if (k.key == m.key) return {k.name, k.code, k.number};
  }
  const uint32_t c = m.character;
  if (c >= 'a' && c <= 'z') {
    const char upper = static_cast<char>(c - 32);
    return {std::string(1, m.shift ? upper : static_cast<char>(c)), std::string("Key") + upper, upper};
  }
  if (c >= '0' && c <= '9') return {utf8Of(c), std::string("Digit") + static_cast<char>(c), static_cast<int>(c)};
  return {c ? utf8Of(c) : "Unidentified", "", 0};
}

// The next option in this direction that can be chosen, or `from`.
int optionBeside(const Element& select, int from, int step) {
  const auto options = dom::optionsOf(select);
  for (int i = from + step; i >= 0 && i < static_cast<int>(options.size()); i += step) {
    if (!dom::isDisabled(*options[static_cast<size_t>(i)])) return i;
  }
  return from;
}

int indexOf(const Element& select, const Element& option) {
  const auto options = dom::optionsOf(select);
  const auto it = std::find(options.begin(), options.end(), &option);
  return it == options.end() ? -1 : static_cast<int>(it - options.begin());
}

}  // namespace

// ---- Events ----

bool Page::send(const char* type, dom::Node& target, bool bubbles, bool cancelable) {
  return !context_ || context_->fire(target, type, bubbles, cancelable);
}

bool Page::sendMouse(const char* type, dom::Node& target, const ipc::PointerEvent& m, bool bubbles, dom::Node* related) {
  if (!context_) return true;
  const bindings::Context::Entry entry(*context_);
  const double s = static_cast<double>(cssViewport().scale);
  const Value x = Value::number(static_cast<double>(m.x) / s), y = Value::number(static_cast<double>(m.y) / s);
  const int button = m.button == ipc::PointerButton::Middle ? 1 : m.button == ipc::PointerButton::Right ? 2 : 0;
  const std::string_view name = type;
  const bool isPointer = name.starts_with("pointer") || name == "click" || name == "auxclick" || name == "contextmenu";
  const bool counts = name == "click" || name == "dblclick" || name == "mousedown" || name == "mouseup";
  return context_->dispatch(
      *context_->event(isPointer ? Id::PointerEvent : Id::MouseEvent, type, bubbles, bubbles,
                       {{"clientX", x},
                        {"clientY", y},
                        {"screenX", x},
                        {"screenY", y},
                        {"button", button},
                        {"buttons", Value::number(buttons_)},
                        {"ctrlKey", m.ctrl},
                        {"shiftKey", m.shift},
                        {"detail", counts ? static_cast<int>(clicks_) : 0},
                        {"relatedTarget", bindings::toJs(*context_, related)}}),
      target);
}

bool Page::sendKey(const char* type, const ipc::KeyPressed& m, const std::string& text) {
  if (!context_) return true;
  const bindings::Context::Entry entry(*context_);
  dom::Node* target = focused();
  if (!target) target = document_.body();
  if (!target) target = &document_;
  KeyDescription k = describe(m);
  const bool isPress = !text.empty();
  if (isPress && m.key != Key::Enter) k.name = text;
  uint32_t character = 0;
  if (isPress) {
    const auto b = static_cast<uint8_t>(text[0]);
    character = b < 0x80 ? b : b < 0xE0 ? b & 31 : b < 0xF0 ? b & 15 : b & 7;
    for (size_t i = 1; i < text.size() && (text[i] & 0xC0) == 0x80; ++i) character = character << 6 | (text[i] & 63);
  }
  return context_->dispatch(
      *context_->event(Id::KeyboardEvent, type, true, true,
                       {{"key", context_->vm().string(k.name)},
                        {"code", context_->vm().string(k.code)},
                        {"ctrlKey", m.ctrl},
                        {"shiftKey", m.shift},
                        {"altKey", m.alt},
                        {"repeat", m.isRepeat},
                        {"charCode", Value::number(character)},
                        {"keyCode", isPress ? Value::number(character) : Value(k.number)}}),
      *target);
}

bool Page::sendInput(const char* type, Element& target, const char* inputType, const std::string& data) {
  if (!context_) return true;
  const bindings::Context::Entry entry(*context_);
  return context_->dispatch(
      *context_->event(Id::InputEvent, type, true, std::string_view(type) == "beforeinput",
                       {{"inputType", context_->vm().string(std::string(inputType))},
                        {"data", data.empty() ? Value::null() : Value(context_->vm().string(data))}}),
      target);
}

void Page::sendFocus(const char* type, Element& target, bool bubbles, Element* related) {
  if (!context_) return;
  const bindings::Context::Entry entry(*context_);
  context_->dispatch(*context_->event(Id::FocusEvent, type, bubbles, false,
                                      {{"relatedTarget", bindings::toJs(*context_, related)}}),
                     target);
}

// ---- Pointer ----

const Element* Page::linkAround(const dom::Node* node) {
  if (dom::isInEditing(node)) return nullptr;  // that is text to edit
  for (; node; node = node->flatParent()) {
    const Element* e = dom::asElement(node);
    if (e && isLink(*e)) return e;
  }
  return nullptr;
}

void Page::setInteraction(const css::Interaction& next) {
  if (next.hover == interaction_.hover && next.active == interaction_.active) return;
  interaction_ = next;
  styles_.setInteraction(next);
  if (styles_.dependsOnHover()) changed();
}

void Page::updateHover() {
  css::Interaction next = interaction_;
  next.hover = nullptr;
  ipc::Cursor cursor = ipc::Cursor::Default;
  if (layout_ && pointer_) {
    const float s = cssViewport().scale;
    const auto hit = layout_->nodeAt(pointer_->first / s + scrollX_, pointer_->second / s + scrollY_, scrollX_, scrollY_);
    const Element* e = dom::asElement(hit.node);
    next.hover = e || !hit.node ? e : hit.node->flatParent();
    switch (hit.cursor) {
      case css::Cursor::Auto:
        cursor = linkAround(hit.node)                                         ? ipc::Cursor::Pointer
                 : dom::asText(hit.node) || (e && dom::isTextControl(*e)) ? ipc::Cursor::Text
                                                                          : ipc::Cursor::Default;
        break;
      case css::Cursor::Pointer: cursor = ipc::Cursor::Pointer; break;
      case css::Cursor::Text: cursor = ipc::Cursor::Text; break;
      default: break;
    }
  }
  // In a frame, its document decides; and one there only while the pointer is in it.
  const bool isMine = pointer_ ? !childOf(next.hover) && !framePressed_ : isOutermost();
  if (isMine && cursor != tab_->cursor) host_.setCursor(tab_->cursor = cursor);
  setInteraction(next);
}

Element* Page::elementUnderPointer() const {
  // Nodes stay until the next layout, even those that a script has removed.
  auto* e = const_cast<Element*>(interaction_.hover);
  return e && e->isConnected() ? e : nullptr;
}

void Page::movePointer(Element* to, const ipc::PointerEvent& m) {
  Element* const from = std::exchange(pointerTarget_, to);
  if (from == to || !context_) return;
  if (from && from->isConnected()) {
    sendMouse("pointerout", *from, m, true, to);
    sendMouse("mouseout", *from, m, true, to);
    for (Element* e = from; e && !(to && isInside(*to, *e)); e = e->flatParent()) sendMouse("mouseleave", *e, m, false, to);
  }
  if (!to) return;
  sendMouse("pointerover", *to, m, true, from);
  sendMouse("mouseover", *to, m, true, from);
  std::vector<Element*> entered;
  for (Element* e = to; e && !(from && isInside(*from, *e)); e = e->flatParent()) entered.push_back(e);
  for (size_t i = entered.size(); i-- > 0;) sendMouse("mouseenter", *entered[i], m, false, from);
}

void Page::passPointer(ChildFrame& to, ipc::PointerEvent m) {
  Page* const page = to.page();
  if (!page) return;
  const gfx::Rect area = to.area();
  m.x -= area.x;
  m.y -= area.y;
  page->onPointer(m);
}

// Its document will not hear of the pointer any more.
void Page::pointerGone() {
  if (ChildFrame* c = childOf(std::exchange(frameHovered_, nullptr)); c && c->page()) c->page()->pointerGone();
  framePressed_ = nullptr;
  pointer_.reset();
}

void Page::onPointer(const ipc::PointerEvent& m) {
  if (m.action == ipc::PointerAction::Press || m.action == ipc::PointerAction::Release) {
    lastAction_ = Clock::now();
    tab_->isUsed = true;
  }
  // Until the button is released, all goes to where it was pressed.
  if (ChildFrame* c = childOf(framePressed_); c && m.action != ipc::PointerAction::Leave) {
    pointer_ = {m.x, m.y};
    if (m.action == ipc::PointerAction::Release) framePressed_ = nullptr;
    passPointer(*c, m);
    return afterTask();
  }
  const auto leaveFrame = [&](const Element* next) {
    if (frameHovered_ == next) return;
    ChildFrame* const c = childOf(std::exchange(frameHovered_, nullptr));
    ipc::PointerEvent leave = m;
    leave.action = ipc::PointerAction::Leave;
    if (c) passPointer(*c, leave);
  };
  if (m.action == ipc::PointerAction::Leave) {
    leaveFrame(nullptr);
    pointer_.reset();
    movePointer(nullptr, m);
    updateHover();
    return afterTask();
  }
  pointer_ = {m.x, m.y};
  updateHover();
  Element* const target = elementUnderPointer();
  ChildFrame* const frame = drag_ == Drag::None && !pressTarget_ ? childOf(target) : nullptr;
  leaveFrame(frame ? target : nullptr);
  movePointer(target, m);
  if (frame && childOf(target) == frame) {
    frameHovered_ = target;
    if (m.action == ipc::PointerAction::Press) {
      if (overlay_.list || overlay_.control) closeOverlay();
      focus(target, false);
      if (childOf(target) != frame) return afterTask();
      framePressed_ = target;
    }
    passPointer(*frame, m);
    return afterTask();
  }
  switch (m.action) {
    case ipc::PointerAction::Move:
      if (target && !disabledAround(*target)) {
        sendMouse("pointermove", *target, m);
        sendMouse("mousemove", *target, m);
      }
      drag();
      if (Element* option = overlay_.list && target ? closest(target, [](const Element& e) { return e.isHtml("option"); }) : nullptr) {
        if (const int i = indexOf(*overlay_.list, *option); i >= 0 && !dom::isDisabled(*option)) highlight(i);
      }
      break;
    case ipc::PointerAction::Press:
      if (target) press(*target, m);
      break;
    case ipc::PointerAction::Release: release(target, m); break;
    default: break;
  }
  afterTask();
}

void Page::press(Element& target, const ipc::PointerEvent& m) {
  wasPointerLast_ = true;
  buttons_ |= m.button == ipc::PointerButton::Left ? 1 : m.button == ipc::PointerButton::Right ? 2 : 4;
  clicks_ = m.clicks;
  pressTarget_ = nullptr;
  if (overlay_.control) closeOverlay();
  if (overlay_.list) {
    const Element* list = overlay_.list;
    const Element* option = closest(&target, [](const Element& e) { return e.isHtml("option"); });
    if (option && indexOf(*list, *option) >= 0) return;  // chosen when the button is released
    closeOverlay();
    if (&target == list) return;
  }
  scrollsWith_ = &target;
  if (m.button == ipc::PointerButton::Left && pressThumb()) return;
  if (disabledAround(target)) return;
  pressTarget_ = &target;
  css::Interaction next = interaction_;
  next.active = &target;
  setInteraction(next);
  // Both are sent, whatever the first one's listeners say.
  bool isAllowed = sendMouse("pointerdown", target, m);
  isAllowed &= sendMouse("mousedown", target, m);
  if (m.button == ipc::PointerButton::Right) sendMouse("contextmenu", target, m);
  if (!isAllowed || !target.isConnected()) return;
  ensureLayout();  // a listener may have changed something
  focus(closest(&target, [this](const Element& e) { return isFocusable(e); }), false);
  if (m.button != ipc::PointerButton::Left) return;
  Element* const control = closest(&target, [](const Element& e) {
    return dom::isTextControl(e) || e.isHtml("select") || dom::isInput(e, dom::InputType::Range);
  });
  if (!control) return pressText(target, m);
  if (!control->isConnected() || dom::isDisabled(*control)) return;
  if (dom::isTextControl(*control)) {
    document_.selection().clear();
    ensureLayout();
    const float s = cssViewport().scale;
    const auto at = layout_->textOffsetAt(*control, m.x / s + scrollX_, m.y / s + scrollY_);
    if (!at) return;
    if (m.clicks == 2) {
      TextEdit(*control).selectWord(*at);
    } else if (m.clicks > 2) {
      TextEdit(*control).selectLine(*at);
    } else {
      moveCursor(*control, *at, m.shift);
      drag_ = Drag::Text;
      dragged_ = control;
    }
    if (context_) context_->controlSelected(*control);
    cursorX_.reset();
    needsPaint_ = true;
    scheduleFrame();
  } else if (control->isHtml("select")) {
    if (dom::isDropDown(*control)) return openList(*control);
    if (Element* option = closest(&target, [](const Element& e) { return e.isHtml("option"); })) clickOption(*option, m);
  } else {
    drag_ = Drag::Range;
    dragged_ = control;
    drag();
  }
}

// On a scrollbar rather than on what is below it.
bool Page::pressThumb() {
  ensureLayout();
  const float s = cssViewport().scale, x = pointer_->first / s, y = pointer_->second / s;
  if (const auto page = pageThumb(); page && x >= page->x - 2 && x < page->right() + 2 && y >= page->y && y < page->bottom()) {
    thumb_ = {nullptr, true, (layout_->height() - cssViewport().height) / std::max(1.f, cssViewport().height - page->h - 4)};
    thumbFrom_ = {y, scrollY_};
    dragged_ = document_.documentElement();
  } else if (const auto t = layout_->thumbAt(x + scrollX_, y + scrollY_, scrollX_, scrollY_)) {
    const auto at = scrollPosition(*t->element);
    thumb_ = *t;
    thumbFrom_ = t->isVertical ? std::pair(y, at.second) : std::pair(x, at.first);
    dragged_ = const_cast<Element*>(t->element);
  } else {
    return false;
  }
  drag_ = Drag::Thumb;
  return true;
}

void Page::dragThumb(float x, float y) {
  const float to = thumbFrom_.second + ((thumb_.isVertical ? y : x) - thumbFrom_.first) * thumb_.factor;
  hasScrolled_ = true;
  if (!thumb_.element) return moveTo(scrollX_, to);
  const auto at = scrollPosition(*dragged_);
  moveContents(*dragged_, thumb_.isVertical ? at.first : to, thumb_.isVertical ? to : at.second);
}

void Page::drag() {
  if (drag_ == Drag::None || !pointer_ || !dragged_ || !dragged_->isConnected()) return;
  ensureLayout();
  const float s = cssViewport().scale, x = pointer_->first / s + scrollX_, y = pointer_->second / s + scrollY_;
  if (drag_ == Drag::Range) return setRange(*dragged_, x);
  if (drag_ == Drag::Thumb) return dragThumb(x - scrollX_, y - scrollY_);
  if (drag_ == Drag::Select) return dragSelection(x - scrollX_, y - scrollY_);
  if (const auto at = layout_->textOffsetAt(*dragged_, x, y)) moveCursor(*dragged_, *at, true);
}

void Page::release(Element* target, const ipc::PointerEvent& m) {
  buttons_ &= ~(m.button == ipc::PointerButton::Left ? 1u : m.button == ipc::PointerButton::Right ? 2u : 4u);
  Element* const from = std::exchange(pressTarget_, nullptr);
  const Drag dragEnded = std::exchange(drag_, Drag::None);
  Element* const dragged = std::exchange(dragged_, nullptr);
  css::Interaction next = interaction_;
  next.active = nullptr;
  setInteraction(next);
  if (overlay_.list && target) {
    Element* option = closest(target, [](const Element& e) { return e.isHtml("option"); });
    Element& list = const_cast<Element&>(*overlay_.list);
    if (const int i = option ? indexOf(list, *option) : -1; i >= 0) return choose(list, i);
  }
  if (target && !disabledAround(*target)) {
    sendMouse("pointerup", *target, m);
    sendMouse("mouseup", *target, m);
  }
  if (dragEnded == Drag::Range && dragged->isConnected()) controlChanged(*dragged, false, true);
  if (!from || !target || !from->isConnected()) return;
  // Pressed on one and released on another: they mean what is around both.
  Element* const clicked = closest(target, [&](const Element& e) { return isInside(*from, e); });
  if (!clicked || disabledAround(*clicked)) return;
  if (m.button == ipc::PointerButton::Left) {
    click(*clicked, m);
    if (clicks_ == 2 && clicked->isConnected()) sendMouse("dblclick", *clicked, m);
  } else if (m.button == ipc::PointerButton::Middle && sendMouse("auxclick", *clicked, m)) {
    if (const Element* link = linkAround(clicked)) follow(*link, true);
  }
}

bool Page::onWheel(const ipc::WheelEvent& m) {
  Element* const target = elementUnderPointer();
  if (ChildFrame* c = childOf(target); c && c->page() && !overlay_.list) {
    const gfx::Rect area = c->area();
    ipc::WheelEvent inner = m;
    inner.x -= area.x;
    inner.y -= area.y;
    if (c->page()->onWheel(inner)) return true;
  }
  if (target && context_) {
    const bindings::Context::Entry entry(*context_);
    const double s = static_cast<double>(cssViewport().scale);
    const bool isAllowed = context_->dispatch(
        *context_->event(Id::WheelEvent, "wheel", true, true,
                         {{"clientX", Value::number(static_cast<double>(m.x) / s)},
                          {"clientY", Value::number(static_cast<double>(m.y) / s)},
                          {"deltaX", Value::number(static_cast<double>(m.dx))},
                          {"deltaY", Value::number(static_cast<double>(m.dy))}}),
        *target);
    if (!isAllowed) return true;
  }
  if (overlay_.list && layout_) {
    const float to = std::clamp(overlay_.listScroll + m.dy, 0.f, layout_->maxListScroll());
    if (to != std::exchange(overlay_.listScroll, to)) changed();
    afterTask();
    return true;
  }
  // Text within a control goes first, as long as there is more of it.
  if (target && target->isConnected() && dom::isTextControl(*target)) {
    ensureLayout();
    dom::ControlState& c = target->control();
    if (moveContents(*target, c.scrollX + m.dx, c.scrollY + m.dy)) return afterTask(), true;
  }
  const bool hasMoved = scrollBy(target && target->isConnected() ? target : nullptr, m.dx, m.dy);
  updateHover();
  afterTask();
  return hasMoved;
}

// ---- Clicks ----

void Page::click(Element& target, const ipc::PointerEvent& m, const char* type) {
  for (const Element* e = &target; e; e = e->flatParent()) {
    if (dom::isListed(*e) && !e->isHtml("fieldset") && dom::isDisabled(*e)) return;
  }
  opensTab_ = m.ctrl;
  if (context_) {
    sendMouse(type, target, m);
  } else if (Element* e = beforeClick(target)) {
    const float s = cssViewport().scale;
    afterClick(*e, false, true, m.x / s, m.y / s);
  }
  opensTab_ = false;
}

Element* Page::beforeClick(dom::Node& target) {
  Element* e = dom::asElement(&target);
  if (!e) e = target.flatParent();
  // A click in a shadow tree that is no part of a page still does what it does.
  for (; e; e = e->flatParent() ? e->flatParent() : e->parentElement()) {
    // A script can still tick a box that the user cannot.
    if (dom::isListed(*e) && !e->isHtml("fieldset") && dom::isDisabled(*e) && !dom::isCheckable(*e)) return nullptr;
    if (isLink(*e) || dom::isButton(*e) || dom::isCheckable(*e) || isActiveSummary(*e)) break;
    if (const Element* control = e->isHtml("label") ? dom::controlOfLabel(*e) : nullptr) {
      // A click on the control itself, such as the one that this leads to, is enough.
      if (control == &target || isInside(target, *control)) return nullptr;
      break;
    }
    if (e->isHtml("input")) break;  // a listener may make a button of it
    if (dom::isTextControl(*e) || e->isHtml("select")) return nullptr;
  }
  if (!e) return nullptr;
  Activation a{.element = e};
  if (dom::isCheckable(*e)) {
    a.wasChecked = dom::isChecked(*e);
    a.wasIndeterminate = e->controlState() && e->controlState()->isIndeterminate;
    const bool isRadio = dom::isInput(*e, dom::InputType::Radio);
    if (isRadio) {
      for (Element* r : dom::radioGroup(*e)) {
        if (dom::isChecked(*r)) a.checkedBefore = r;
      }
    }
    e->control().isIndeterminate = false;
    dom::setChecked(*e, isRadio || !a.wasChecked);
    changed();
  }
  activations_.push_back(a);
  return e;
}

void Page::afterClick(Element& e, bool isCancelled, bool isTrusted, float x, float y) {
  const Activation a = activations_.back();
  activations_.pop_back();
  if (dom::isCheckable(e)) {
    const bool isRadio = dom::isInput(e, dom::InputType::Radio);
    if (isCancelled) {
      dom::setChecked(e, a.wasChecked);
      if (a.checkedBefore) dom::setChecked(*a.checkedBefore, true);
      e.control().isIndeterminate = a.wasIndeterminate;
      changed();
    } else if (e.isConnected() && !(isRadio && a.wasChecked)) {
      controlChanged(e, true, true);
    }
    return;
  }
  if (isCancelled) return;
  if (dom::isListed(e) && dom::isDisabled(e)) return;  // since the click
  if (isLink(e)) return follow(e, isTrusted && opensTab_);
  if (e.isHtml("label")) {
    Element* control = dom::controlOfLabel(e);
    if (!control || dom::isDisabled(*control)) return;
    if (isTrusted) focus(control, false);
    return click(*control, {});
  }
  if (e.isHtml("summary")) {
    Element& details = *e.parentElement();
    if (details.hasAttribute("open")) {
      details.removeAttribute("open");
    } else {
      details.setAttribute(Atom("open"), "");
    }
    changed();
    send("toggle", details, false);
    return;
  }
  if (dom::isInput(e, dom::InputType::File)) return void(chooseFiles(e));
  Element* const form = dom::formOwner(e);
  if (!form || !form->isConnected()) return;
  if (dom::isSubmitButton(e)) {
    if (dom::isInput(e, dom::InputType::Image) && isTrusted) {
      const bindings::Metrics m = metrics(e);
      imageX_ = std::max(0.f, x - m.border.x);
      imageY_ = std::max(0.f, y - m.border.y);
    }
    sendForm(*form, &e);
    imageX_ = imageY_ = 0;
  } else if (dom::isInput(e, dom::InputType::Reset) || (e.isHtml("button") && equalsIgnoreAsciiCase(e.attributeOrEmpty("type"), "reset"))) {
    if (context_) return bindings::resetForm(*context_, *form);
    for (Element* c : dom::controlsOf(*form)) dom::resetControl(*c);
    changed();
  }
}

void Page::follow(const Element& link, bool inNewTab) {
  const std::string* const address = dom::linkAddress(link);
  const auto target = address ? url::Url::parse(*address, baseUrl_ ? &*baseUrl_ : nullptr) : std::nullopt;
  if (!target) return;
  const auto policy = hasWord(link.attributeOrEmpty("rel"), "noreferrer")
                          ? url::ReferrerPolicy::NoReferrer
                          : url::referrerPolicyFrom(link.attributeOrEmpty("referrerpolicy")).value_or(url::ReferrerPolicy::Default);
  if (const std::string* name = link.attribute("download"); name && download(*target, *name, policy)) return;
  const auto place = inNewTab ? newTab(ipc::LinkTarget::BackgroundTab) : placeFor(link.attributeOrEmpty("target"), true);
  if (place) open(*target, *place, false, policy);
}

bool Page::download(const url::Url& target, const std::string& name, url::ReferrerPolicy policy) {
  // Nothing is saved while the page is left; the link does nothing then.
  if (tab_->leaving > 0) return true;
  const std::string scheme = target.scheme();
  // Other origins decide themselves what is to be saved of theirs.
  const bool isOwn = target.isHttp() && target.origin() == origin() && origin() == tab_->origin;
  if (!isOwn && scheme != "blob" && scheme != "data") return false;
  if (sandbox_ & csp::kNoDownloads) {
    host_.console("error", "The sandbox of this frame forbids downloads.");
  } else if (isOwn) {
    host_.followLink({.url = target.href(), .referrerPolicy = effective(policy), .isDownload = true, .fileName = name.substr(0, 1000)});
  } else if (scheme == "data") {
    if (const auto data = parseDataUrl(target)) {
      host_.saveBytes(name, data->mimeType, {reinterpret_cast<const char*>(data->bytes.data()), data->bytes.size()});
    }
  } else if (const auto blob = context_ ? context_->blobAt(target.href(false)) : std::nullopt) {
    host_.saveBytes(name, blob->first, *blob->second);
  }
  return true;
}

// ---- Forms ----

void Page::sendForm(Element& form, Element* submitter) {
  if (context_) return bindings::requestSubmit(*context_, form, submitter);
  if (!form.hasAttribute("novalidate") && !(submitter && submitter->hasAttribute("formnovalidate"))) {
    for (Element* c : dom::controlsOf(form)) {
      if (dom::willValidate(*c) && !dom::validityOf(*c, {}).isValid()) return reportInvalid(*c);
    }
  }
  submit(form, submitter);
}

void Page::reportInvalid(Element& control) {
  focus(&control, false);
  ensureLayout();
  const auto bounds = layout_ ? layout_->boundsOf(control) : std::nullopt;
  if (!bounds) return;
  if (bounds->y < scrollY_ || bounds->bottom() > scrollY_ + cssViewport().height || !layout_->scrollersAround(control).empty()) reveal(control, Edge::Nearest, Edge::Center);
  const auto matcher = context_ ? bindings::patternMatcher(*context_) : dom::PatternMatcher();
  overlay_ = {.control = &control, .message = dom::validityOf(control, matcher).message};
  changed();
}

// Enter in a text field works as if the form's first button had been pressed.
void Page::submitImplicitly(Element& control) {
  commitText();
  Element* const form = dom::formOwner(control);
  if (!form) return;
  if (Element* button = dom::defaultButton(*form)) {
    if (!dom::isDisabled(*button)) click(*button, {});
    return;
  }
  const auto controls = dom::controlsOf(*form);
  const auto fields = std::count_if(controls.begin(), controls.end(),
                                    [](const Element* e) { return e->isHtml("input") && dom::isTextControl(*e); });
  if (fields <= 1) sendForm(*form, nullptr);
}

void Page::controlChanged(Element& control, bool isInput, bool isChange) {
  changed();
  if (isInput) send("input", control, true);
  if (isChange) send("change", control, true);
}

void Page::setRange(Element& range, float x) {
  const layout::Layout::Found* f = layout_ ? layout_->find(range) : nullptr;
  if (!f) return;
  // The knob is 14 pixels wide, and its middle follows the pointer.
  const float left = f->x + f->box->contentX() + 7, width = std::max(1.f, f->box->contentWidth() - 14);
  const std::string before = dom::valueOf(range);
  dom::setRangePosition(range, std::clamp(static_cast<double>((x - left) / width), 0.0, 1.0));
  if (dom::valueOf(range) != before) controlChanged(range, true, false);
}

// ---- Lists ----

void Page::openList(Element& select) {
  overlay_ = {.list = &select, .highlighted = dom::selectedIndex(select)};
  changed();
  ensureLayout();
  highlight(overlay_.highlighted);
}

void Page::closeOverlay() {
  overlay_ = {};
  changed();
}

void Page::highlight(int index) {
  if (!overlay_.list || !layout_) return;
  const auto area = layout_->overlayRect();
  const auto count = static_cast<float>(dom::optionsOf(*overlay_.list).size());
  float scroll = overlay_.listScroll;
  if (area && index >= 0 && count > 0 && layout_->maxListScroll() > 0) {
    // All rows are about as high as each other.
    const float row = (area->h + layout_->maxListScroll()) / count, top = row * static_cast<float>(index);
    scroll = std::clamp(scroll, std::min(top, top + row - area->h), std::max(0.f, top));
  }
  if (index == overlay_.highlighted && scroll == overlay_.listScroll) return;
  overlay_.highlighted = index;
  overlay_.listScroll = scroll;
  changed();
}

void Page::choose(Element& select, int index) {
  if (overlay_.list) closeOverlay();
  const auto options = dom::optionsOf(select);
  if (index < 0 || index >= static_cast<int>(options.size()) || dom::isDisabled(*options[static_cast<size_t>(index)])) return;
  if (index == dom::selectedIndex(select)) return;
  dom::select(select, index);
  controlChanged(select, true, true);
}

void Page::clickOption(Element& option, const ipc::PointerEvent& m) {
  Element* const select = dom::selectOf(option);
  if (!select || dom::isDisabled(option)) return;
  if (m.ctrl && select->hasAttribute("multiple")) {
    dom::setSelected(option, !dom::isSelected(option));
  } else {
    dom::select(*select, indexOf(*select, option));
  }
  controlChanged(*select, true, true);
}

bool Page::onSelectKey(Element& select, const ipc::KeyPressed& m) {
  if (m.ctrl) return false;
  const bool isOpen = overlay_.list == &select;
  const int count = static_cast<int>(dom::optionsOf(select).size());
  const int current = isOpen ? overlay_.highlighted : dom::selectedIndex(select);
  const auto go = [&](int to) {
    if (isOpen) {
      highlight(to);
    } else {
      choose(select, to);
    }
    return true;
  };
  if (m.alt && (m.key == Key::Down || m.key == Key::Up)) {
    if (isOpen) {
      closeOverlay();
    } else if (dom::isDropDown(select)) {
      openList(select);
    }
    return true;
  }
  switch (m.key) {
    case Key::Left:
    case Key::Up: return go(optionBeside(select, current, -1));
    case Key::Right:
    case Key::Down: return go(optionBeside(select, current, 1));
    case Key::Home:
    case Key::PageUp: return go(optionBeside(select, -1, 1));
    case Key::End:
    case Key::PageDown: return go(optionBeside(select, count, -1));
    case Key::Escape:
      if (isOpen) closeOverlay();
      return isOpen;
    case Key::Tab:
      if (isOpen) choose(select, current);
      return false;  // and on to the next control
    case Key::Enter:
    case Key::Space:
      if (isOpen) {
        choose(select, current);
      } else if (dom::isDropDown(select)) {
        openList(select);
      }
      return true;
    default: return false;
  }
}

// ---- Focus ----

// The first element in the host's shadow tree that can have the focus instead of it.
Element* Page::delegateOf(const Element& host) const {
  const dom::DocumentFragment* const shadow = host.shadowRoot();
  if (!shadow || !shadow->init().delegatesFocus) return nullptr;
  Element* first = nullptr;
  for (dom::Node* n = shadow->firstChild(); n; n = n->nextWithShadows(shadow)) {
    Element* e = dom::asElement(n);
    if (!e || (e->shadowRoot() && e->shadowRoot()->init().delegatesFocus) || !isFocusable(*e)) continue;
    if (e->hasAttribute("autofocus")) return e;
    if (!first) first = e;
  }
  return first;
}

bool Page::isFocusable(const Element& e) const {
  if (!e.isConnected() || dom::isDisabled(e)) return false;
  const bool isMeantTo = tabIndexOf(e) || isLink(e) || e.isHtml("button") || e.isHtml("select") || e.isHtml("textarea") ||
                         isActiveSummary(e) || childOf(&e) || dom::isEditingHost(&e) || (e.isHtml("input") && !dom::isInput(e, dom::InputType::Hidden));
  if (e.shadowRoot() && e.shadowRoot()->init().delegatesFocus) return layout_ && e.isConnected() && delegateOf(e);
  if (!isMeantTo || !layout_) return false;
  if (layout_->find(e)) return true;
  // One without any content has no box, but still is somewhere.
  if (e.ns() != dom::Namespace::Svg && !e.flatFirstChild() && e.flatParent() && layout_->find(*e.flatParent())) {
    const auto style = const_cast<Page*>(this)->style(e, std::nullopt);
    if (style && style->display == css::Display::Inline) return true;
  }
  // What is in a canvas is not seen, but stands for what is drawn on it.
  const Element* canvas = e.parentElement();
  while (canvas && !canvas->isHtml("canvas")) canvas = canvas->parentElement();
  return canvas && layout_->find(*canvas);
}

void Page::focus(Element* e, bool byKeyboard, bool byScript) {
  if (e) {
    ensureLayout();
    if (e->shadowRoot() && e->shadowRoot()->init().delegatesFocus) {
      if (focused() && dom::containsWithShadows(*e->shadowRoot(), *focused())) return;
      e = delegateOf(*e);
    }
    if (!e || !isFocusable(*e)) return;
  }
  Element* const before = focused();
  if (e == before) return;
  if (before) commitText();
  ChildFrame *const from = childOf(before), *const to = childOf(e);
  if (overlay_.list || overlay_.control) closeOverlay();
  focus_ = e;
  spacePressed_ = nullptr;
  cursorX_.reset();
  textAtFocus_ = e && dom::isTextControl(*e) ? dom::textOf(*e) : "";
  interaction_.focus = e;
  // A script that moves the focus goes on with what the user has begun.
  const bool goesOn = byScript && (before ? interaction_.showsFocus : !wasPointerLast_);
  interaction_.showsFocus = e && (byKeyboard || goesOn || dom::isTextControl(*e) || dom::isEditingHost(e));
  styles_.setInteraction(interaction_);
  if (e && byKeyboard) {
    if (e->isHtml("input") && dom::isTextControl(*e)) TextEdit(*e).selectAll();
    hasScrolled_ = true;
    const auto bounds = layout_->boundsOf(*e);
    const bool isBeyond = bounds && (bounds->y < scrollY_ || bounds->bottom() > scrollY_ + cssViewport().height);
    reveal(*e, Edge::Nearest, isBeyond ? Edge::Center : Edge::Nearest);
  }
  changed();
  if (from && from->page()) from->page()->focusChanged(false);
  if (to && to->page() && hasFocus()) to->page()->focusChanged(true);
  if (before) {
    sendFocus("blur", *before, false, e);
    sendFocus("focusout", *before, true, e);
  }
  if (context_ && e && (byKeyboard || byScript) && dom::isEditingHost(e)) startEditing(*e);
  if (e && focus_ == e) {
    sendFocus("focus", *e, false, before);
    sendFocus("focusin", *e, true, before);
  }
}

bool Page::hasFocus() const {
  if (isOutermost()) return true;
  ChildFrame& holder = *options_.holder;
  return holder.parent().focused() == &holder.element() && holder.parent().hasFocus();
}

// The document as a whole has got the focus, or lost it.
void Page::focusChanged(bool isHere) {
  if (!isHere) {
    commitText();
    if (overlay_.list || overlay_.control) closeOverlay();
  }
  needsPaint_ = true;
  scheduleFrame();
  if (ChildFrame* c = childOf(focused()); c && c->page()) return c->page()->focusChanged(isHere);
  if (context_) context_->fire(context_->window(), isHere ? "focus" : "blur");
}

bool Page::focusNext(bool isBackwards, bool isEntering) {
  ensureLayout();
  Element* const now = isEntering ? nullptr : focused();
  struct Stop {
    Element* element;
  };
  std::vector<Stop> stops;
  // What is in a shadow tree or a slot comes where the host or the slot is, in an
  // order of its own.
  const std::function<void(std::span<dom::Node* const>, int)> addScope = [&](std::span<dom::Node* const> tops, int depth) {
    struct Item {
      int index;
      Element* element;
      bool isStop;
    };
    std::vector<Item> items;
    for (dom::Node* top : tops) {
      for (dom::Node* n = top; n;) {
        Element* const e = dom::asElement(n);
        const bool isSlot = e && e->isHtml("slot") && e->shadowTree();
        const bool isOwner = e && (e->shadowRoot() || isSlot);
        dom::Node* const following = isOwner ? n->nextSkippingChildren(top) : n->next(top);
        n = following;
        if (!e) continue;
        const int index = tabIndexOf(*e).value_or(0);
        if (index < 0 && e != now) continue;
        const bool isHost = e->shadowRoot() && e->shadowRoot()->init().delegatesFocus;
        bool isStop = !isSlot && !isHost && isFocusable(*e);
        if (isStop && dom::isInput(*e, dom::InputType::Radio) && e != now) {
          // A group counts as one: the button that is chosen, or else the first.
          const auto group = dom::radioGroup(*e);
          const auto chosen = std::find_if(group.begin(), group.end(), [](const Element* r) { return dom::isChecked(*r); });
          if (chosen != group.end() ? *chosen != e : group.front() != e) isStop = false;
          if (now && std::find(group.begin(), group.end(), now) != group.end()) isStop = false;
        }
        if (isStop || isOwner) items.push_back({index > 0 ? index : INT32_MAX, e, isStop});
      }
    }
    std::stable_sort(items.begin(), items.end(), [](const Item& x, const Item& y) { return x.index < y.index; });
    constexpr int kMaxDepth = 100;
    for (const Item& item : items) {
      if (item.isStop) stops.push_back({item.element});
      if (depth >= kMaxDepth || (tabIndexOf(*item.element).value_or(0) < 0)) continue;
      std::vector<dom::Node*> inner;
      const auto addChildren = [&](const dom::Node& of) {
        for (dom::Node* n = of.firstChild(); n; n = n->nextSibling()) inner.push_back(n);
      };
      if (const dom::DocumentFragment* shadow = item.element->shadowRoot()) {
        addChildren(*shadow);
      } else if (item.element->isHtml("slot") && item.element->shadowTree()) {
        const auto assigned = item.element->assignedNodes();
        inner.assign(assigned.begin(), assigned.end());
        if (inner.empty()) addChildren(*item.element);
      }
      if (!inner.empty()) addScope(inner, depth + 1);
    }
  };
  dom::Node* const whole[] = {&document_};
  addScope(whole, 0);
  if (stops.empty()) return false;
  const auto at = std::find_if(stops.begin(), stops.end(), [&](const Stop& s) { return s.element == now; });
  if (!isOutermost() && at != stops.end() && at == (isBackwards ? stops.begin() : stops.end() - 1)) return false;
  Element* next = nullptr;
  if (at == stops.end()) {
    next = isBackwards ? stops.back().element : stops.front().element;
  } else if (isBackwards) {
    next = at == stops.begin() ? stops.back().element : (at - 1)->element;
  } else {
    next = at + 1 == stops.end() ? stops.front().element : (at + 1)->element;
  }
  focus(next, true);
  if (ChildFrame* c = childOf(next); c && c->page()) c->page()->focusNext(isBackwards, true);
  return true;
}

void Page::commitText() {
  Element* const e = focused();
  if (!e || !dom::isTextControl(*e) || !e->controlState() || !e->controlState()->isChangedByUser) return;
  std::string text = dom::textOf(*e);
  if (text == std::exchange(textAtFocus_, text)) return;
  send("change", *e, true);
}

// Tells the browser where text goes, for input methods and the keyboard.
std::pair<bool, gfx::Rect> Page::textInputPlace() {
  Element* const e = focused();
  if (ChildFrame* c = childOf(e)) {
    auto inner = c->page() ? c->page()->textInputPlace() : std::pair<bool, gfx::Rect>();
    const gfx::Rect area = c->area();
    inner.second = inner.second.translated(area.x, area.y);
    return inner;
  }
  if (!layout_) return {};
  if (editedHost()) {
    std::pair<bool, gfx::Rect> out{true, {}};
    const float scale = cssViewport().scale;
    if (const auto r = caretPlace(document_.selection().shownFocus())) out.second = {(r->x - scrollX_) * scale, (r->y - scrollY_) * scale, r->w * scale, r->h * scale};
    return out;
  }
  std::pair<bool, gfx::Rect> next{e && dom::isEditable(*e), {}};
  if (next.first) {
    const auto caret = layout_->caretRect(*e, TextEdit(*e).cursor());
    const float s = cssViewport().scale;
    if (caret) next.second = {(caret->x - scrollX_) * s, (caret->y - scrollY_) * s, caret->w * s, caret->h * s};
  }
  return next;
}

// ---- Text ----

void Page::edit(Element& control, const char* inputType, const std::string& data, const std::function<bool(TextEdit&)>& change) {
  if (!sendInput("beforeinput", control, inputType, data) || !control.isConnected()) return;
  TextEdit text(control);
  cursorX_.reset();
  const bool isDifferent = change(text);
  if (context_) context_->controlSelected(control);
  showsCursorOf_ = &control;
  changed();
  if (isDifferent) sendInput("input", control, inputType, data);
}

void Page::moveCursor(Element& control, size_t to, bool select) {
  TextEdit text(control);
  const auto before = std::pair(text.cursor(), text.selection());
  text.moveTo(to, select);
  if (context_ && before != std::pair(text.cursor(), text.selection())) context_->controlSelected(control);
  ensureLayout();
  showCursor(control);
  needsPaint_ = true;
  scheduleFrame();
}

void Page::showCursor(Element& control) {
  const auto caret = layout_->caretRect(control, TextEdit(control).cursor());
  const auto area = layout_->controlArea(control);
  if (!caret || !area) return;
  const auto missing = [](float from, float to, float low, float high) {
    return from < low ? from - low : to > high ? std::min(to - high, from - low) : 0;
  };
  const float dx = missing(caret->x, caret->right(), area->x, area->right());
  const float dy = missing(caret->y, caret->bottom(), area->y, area->bottom());
  if (dx == 0 && dy == 0) return;
  dom::ControlState& c = control.control();
  std::tie(c.scrollX, c.scrollY) = layout_->scrollControl(control, c.scrollX + dx, c.scrollY + dy);
  scrolledControls_.insert(&control);
}

void Page::restoreControlScroll() {
  for (Element* e : scrolledControls_) {
    if (!e->isConnected()) continue;
    dom::ControlState& c = e->control();
    std::tie(c.scrollX, c.scrollY) = layout_->scrollControl(*e, c.scrollX, c.scrollY);
  }
  Element* const e = std::exchange(showsCursorOf_, nullptr);
  if (e && e->isConnected()) showCursor(*e);
}

// Where the cursor gets to from line to line; nothing at the first and last one.
std::optional<size_t> Page::lineAbove(Element& control, bool isBelow) {
  ensureLayout();
  const auto caret = layout_->caretRect(control, TextEdit(control).cursor());
  if (!caret) return std::nullopt;
  if (!cursorX_) cursorX_ = caret->x;
  const float y = isBelow ? caret->bottom() + 1 : caret->y - 1;
  const auto at = layout_->textOffsetAt(control, *cursorX_, y);
  if (!at) return std::nullopt;
  const auto there = layout_->caretRect(control, *at);
  return there && std::abs(there->y - caret->y) > 0.5f ? at : std::nullopt;
}

bool Page::onEditKey(Element& control, const ipc::KeyPressed& m) {
  const bool isEditable = dom::isEditable(control), hasLines = control.isHtml("textarea");
  TextEdit text(control);
  const auto [from, to] = text.selection();
  if (m.ctrl && m.key == Key::Character) {
    if (m.character == 'a') {
      text.selectAll();
      if (context_) context_->controlSelected(control);
      needsPaint_ = true;
      scheduleFrame();
      return true;
    }
    if (m.character == 'z' || m.character == 'y') {
      const bool isBack = m.character == 'z' && !m.shift;
      if (isEditable) edit(control, isBack ? "historyUndo" : "historyRedo", "", [&](TextEdit& t) { return isBack ? t.undo() : t.redo(); });
      return true;
    }
    if (m.character != 'c' && m.character != 'x') return false;
    copyFrom(control, m.character == 'x');
    return true;
  }
  if (m.alt) return false;
  const auto move = [&](size_t at) {
    if (m.key != Key::Up && m.key != Key::Down) cursorX_.reset();
    moveCursor(control, at, m.shift);
    return true;
  };
  const auto atEdge = [&](bool isEnd) {
    if (!hasLines || m.ctrl) return isEnd ? text.text().size() : 0;
    ensureLayout();
    const auto caret = layout_->caretRect(control, text.cursor());
    const auto at = caret ? layout_->textOffsetAt(control, isEnd ? 1e7f : -1e7f, caret->y + caret->h / 2) : std::nullopt;
    return at.value_or(text.cursor());
  };
  switch (m.key) {
    case Key::Left: return move(text.hasSelection() && !m.shift && !m.ctrl ? from : text.previous(text.cursor(), m.ctrl));
    case Key::Right: return move(text.hasSelection() && !m.shift && !m.ctrl ? to : text.next(text.cursor(), m.ctrl));
    case Key::Home: return move(atEdge(false));
    case Key::End: return move(atEdge(true));
    case Key::Up:
    case Key::Down: {
      const bool isDown = m.key == Key::Down;
      if (dom::isInput(control, dom::InputType::Number)) {
        if (!isEditable) return true;
        dom::setValue(control, bindings::stepped(control, isDown ? -1 : 1));
        control.control().isChangedByUser = true;
        controlChanged(control, true, false);
        return true;
      }
      const auto line = hasLines ? lineAbove(control, isDown) : std::nullopt;
      return move(line.value_or(isDown ? text.text().size() : 0));
    }
    case Key::Backspace:
    case Key::Delete: {
      const bool isForwards = m.key == Key::Delete;
      const char* kind = m.ctrl ? (isForwards ? "deleteWordForward" : "deleteWordBackward")
                                : (isForwards ? "deleteContentForward" : "deleteContentBackward");
      if (isEditable) edit(control, kind, "", [&](TextEdit& t) { return t.erase(isForwards, m.ctrl); });
      return true;
    }
    case Key::Enter:
      if (!sendKey("keypress", m, "\r") || !control.isConnected()) return true;
      if (!hasLines) {
        submitImplicitly(control);
      } else if (isEditable) {
        edit(control, "insertLineBreak", "", [](TextEdit& t) { return t.insert("\n"); });
      }
      return true;
    case Key::Space:
    case Key::Character: return !m.ctrl;  // the text comes by itself
    default: return false;
  }
}

void Page::onText(const std::string& text) {
  if (ChildFrame* c = childOf(focused())) {
    if (c->page()) c->page()->onText(text);
    return afterTask();
  }
  if (dropsText_ || text.empty()) return;
  lastAction_ = Clock::now();
  tab_->isUsed = true;
  if (overlay_.control) closeOverlay();
  Element* e = focused();
  const bool isAllowed = sendKey("keypress", {}, text);
  if (isAllowed && editedHost()) {
    cursorX_.reset();
    context_->edit("inserttext", text, "insertText");
    return afterTask();
  }
  if (isAllowed && e && e->isConnected() && e == focused()) {
    if (dom::isEditable(*e)) {
      edit(*e, "insertText", text, [&](TextEdit& t) { return t.insert(text); });
    } else if (e->isHtml("select") && text != " " && !dom::isDisabled(*e)) {
      // On to the next option that begins with it.
      const auto options = dom::optionsOf(*e);
      const int count = static_cast<int>(options.size());
      const int now = overlay_.list == e ? overlay_.highlighted : dom::selectedIndex(*e);
      for (int i = 1; i <= count; ++i) {
        const int at = (std::max(now, -1) + i) % count;
        const Element& o = *options[static_cast<size_t>(at)];
        if (dom::isDisabled(o) || !toAsciiLower(dom::labelOf(o)).starts_with(toAsciiLower(text))) continue;
        if (overlay_.list == e) {
          highlight(at);
        } else {
          choose(*e, at);
        }
        break;
      }
    }
  }
  afterTask();
}

void Page::onPaste(const std::string& text) {
  Element* const e = focused();
  if (ChildFrame* c = childOf(e)) {
    if (c->page()) c->page()->onPaste(text);
    return afterTask();
  }
  const bool isEditable = e && dom::isEditable(*e);
  if (dropsText_) return afterTask();
  lastAction_ = Clock::now();
  tab_->isUsed = true;
  cursorX_.reset();
  if (context_ && !context_->paste(text, isEditable)) return afterTask();
  if (isEditable && e->isConnected()) {
    edit(*e, "insertFromPaste", text, [&](TextEdit& t) { return t.insert(text); });
  }
  afterTask();
}

// ---- Keyboard ----

bool Page::onControlKey(Element& e, const ipc::KeyPressed& m) {
  if (m.ctrl || m.alt) return false;
  const bool isRadio = dom::isInput(e, dom::InputType::Radio), isRange = dom::isInput(e, dom::InputType::Range);
  const bool isForwards = m.key == Key::Right || (isRange ? m.key == Key::Up : m.key == Key::Down);
  switch (m.key) {
    case Key::Space:
      if (!dom::isButton(e) && !dom::isCheckable(e) && !isActiveSummary(e) && !dom::isInput(e, dom::InputType::File)) return false;
      if (!m.isRepeat) spacePressed_ = &e;  // clicked when it is released
      return true;
    case Key::Enter:
      if (!sendKey("keypress", m, "\r") || !e.isConnected()) return true;
      if (isLink(e) || dom::isButton(e) || isActiveSummary(e) || dom::isInput(e, dom::InputType::File)) {
        click(e, {});
      } else if (e.isHtml("input")) {
        submitImplicitly(e);
      }
      return true;
    case Key::Up:
    case Key::Down:
    case Key::Left:
    case Key::Right:
      if (isRange) {
        const std::string before = dom::valueOf(e);
        dom::setValue(e, bindings::stepped(e, isForwards ? 1 : -1));
        if (dom::valueOf(e) != before) controlChanged(e, true, true);
        return true;
      }
      if (isRadio) {
        std::vector<Element*> group = dom::radioGroup(e);
        std::erase_if(group, [this](const Element* r) { return !isFocusable(*r); });
        const auto at = std::find(group.begin(), group.end(), &e);
        if (at == group.end() || group.size() < 2) return true;
        const size_t i = static_cast<size_t>(at - group.begin()), n = group.size();
        Element* const next = group[(i + (isForwards ? 1 : n - 1)) % n];
        focus(next, true);
        click(*next, {});
        return true;
      }
      return false;
    default: return false;
  }
}

bool Page::onKey(const ipc::KeyPressed& m) {
  wasPointerLast_ = false;
  if (ChildFrame* c = childOf(focused())) {
    // From the last control in there, the focus goes on out here.
    if (c->page() && !c->page()->onKey(m) && m.key == Key::Tab && !m.isUp) {
      const bool isDone = focusNext(m.shift);
      afterTask();
      return isDone;
    }
    afterTask();
    return true;
  }
  if (m.isUp) {
    const bool isAllowed = sendKey("keyup", m);
    Element* const pressed = m.key == Key::Space ? std::exchange(spacePressed_, nullptr) : nullptr;
    if (isAllowed && pressed && pressed == focused()) click(*pressed, {});
    afterTask();
    return true;
  }
  lastAction_ = Clock::now();
  tab_->isUsed = true;
  dropsText_ = !sendKey("keydown", m);
  if (dropsText_) return afterTask(), true;
  if (overlay_.control) closeOverlay();
  Element* const e = focused();
  bool isDone = false;
  if (Element* host = editedHost()) {
    isDone = onEditableKey(*host, m);
  } else if (e && !dom::isDisabled(*e)) {
    isDone = e->isHtml("select") ? onSelectKey(*e, m) : dom::isTextControl(*e) ? onEditKey(*e, m) : onControlKey(*e, m);
  }
  if (!isDone) isDone = onSelectionKey(m);
  if (!isDone && m.key == Key::Tab && !m.ctrl && !m.alt) {
    isDone = focusNext(m.shift);
    if (!isDone) return afterTask(), false;
  }
  if (isDone || m.ctrl || m.alt) return afterTask(), true;
  // Leaves a little of what was visible, to find one's place again.
  const float page = std::max(kLineStep, cssViewport().height - 2 * kLineStep);
  const auto scroll = [&](float dx, float dy) {
    const Element* const at = e && e->isConnected() ? e : scrollsWith_ && scrollsWith_->isConnected() ? scrollsWith_ : nullptr;
    scrollBy(at, dx, dy);
  };
  constexpr float kAll = 1e7f;
  switch (m.key) {
    case Key::Up: scroll(0, -kLineStep); break;
    case Key::Down: scroll(0, kLineStep); break;
    case Key::Left: scroll(-kLineStep, 0); break;
    case Key::Right: scroll(kLineStep, 0); break;
    case Key::PageUp: scroll(0, -page); break;
    case Key::PageDown: scroll(0, page); break;
    case Key::Space: scroll(0, m.shift ? -page : page); break;
    case Key::Home: scroll(0, -kAll); break;
    case Key::End: scroll(0, kAll); break;
    default: break;
  }
  afterTask();
  return true;
}

}  // namespace twb::renderer
