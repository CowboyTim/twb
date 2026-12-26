#pragma once

#include <cstdint>
#include <optional>
#include <string>
#include <variant>
#include <vector>

#include "base/unique_fd.h"
#include "gfx/display_list.h"
#include "ipc/channel.h"
#include "ipc/shared_blob.h"
#include "url/url.h"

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
  bool isUp = false, isRepeat = false;  // released, or still held down
  template <typename V> void visit(V& v) { v(key, character, ctrl, shift, alt, isUp, isRepeat); }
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

// ---- Storage ----

// The browser process keeps localStorage and sessionStorage. A page gets a copy
// when it first asks, and is told of all changes after that. Each change that a
// page makes comes back to it too, in the order that holds for everyone.

// Text as raw UTF-16, which need not be valid, or any other bytes.
struct Bytes {
  std::string small;
  std::vector<SharedBlob> large = {};  // one, instead of `small`, if it is too long for a message
  template <typename V> void visit(V& v) { v(small, large); }

  static constexpr size_t kMaxSmall = 8 * 1024;
  static Bytes of(std::string bytes) {
    if (bytes.size() <= kMaxSmall) return {std::move(bytes), {}};
    Bytes b;
    b.large.push_back(SharedBlob::create({reinterpret_cast<const uint8_t*>(bytes.data()), bytes.size()}));
    return b;
  }
  // Nothing if it is longer than that, or invalid.
  std::optional<std::string> take(size_t maxSize) const {
    if (large.empty()) return small.size() <= maxSize ? std::optional(small) : std::nullopt;
    const auto map = large.size() == 1 ? large[0].map(maxSize) : std::nullopt;
    if (!map) return std::nullopt;
    return std::string(reinterpret_cast<const char*>(map->bytes().data()), map->bytes().size());
  }
};

// Bytes of keys and values together, for each origin.
inline constexpr size_t kMaxStorage = 10u << 20;

// Of what a page says about an entry of the history.
inline constexpr size_t kMaxHistoryState = 1u << 20;

// Leads to one StorageContents.
struct GetStorage {
  bool isSession = false;
  template <typename V> void visit(V& v) { v(isSession); }
};
struct StorageItem {
  std::string key, value;
  template <typename V> void visit(V& v) { v(key, value); }
};
struct StorageContents {
  SharedBlob items;  // an encoded std::vector<StorageItem>
  uint64_t version = 0;  // of the last change that is in there
  template <typename V> void visit(V& v) { v(items, version); }
};

// Without a value: the key is removed. Without a key either: everything is.
struct ChangeStorage {
  bool isSession = false;
  std::vector<Bytes> key, value;  // at most one of each
  template <typename V> void visit(V& v) { v(isSession, key, value); }
};
// Waits until the browser has read all changes, and leads to a StorageSynced. A
// script that makes many would otherwise fill the queues on both sides.
struct SyncStorage {
  template <typename V> void visit(V&) {}
};
struct StorageSynced {
  template <typename V> void visit(V&) {}
};
// The page was too busy to hear of all changes of localStorage. No more come until
// it has asked for the contents again.
struct StorageMissed {
  template <typename V> void visit(V&) {}
};
struct StorageChanged {
  bool isSession = false;
  bool isOwn = false;  // what this page has asked for
  std::vector<Bytes> key, oldValue, value;
  std::string url;  // of the page that did it
  uint64_t version = 0;
  template <typename V> void visit(V& v) { v(isSession, isOwn, key, oldValue, value, url, version); }
};

// Of one message through a BroadcastChannel.
inline constexpr size_t kMaxBroadcast = 16u << 20;

// What a script has told its BroadcastChannel, for all pages of the same origin in
// other tabs. The browser passes it on without a look at it.
struct Broadcast {
  Bytes name, message;
  template <typename V> void visit(V& v) { v(name, message); }
};

// ---- Browser and renderer ----

// The first message to a renderer.
struct Start {
  Viewport viewport;
  UniqueFd gpu;  // channels to other processes
  UniqueFd network;
  UniqueFd decoder;
  float scrollX = 0, scrollY = 0;  // where to be once the page is long enough; CSS pixels
  bool javascript = false;
  uint32_t historyLength = 1;
  Bytes state = {};  // what the page has said about this entry of the history
  std::string referrer = {};
  template <typename V> void visit(V& v) {
    v(viewport, gpu, network, decoder, scrollX, scrollY, javascript, historyLength, state, referrer);
  }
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
  Bytes state = {};
  template <typename V> void visit(V& v) { v(url, scrollX, scrollY, state); }
};

struct HistoryChanged {
  uint32_t length = 1;
  template <typename V> void visit(V& v) { v(length); }
};

// The user has asked to paste this. Pages cannot ask for the clipboard.
struct PasteText {
  std::string text;
  template <typename V> void visit(V& v) { v(text); }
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
    std::variant<Start, Resize, ReplaceGpu, ReturnTo, FontFound, FontMissing, PointerEvent, WheelEvent, KeyPressed,
                 TextInput, PasteText, HistoryChanged, StorageContents, StorageChanged, StorageSynced,
                 StorageMissed, Broadcast>;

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

// The user followed a link or sent a form, or a script wants to go somewhere.
// The browser decides whether to go there.
struct FollowLink {
  std::string url;
  LinkTarget target = LinkTarget::Current;
  bool replace = false;  // the entry in the history
  std::vector<SharedBlob> post = {};  // at most one, for a POST
  std::string contentType = {};
  url::ReferrerPolicy referrerPolicy = url::ReferrerPolicy::Default;
  template <typename V> void visit(V& v) { v(url, target, replace, post, contentType, referrerPolicy); }
};

// The same document has another address now: a part of it, or what a script has
// said, which has to be of the same origin.
struct WentToPart {
  std::string url;
  bool replace = false;
  Bytes state = {};
  template <typename V> void visit(V& v) { v(url, replace, state); }
};

// By a script. 0 loads the page again.
struct GoInHistory {
  int32_t offset = 0;
  template <typename V> void visit(V& v) { v(offset); }
};

struct ConsoleMessage {
  std::string level, text;
  template <typename V> void visit(V& v) { v(level, text); }
};

// Asks for the first of these families that is installed, or, if a codepoint is
// given instead, for any font with that character.
struct RequestFont {
  uint32_t request = 0;
  std::vector<std::string> families;
  uint32_t codepoint = 0;
  uint16_t weight = 400;
  bool italic = false;
  bool isExact = false;  // nothing else will do
  template <typename V> void visit(V& v) { v(request, families, codepoint, weight, italic, isExact); }
};

using RendererToBrowser =
    std::variant<Painted, Loaded, TitleChanged, FollowLink, WentToPart, SetCursor, RequestFont, SetTextInput,
                 SetClipboard, GoInHistory, ConsoleMessage, GetStorage, ChangeStorage,
                 SyncStorage, Broadcast>;

}  // namespace twb::ipc
