#pragma once

#include <cstdint>
#include <string>
#include <variant>
#include <vector>

#include "base/unique_fd.h"
#include "gfx/display_list.h"
#include "ipc/channel.h"
#include "ipc/shared_blob.h"

// Every message that crosses a process boundary, by direction.

namespace twb::ipc {

struct Viewport {
  uint32_t width = 0, height = 0;  // device pixels
  float scale = 1;                 // device pixels per CSS pixel
  template <typename V> void visit(V& v) { v(width, height, scale); }
};

struct SubmitFrame {
  SharedBlob frame;  // a gfx::Frame
  template <typename V> void visit(V& v) { v(frame); }
};

// ---- Input ----

// Positions are device pixels from the top left of the receiver's surface.

enum class PointerAction : uint8_t { Move, Press, Release, Leave, kLast = Leave };
enum class PointerButton : uint8_t { None, Left, Middle, Right, kLast = Right };

struct PointerEvent {
  PointerAction action = PointerAction::Move;
  PointerButton button = PointerButton::None;  // for Press and Release
  float x = 0, y = 0;
  bool ctrl = false, shift = false;
  uint8_t clicks = 1;  // for Press: 2 for a double click, and so on
  template <typename V> void visit(V& v) { v(action, button, x, y, ctrl, shift, clicks); }
};

struct WheelEvent {
  float x = 0, y = 0;
  float dx = 0, dy = 0;  // CSS pixels to scroll by, positive to the right and down
  template <typename V> void visit(V& v) { v(x, y, dx, dy); }
};

enum class Key : uint8_t {
  Character, Space, Enter, Escape, Tab, Backspace, Delete, Up, Down, Left, Right, PageUp, PageDown,
  Home, End, F5, F6, kLast = F6
};

// For shortcuts and navigation. Text comes as TextInput, also for these keys.
struct KeyPressed {
  Key key = Key::Character;
  uint32_t character = 0;  // for Key::Character: what the key gives without modifiers, in lower case
  bool ctrl = false, shift = false, alt = false;
  template <typename V> void visit(V& v) { v(key, character, ctrl, shift, alt); }
};

struct TextInput {
  std::string text;
  template <typename V> void visit(V& v) { v(text); }
};

enum class Cursor : uint8_t { Default, Pointer, Text, kLast = Text };

// ---- Browser and GPU process ----

struct OpenWindow {
  uint32_t width = 0, height = 0;  // CSS pixels
  std::string title;
  template <typename V> void visit(V& v) { v(width, height, title); }
};

// Lets a renderer submit frames for this surface over its own channel. The
// surface disappears with that channel.
struct AddSurface {
  gfx::SurfaceId surface = 0;
  UniqueFd channel;
  template <typename V> void visit(V& v) { v(surface, channel); }
};

struct TakeScreenshot {
  template <typename V> void visit(V&) {}
};

// Stands in for the user resizing the window when there is none.
struct ResizeHeadless {
  uint32_t width = 0, height = 0;
  template <typename V> void visit(V& v) { v(width, height); }
};

struct SetTitle {
  std::string title;
  template <typename V> void visit(V& v) { v(title); }
};

struct SetCursor {
  Cursor cursor = Cursor::Default;
  template <typename V> void visit(V& v) { v(cursor); }
};

// Whether the user is typing into a text field, and where it is, for input
// methods. There is no TextInput while they are not.
struct SetTextInput {
  bool enabled = false;
  gfx::Rect field;  // device pixels
  template <typename V> void visit(V& v) { v(enabled, field); }
};

struct SetClipboard {
  std::string text;
  template <typename V> void visit(V& v) { v(text); }
};

// Asks for one ClipboardText.
struct ReadClipboard {
  template <typename V> void visit(V&) {}
};

using BrowserToGpu = std::variant<OpenWindow, AddSurface, SubmitFrame, TakeScreenshot, ResizeHeadless,
                                  SetTitle, SetCursor, SetTextInput, SetClipboard, ReadClipboard>;

// Sent once after OpenWindow, and after every change.
struct WindowResized {
  Viewport viewport;
  template <typename V> void visit(V& v) { v(viewport); }
};

struct WindowClosed {
  template <typename V> void visit(V&) {}
};

struct ClipboardText {
  std::string text;
  template <typename V> void visit(V& v) { v(text); }
};

struct Screenshot {
  uint32_t width = 0, height = 0;
  SharedBlob rgba;
  template <typename V> void visit(V& v) { v(width, height, rgba); }
};

// This renderer broke the rules; its channel has been closed.
struct SurfaceMisbehaved {
  gfx::SurfaceId surface = 0;
  template <typename V> void visit(V& v) { v(surface); }
};

using GpuToBrowser = std::variant<WindowResized, WindowClosed, KeyPressed, TextInput, PointerEvent, WheelEvent,
                                  ClipboardText, Screenshot, SurfaceMisbehaved>;

// ---- Renderer and GPU process ----

using RendererToGpu = std::variant<SubmitFrame>;

// The last submitted frame has been drawn; the renderer may send another.
struct FrameDone {
  template <typename V> void visit(V&) {}
};

using GpuToRenderer = std::variant<FrameDone>;

// ---- Browser and renderer ----

// The first message to a renderer.
struct Start {
  Viewport viewport;
  UniqueFd gpu;  // channels to other processes
  UniqueFd network;
  UniqueFd decoder;
  float scrollX = 0, scrollY = 0;  // where to be once the page is long enough; CSS pixels
  template <typename V> void visit(V& v) { v(viewport, gpu, network, decoder, scrollX, scrollY); }
};

// The GPU process has ended and there is a new one, which knows nothing yet.
struct ReplaceGpu {
  UniqueFd gpu;
  template <typename V> void visit(V& v) { v(gpu); }
};

// Goes to a place in the document that the user has been at before.
struct ReturnTo {
  std::string url;  // of the document, with that place's fragment
  float scrollX = 0, scrollY = 0;
  template <typename V> void visit(V& v) { v(url, scrollX, scrollY); }
};

struct Resize {
  Viewport viewport;
  template <typename V> void visit(V& v) { v(viewport); }
};

// The answer to a RequestFont.
struct FontFound {
  uint32_t request = 0;
  UniqueFd file;
  int32_t faceIndex = 0;
  bool syntheticBold = false, syntheticItalic = false;
  template <typename V> void visit(V& v) { v(request, file, faceIndex, syntheticBold, syntheticItalic); }
};

struct FontMissing {
  uint32_t request = 0;
  template <typename V> void visit(V& v) { v(request); }
};

using BrowserToRenderer =
    std::variant<Start, Resize, ReplaceGpu, ReturnTo, FontFound, FontMissing, PointerEvent, WheelEvent, KeyPressed>;

// The surface shows a frame for this viewport.
struct Painted {
  uint32_t width = 0, height = 0;
  float scrollX = 0, scrollY = 0;  // CSS pixels
  template <typename V> void visit(V& v) { v(width, height, scrollX, scrollY); }
};

// The page and all it refers to have been loaded and painted. Sent once.
struct Loaded {
  template <typename V> void visit(V&) {}
};

struct TitleChanged {
  std::string title;
  template <typename V> void visit(V& v) { v(title); }
};

enum class LinkTarget : uint8_t { Current, NewTab, BackgroundTab, kLast = BackgroundTab };

// The user followed a link. The browser decides whether to go there.
struct FollowLink {
  std::string url;
  LinkTarget target = LinkTarget::Current;
  template <typename V> void visit(V& v) { v(url, target); }
};

// The user followed a link to a part of the same document, which is shown.
struct WentToPart {
  std::string url;  // differs from the old one in the fragment only
  template <typename V> void visit(V& v) { v(url); }
};

// Asks for the first of these families that is installed, or, if a codepoint is
// given instead, for any font with that character.
struct RequestFont {
  uint32_t request = 0;
  std::vector<std::string> families;
  uint32_t codepoint = 0;
  uint16_t weight = 400;
  bool italic = false;
  template <typename V> void visit(V& v) { v(request, families, codepoint, weight, italic); }
};

using RendererToBrowser =
    std::variant<Painted, Loaded, TitleChanged, FollowLink, WentToPart, SetCursor, RequestFont>;

}  // namespace twb::ipc
