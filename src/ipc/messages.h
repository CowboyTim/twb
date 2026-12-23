#pragma once

#include <cstdint>
#include <string>
#include <variant>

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

using BrowserToGpu = std::variant<OpenWindow, AddSurface, SubmitFrame, TakeScreenshot, ResizeHeadless>;

// Sent once after OpenWindow, and after every change.
struct WindowResized {
  Viewport viewport;
  template <typename V> void visit(V& v) { v(viewport); }
};

struct WindowClosed {
  template <typename V> void visit(V&) {}
};

enum class Key : uint8_t { Reload, kLast = Reload };

struct KeyPressed {
  Key key = Key::Reload;
  template <typename V> void visit(V& v) { v(key); }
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

using GpuToBrowser = std::variant<WindowResized, WindowClosed, KeyPressed, Screenshot, SurfaceMisbehaved>;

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
  UniqueFd gpu;   // its channel to the GPU process
  UniqueFd font;
  template <typename V> void visit(V& v) { v(viewport, gpu, font); }
};

struct Resize {
  Viewport viewport;
  template <typename V> void visit(V& v) { v(viewport); }
};

using BrowserToRenderer = std::variant<Start, Resize>;

// The surface shows a frame for this viewport.
struct Painted {
  uint32_t width = 0, height = 0;
  template <typename V> void visit(V& v) { v(width, height); }
};

using RendererToBrowser = std::variant<Painted>;

}  // namespace twb::ipc
