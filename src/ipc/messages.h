#pragma once

#include <cstdint>
#include <optional>
#include <string>
#include <variant>
#include <vector>

#include "base/unique_fd.h"
#include "gfx/display_list.h"
#include "ipc/bytes.h"
#include "ipc/cache_messages.h"
#include "ipc/channel.h"
#include "ipc/request_body.h"
#include "ipc/service_fetch_messages.h"
#include "ipc/service_worker_messages.h"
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

// A file that the user has chosen in answer to AskForFiles, open for reading.
struct GiveFile {
  uint32_t request = 0;
  std::string name, type;
  UniqueFd file;
  int64_t modified = 0;  // milliseconds since 1970
  template <typename V> void visit(V& v) { v(request, name, type, file, modified); }
};
struct FilesGiven {
  uint32_t request = 0;
  bool isCancelled = false;  // then there were none
  template <typename V> void visit(V& v) { v(request, isCancelled); }
};

// The page is about to be left, for another one or because its tab closes. Its scripts may object.
// Leads to a MayLeave.
struct AskToLeave {
  uint32_t request = 0;
  template <typename V> void visit(V& v) { v(request); }
};

// It is over now. Leads to an Unloaded, after which the process will be ended.
struct Unload {
  template <typename V> void visit(V&) {}
};

// The answer to AskUser.
struct UserAnswered {
  uint32_t request = 0;
  bool isAccepted = false;  // OK, or leave the page
  std::string text;         // for a prompt
  template <typename V> void visit(V& v) { v(request, isAccepted, text); }
};

// Whether the user can see the tab. It is so at the start.
struct VisibilityChanged {
  bool isVisible = true;
  template <typename V> void visit(V& v) { v(isVisible); }
};

// The answer to AskClipboard. The text is only there if the user has allowed it.
struct ClipboardAnswer {
  uint32_t request = 0;
  bool isAllowed = false;
  std::string text;
  template <typename V> void visit(V& v) { v(request, isAllowed, text); }
};

// ---- Workers of several pages, and ports to other processes ----
//
// A worker host is a renderer with an empty page that is never shown, whose address is that of the script.
// Ports: each side numbers those that it opens upwards from 1. The browser gives numbers from kFirstGivenPort on
// to those that come from elsewhere. Afterwards both kinds are used alike. A number is never used again.
using PortId = uint32_t;
inline constexpr PortId kFirstGivenPort = 0x80000000;
// Of one message to a port. The sender keeps to it, as more is misbehaviour.
inline constexpr size_t kMaxPortMessage = size_t{128} << 20;  // bytes
inline constexpr size_t kMaxPortsInMessage = 1000;
// The script of a shared worker from a blob: address, and the address of a data: one.
inline constexpr size_t kMaxWorkerSource = size_t{64} << 20;  // bytes
inline constexpr size_t kMaxWorkerName = 1024;            // bytes
inline constexpr size_t kMaxWorkerAddress = 16 * 1024;    // bytes, of an http: or blob: address (not data:)
inline constexpr size_t kMaxWorkerMimeType = 256;         // bytes
inline constexpr size_t kMaxWorkerPolicies = 64;          // entries
inline constexpr size_t kMaxWorkerPolicyBytes = 1 << 20;  // bytes, encoded

// A policy of the page that connects, which a worker from a blob: or data: address inherits.
struct PolicyText {
  bool isReportOnly = false;
  std::string text;
  template <typename V> void visit(V& v) { v(isReportOnly, text); }
};
// The first message to a worker host, instead of Start.
// Size: the plain strings are at most 1 KiB (name), 16 KiB (pageUrl, which is an origin or a http/blob address) and
// 256 bytes (mimeType). url, source and policies are Bytes: each is at most 8 KiB inline, and a longer one is a shared
// blob. So the largest message is about 1 + 16 + 0.25 + 3 * 8 = 42.25 KiB, under kMaxMessageSize (64 KiB).
struct StartWorker {
  UniqueFd network;
  UniqueFd decoder;
  Bytes url;  // as in ConnectWorker
  std::string name;
  bool isModule = false;
  uint8_t credentials = 0;  // as in ConnectWorker
  std::string pageUrl;      // the address of the empty page that runs the worker: that of its origin, or data:,
  Bytes source;             // as in ConnectWorker
  std::string mimeType;
  Bytes policies;           // as in ConnectWorker
  url::ReferrerPolicy referrerPolicy = url::ReferrerPolicy::Default;  // as in ConnectWorker
  template <typename V> void visit(V& v) {
    v(network, decoder, url, name, isModule, credentials, pageUrl, source, mimeType, policies, referrerPolicy);
  }
};
// To a shared worker: another page has connected. May come while the script is still loading.
struct WorkerConnected {
  PortId port = 0;
  template <typename V> void visit(V& v) { v(port); }
};
// To the page that has connected with this port: the script could not be loaded or run.
struct WorkerFailed {
  PortId port = 0;
  template <typename V> void visit(V& v) { v(port); }
};
struct PortMessage {
  PortId port = 0;
  Bytes message;
  std::vector<PortId> ports;  // given with it
  template <typename V> void visit(V& v) { v(port, message, ports); }
};
// The other end is gone.
struct PortClosed {
  PortId port = 0;
  template <typename V> void visit(V& v) { v(port); }
};

