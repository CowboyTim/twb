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
  template <typename V> void visit(V& v) { v(action, button, x, y); }
};

struct WheelEvent {
  float x = 0, y = 0;
  float dx = 0, dy = 0;  // CSS pixels to scroll by, positive to the right and down
  template <typename V> void visit(V& v) { v(x, y, dx, dy); }
};

enum class Key : uint8_t {
  Reload, Up, Down, Left, Right, PageUp, PageDown, Home, End, Space, ShiftSpace, kLast = ShiftSpace
};

struct KeyPressed {
  Key key = Key::Reload;
  template <typename V> void visit(V& v) { v(key); }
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

using BrowserToGpu = std::variant<OpenWindow, AddSurface, SubmitFrame, TakeScreenshot, ResizeHeadless,
                                  SetTitle, SetCursor>;

// Sent once after OpenWindow, and after every change.
struct WindowResized {
  Viewport viewport;
  template <typename V> void visit(V& v) { v(viewport); }
};

struct WindowClosed {
  template <typename V> void visit(V&) {}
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

using GpuToBrowser = std::variant<WindowResized, WindowClosed, KeyPressed, PointerEvent, WheelEvent,
                                  Screenshot, SurfaceMisbehaved>;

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
  template <typename V> void visit(V& v) { v(viewport, gpu, network, decoder); }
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
    std::variant<Start, Resize, FontFound, FontMissing, PointerEvent, WheelEvent, KeyPressed>;

// The surface shows a frame for this viewport.
struct Painted {
  uint32_t width = 0, height = 0;
  template <typename V> void visit(V& v) { v(width, height); }
};

// The page and all it refers to have been loaded and painted. Sent once.
struct Loaded {
  template <typename V> void visit(V&) {}
};

struct TitleChanged {
  std::string title;
  template <typename V> void visit(V& v) { v(title); }
};

// The user followed a link. The browser decides whether to go there.
struct FollowLink {
  std::string url;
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
    std::variant<Painted, Loaded, TitleChanged, FollowLink, SetCursor, RequestFont>;

}  // namespace twb::ipc