using BrowserToRenderer =
    std::variant<Start, Resize, ReplaceGpu, ReturnTo, FontFound, FontMissing, PointerEvent, WheelEvent, KeyPressed,
                 TextInput, PasteText, HistoryChanged, StorageContents, StorageChanged, StorageSynced,
                 StorageMissed, Broadcast, GiveFile, FilesGiven, AskToLeave, Unload, UserAnswered,
                 VisibilityChanged, ClipboardAnswer, StartWorker, WorkerConnected, WorkerFailed, PortMessage, PortClosed,
                 ClientAdded, ControllerChanged, ServiceWorkerAnswer, RegistrationChanged, MessageFromServiceWorker, StartServiceWorker,
                 StoredImport, ServiceWorkerEvent, ClientsFound, CacheFound, CacheAnswer,
                 ServiceFetchAnswer, ServiceFetchData, ServiceFetchEnd, ServiceWorkerFetch, StopServiceFetch, ServicePieceUsed>;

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
  std::vector<RequestBody> post = {};  // at most one, for a POST
  std::string contentType = {};
  url::ReferrerPolicy referrerPolicy = url::ReferrerPolicy::Default;
  bool isDownload = false;    // the link is for saving, as far as that is up to the page
  std::string fileName = {};  // for that; may be empty
  bool mayDownload = true;    // whatever it leads to
  template <typename V> void visit(V& v) { v(url, target, replace, post, contentType, referrerPolicy, isDownload, fileName, mayDownload); }
};

// Of what a page has made itself, such as a blob.
inline constexpr size_t kMaxSavedBytes = 2u << 30;
struct SaveBytes {
  std::string fileName, type;
  std::vector<SharedBlob> bytes;  // one
  template <typename V> void visit(V& v) { v(fileName, type, bytes); }
};

// The user is to choose files for the page. Leads to any number of GiveFile, and to a FilesGiven.
struct AskForFiles {
  uint32_t request = 0;
  bool isMultiple = false;
  std::vector<std::string> accept = {};  // types such as image/*, or endings such as .pdf
  template <typename V> void visit(V& v) { v(request, isMultiple, accept); }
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

// A dialog, for which the page waits. Leads to a UserAnswered, unless the page goes away.
// Clipboard is asked by the browser alone, for a page that reads the clipboard: a page that sends it is cut off.
enum class QuestionKind : uint8_t { Alert, Confirm, Prompt, Leave, Clipboard, kLast = Clipboard };
inline constexpr size_t kMaxQuestion = 10'000;  // bytes of each text; the page shortens it
struct AskUser {
  uint32_t request = 0;
  QuestionKind kind = QuestionKind::Alert;
  std::string text;     // empty for Leave: what pages say there is not shown
  std::string initial;  // for a prompt
  template <typename V> void visit(V& v) { v(request, kind, text, initial); }
};

struct MayLeave {
  uint32_t request = 0;
  bool isAllowed = true;  // false only after the user has said so
  template <typename V> void visit(V& v) { v(request, isAllowed); }
};

struct Unloaded {
  template <typename V> void visit(V&) {}
};

// A script of the page reads the clipboard. Leads to a ClipboardAnswer, unless the page goes away.
struct AskClipboard {
  uint32_t request = 0;
  template <typename V> void visit(V& v) { v(request); }
};

// new SharedWorker(). The origin is the one that the browser knows for the page.
struct ConnectWorker {
  PortId port = 0;  // a new one
  // Address and policies are Bytes, so that a long one goes as a shared blob and not in the message.
  Bytes url;
  std::string name;  // at most kMaxWorkerName
  bool isModule = false;
  uint8_t credentials = 0;  // ipc::Credentials
  // Only for a blob: address, whose bytes are looked up when the page connects; empty if it has been revoked.
  // A data: one is decoded by the worker host itself, from its address.
  Bytes source;
  std::string mimeType;              // the essence, at most kMaxWorkerMimeType
  Bytes policies;                    // of the page, for those two: an encoded std::vector<PolicyText>
  // Of the page, for those two: the referrer policy in force when the page connects. Default for the others.
  url::ReferrerPolicy referrerPolicy = url::ReferrerPolicy::Default;
  template <typename V> void visit(V& v) { v(port, url, name, isModule, credentials, source, mimeType, policies, referrerPolicy); }
};
struct SendToPort {
  PortId port = 0;
  Bytes message;
  std::vector<PortId> ports;  // new ones, whose other ends go along
  template <typename V> void visit(V& v) { v(port, message, ports); }
};
// Nobody has this end any more. What is still on its way to it is dropped.
struct ClosePort {
  PortId port = 0;
  template <typename V> void visit(V& v) { v(port); }
};
// From a worker host only: the script could not be loaded or run, or the worker has closed itself.
struct WorkerGone {
  bool hasFailed = false;
  template <typename V> void visit(V& v) { v(hasFailed); }
};

using RendererToBrowser =
    std::variant<Painted, Loaded, TitleChanged, FollowLink, WentToPart, SetCursor, RequestFont, SetTextInput,
                 SetClipboard, GoInHistory, ConsoleMessage, GetStorage, ChangeStorage,
                 SyncStorage, Broadcast, SaveBytes, AskForFiles, AskUser, MayLeave, Unloaded, AskClipboard, ConnectWorker, SendToPort, ClosePort, WorkerGone,
                 AddServiceClient, RemoveServiceClient, RegisterServiceWorker, UpdateRegistration, Unregister, GetRegistrations, WaitForReady,
                 PostToServiceWorker, ServiceWorkerReady, ServiceWorkerEventDone, KeepImport, SkipWaiting, ClaimClients, FindClients,
                 PostToClient, CacheCall, CachePut, MoreCached,
                 ReleaseCache,
                 StartServiceFetch, CancelServiceFetch, ServiceFetchUsed, ServiceFetchAnswer, ServiceFetchData, ServiceFetchEnd>;

}  // namespace twb::ipc
