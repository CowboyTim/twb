#pragma once

#include <cstdint>
#include <string>
#include <variant>
#include <vector>

#include "base/unique_fd.h"
#include "ipc/bytes.h"
#include "ipc/request_body.h"
#include "ipc/shared_blob.h"
#include "url/url.h"

// The network process loads everything. The browser asks it for pages; it alone
// decides which renderer gets a page, once it knows where redirects have led.
// From then on, that renderer may load images and stylesheets over a channel of
// its own, on behalf of the page it was given.

namespace twb::ipc {

using ClientId = uint32_t;      // a renderer, as numbered by the browser
using NavigationId = uint32_t;  // numbered by the browser
using FetchId = uint32_t;       // numbered upwards by the renderer; 0 is the page itself
using SocketId = uint32_t;      // likewise, from 1 on
using DocumentId = uint32_t;    // likewise; the others are in frames of the page

struct HttpHeader {
  std::string name, value;
  template <typename V> void visit(V& v) { v(name, value); }
};

// Of what a script sends through a WebSocket at once.
inline constexpr size_t kMaxSocketMessage = 128u << 20;

// ---- Browser to network ----

// A worker host has its page from the start: `page` is its address (at most one), and `isOpaque` is for a data: host,
// which has the address of no site: its origin is its own, so it has no cookies, referrer or origin of any other.
// A client without a page has none until a navigation is delivered to it.
struct AddClient {
  ClientId client = 0;
  UniqueFd channel;
  std::vector<std::string> page;  // at most one
  bool isOpaque = false;          // only with a page
  template <typename V> void visit(V& v) { v(client, channel, page, isOpaque); }
};

enum class CacheMode : uint8_t {
  Normal,
  Validate,     // ask the server whether the page is still right
  Bypass,       // load everything again, also what belongs to the page
  PreferCache,  // take what is there, however old; for going back
  NoStore,      // leave the cache alone
  kLast = NoStore
};

// Leads to one NavigationReady or NavigationFailed, unless it is cancelled.
struct Navigate {
  NavigationId navigation = 0;
  std::string url;
  std::string initiator;  // the page whose link this is; empty if the user chose the URL
  CacheMode cacheMode = CacheMode::Normal;
  std::vector<RequestBody> post = {};  // one if this is a POST with that body, else none
  std::string contentType = {};        // of the body
  url::ReferrerPolicy referrerPolicy = url::ReferrerPolicy::Default;
  std::vector<Bytes> answer = {};  // at most one; as in StartFetch, with NavigationAnswerData for the body
  template <typename V> void visit(V& v) { v(navigation, url, initiator, cacheMode, post, contentType, referrerPolicy, answer); }
};

// Sends the response, held back until now, to this client. The client's
// requests are refused before this, and made for the page's URL after it. Each
// client gets one page in its life.
struct Deliver {
  NavigationId navigation = 0;
  ClientId client = 0;
  template <typename V> void visit(V& v) { v(navigation, client); }
};

// Writes the response into this file instead. Leads to any SaveProgress and one SaveEnded, unless
// CancelNavigation comes before that.
struct SaveNavigation {
  NavigationId navigation = 0;
  UniqueFd file;
  template <typename V> void visit(V& v) { v(navigation, file); }
};

struct CancelNavigation {
  NavigationId navigation = 0;
  template <typename V> void visit(V& v) { v(navigation); }
};

// The body of the answer that a Navigate came with; as AnswerData and AnswerEnd.
struct NavigationAnswerData {
  NavigationId navigation = 0;
  Bytes data;
  template <typename V> void visit(V& v) { v(navigation, data); }
};
struct NavigationAnswerEnd {
  NavigationId navigation = 0;
  bool isOk = true;
  template <typename V> void visit(V& v) { v(navigation, isOk); }
};

// Cookies of other sites than the page's, such as those of embedded images.
// They are blocked until this says otherwise.
struct SetCookiePolicy {
  bool allowThirdParty = false;
  template <typename V> void visit(V& v) { v(allowThirdParty); }
};

struct ClearData {
  bool cookies = false;
  bool cache = false;
  template <typename V> void visit(V& v) { v(cookies, cache); }
};

using BrowserToNetwork =
    std::variant<AddClient, Navigate, Deliver, SaveNavigation, CancelNavigation, SetCookiePolicy, ClearData,
                                      NavigationAnswerData, NavigationAnswerEnd>;

// ---- Network to browser ----

// The head of the final response has arrived, after any redirects. Error pages
// from the server (404 and so on) are responses too.
struct NavigationReady {
  NavigationId navigation = 0;
  std::string url;
  int32_t status = 0;
  std::string mimeType;  // lower case, without parameters; sniffed if missing
  bool isDownload = false;    // the server says so, or no page can show it
  std::string fileName = {};  // as the server wants it; may be anything
  int64_t length = -1;        // -1 if unknown
  template <typename V> void visit(V& v) { v(navigation, url, status, mimeType, isDownload, fileName, length); }
};

// A frame of this client was to show something that is to be saved. The browser decides whether that
// happens, as for a navigation. Its number is one from here, not less than kFirstFound.
inline constexpr NavigationId kFirstFound = 0x80000000;
struct DownloadFound {
  ClientId client = 0;
  NavigationReady ready;
  template <typename V> void visit(V& v) { v(client, ready); }
};

struct SaveProgress {
  NavigationId navigation = 0;
  uint64_t received = 0;
  template <typename V> void visit(V& v) { v(navigation, received); }
};
struct SaveEnded {
  NavigationId navigation = 0;
  uint64_t received = 0;
  std::string error;  // empty if all of it is there
  template <typename V> void visit(V& v) { v(navigation, received, error); }
};

struct NavigationFailed {
  NavigationId navigation = 0;
  std::string url;     // where it failed
  std::string error;   // short, e.g. "certificate invalid"
  std::string detail;
  template <typename V> void visit(V& v) { v(navigation, url, error, detail); }
};

// The client sent something no correct renderer would. Its channel is closed.
struct ClientMisbehaved {
  ClientId client = 0;
  template <typename V> void visit(V& v) { v(client); }
};

// ClearData has been carried out.
struct DataCleared {
  template <typename V> void visit(V&) {}
};

// One NavigationAnswerData has been used.
struct NavigationAnswerUsed {
  NavigationId navigation = 0;
  template <typename V> void visit(V& v) { v(navigation); }
};

using NetworkToBrowser = std::variant<NavigationReady, NavigationFailed, ClientMisbehaved, DataCleared, DownloadFound, SaveProgress, SaveEnded,
                                      NavigationAnswerUsed>;

// ---- Renderer to network ----

enum class FetchKind : uint8_t {
  Image,
  Stylesheet,
  Font,
  Script,
  Module,
  Worker,  // what a worker begins with
  Fetch,
  Report,    // of a violation of the policy; the body is JSON, and nobody hears of the answer
  Document,  // for a frame
  kLast = Document
};
enum class RedirectMode : uint8_t { Follow, Error, Manual, kLast = Manual };
enum class RequestMode : uint8_t {
  NoCors,      // other origins may be asked, but scripts learn nothing about the answer
  Cors,        // only if the other origin allows it
  SameOrigin,  // no other origins
  kLast = SameOrigin
};
enum class Credentials : uint8_t { Omit, SameOrigin, Include, kLast = Include };

struct StartFetch {
  FetchId fetch = 0;
  FetchKind kind = FetchKind::Image;
  std::string url;
  DocumentId document = 0;  // that wants it
  RequestMode mode = RequestMode::NoCors;  // never for FetchKind::Module
  Credentials credentials = Credentials::Include;
  url::ReferrerPolicy referrerPolicy = url::ReferrerPolicy::Default;
  // The rest is for FetchKind::Fetch only, and some of it for documents.
  std::string method = "GET";
  std::vector<HttpHeader> headers = {};
  std::vector<RequestBody> body = {};  // at most one
  RedirectMode redirect = RedirectMode::Follow;
  CacheMode cacheMode = CacheMode::Normal;  // for FetchKind::Fetch, Script and Document
  bool isKeptAlive = false;  // goes on after the page is gone
  // What the Content Security Policy goes by, for scripts and stylesheets.
  std::string nonce = {}, integrity = {};
  bool isParserInserted = true;
  // For FetchKind::Document: the document which has the frame, and the number that
  // the new one has from ResponseStart on. That must be from the site of the page.
  // An opaque one is of an origin that nothing else has.
  DocumentId parent = 0, frame = 0;
  bool isOpaque = false;
  bool mayDownload = true;  // what comes instead of a document
  bool wantsProgress = false;  // FetchProgress for the body, which other origins have to agree to
  // For FetchKind::Fetch without CORS: a service worker, or a cache, keeps the answer of another origin, for a page to show
  // as it could have done with one of its own. So it comes as a page gets images, with ResponseStart::isOpaque: with its
  // address, status and type, and with no other headers than Content-Type, X-Content-Type-Options and
  // Cross-Origin-Resource-Policy.
  // The body is empty if it is of a type that no page gets either (HTML, XML, JSON).
  bool wantsOpaque = false;
  // At most one: an encoded ServiceResponseHead, which a service worker has answered with. Nothing is asked of any
  // server then, unless the answer is an OpaqueRedirect that is to be followed. The answer goes through the same checks as
  // one of a server, and leads to the same messages. Its body follows in AnswerData and AnswerEnd.
  std::vector<Bytes> answer = {};
  template <typename V> void visit(V& v) {
    v(fetch, kind, url, document, mode, credentials, referrerPolicy, method, headers, body, redirect, cacheMode, isKeptAlive, nonce, integrity,
      isParserInserted, parent, frame, isOpaque, mayDownload, wantsProgress, wantsOpaque, answer);
  }
};

// A document that was not loaded, such as about:blank. It has the address, the
// policies and, unless it is opaque, the origin of the one that has made it.
struct AddDocument {
  DocumentId document = 0, creator = 0, parent = 0;
  bool isOpaque = false;
  template <typename V> void visit(V& v) { v(document, creator, parent, isOpaque); }
};
// It is not shown any more. Ends its fetches as CancelFetch does.
struct RemoveDocument {
  DocumentId document = 0;
  template <typename V> void visit(V& v) { v(document); }
};

// Nothing more is sent for this fetch, not even ResponseEnd. Messages already on
// the way may still arrive. No effect if the fetch has ended.
struct CancelFetch {
  FetchId fetch = 0;
  template <typename V> void visit(V& v) { v(fetch); }
};

// Flow control: the renderer has used this many bytes of ResponseData. The
// network process stops reading while too many are outstanding. Acknowledge each
// message by itself, as it also limits the number of small ones. Allowed after
// ResponseEnd and CancelFetch too, but never for more than was received.
struct DataUsed {
  FetchId fetch = 0;
  uint32_t bytes = 0;
  template <typename V> void visit(V& v) { v(fetch, bytes); }
};

// The body of the answer that a StartFetch came with. At most kServiceFetchWindow pieces may be without an AnswerUsed.
struct AnswerData {
  FetchId fetch = 0;
  Bytes data;  // at most kMaxServiceFetchPiece
  template <typename V> void visit(V& v) { v(fetch, data); }
};
struct AnswerEnd {
  FetchId fetch = 0;
  bool isOk = true;  // false: the body broke off
  template <typename V> void visit(V& v) { v(fetch, isOk); }
};

// For document.cookie. The URL is that of the document, which may have changed its
// path. Leads to one Cookies.
struct GetCookies {
  std::string url;
  DocumentId document = 0;
  template <typename V> void visit(V& v) { v(url, document); }
};
struct SetCookie {
  std::string url, cookie;
  DocumentId document = 0;
  template <typename V> void visit(V& v) { v(url, cookie, document); }
};

// A Content Security Policy from a <meta>, besides those that came with the
// page. The network process applies them to where redirects lead.
struct AddPolicy {
  std::string text;
  DocumentId document = 0;
  template <typename V> void visit(V& v) { v(text, document); }
};

// A WebSocket. Leads to at most one SocketOpened, then any SocketData and SocketSent, and
// to one SocketClosed. The end of the document ends it, too, without that.
struct OpenSocket {
  SocketId socket = 0;
  std::string url;  // with ws or wss
  DocumentId document = 0;
  std::vector<std::string> protocols = {};
  template <typename V> void visit(V& v) { v(socket, url, document, protocols); }
};
// No effect unless it is open.
struct SendToSocket {
  SocketId socket = 0;
  bool isText = false;
  Bytes message;
  template <typename V> void visit(V& v) { v(socket, isText, message); }
};
struct CloseSocket {
  SocketId socket = 0;
  uint16_t code = 0;  // 1005 for none
  std::string reason;
  template <typename V> void visit(V& v) { v(socket, code, reason); }
};
// As DataUsed is for fetches.
struct SocketDataUsed {
  SocketId socket = 0;
  uint32_t bytes = 0;
  template <typename V> void visit(V& v) { v(socket, bytes); }
};

using RendererToNetwork = std::variant<StartFetch, CancelFetch, DataUsed, GetCookies, SetCookie, AddPolicy, AddDocument, RemoveDocument,
                                       OpenSocket, SendToSocket, CloseSocket, SocketDataUsed, AnswerData, AnswerEnd>;

// ---- Network to renderer ----

// For every fetch: ResponseStart, any ResponseData, ResponseEnd. If it fails
// early, only ResponseEnd.
struct ResponseStart {
  FetchId fetch = 0;
  std::string url;  // after redirects; empty if an opaque response to FetchKind::Fetch, unless with wantsOpaque
  int32_t status = 0;
  std::string mimeType;
  std::string charset;  // from Content-Type; may be empty
  std::string statusText = {};
  // Only for what scripts asked for and may see, and never with cookies. Of the
  // page itself, those with its policies.
  std::vector<HttpHeader> headers = {};
  bool isRedirected = false;
  bool isOpaque = false;  // another origin had a part in it, so scripts learn nothing about it
  bool isCors = false;    // another origin has allowed this
  bool isDefault = false;  // a service worker has made it with new Response()
  // For RedirectMode::Manual, if the request was for the origin of the client: where the redirect leads. For service
  // workers, which may answer with it; scripts never see it.
  std::string location = {};
  template <typename V> void visit(V& v) {
    v(fetch, url, status, mimeType, charset, statusText, headers, isRedirected, isOpaque, isCors, isDefault, location);
  }
};

struct ResponseData {
  FetchId fetch = 0;
  std::vector<uint8_t> bytes;  // at most 32 KiB
  template <typename V> void visit(V& v) { v(fetch, bytes); }
};

struct ResponseEnd {
  FetchId fetch = 0;
  std::string error;  // empty if complete
  uint64_t forbiddenBy = 0;  // a bit for each policy that does not allow a redirect
  template <typename V> void visit(V& v) { v(fetch, error, forbiddenBy); }
};

// So much of the body has been sent, before ResponseStart. May go back after a redirect.
struct FetchProgress {
  FetchId fetch = 0;
  uint64_t sent = 0;
  template <typename V> void visit(V& v) { v(fetch, sent); }
};

// One AnswerData has been used.
struct AnswerUsed {
  FetchId fetch = 0;
  template <typename V> void visit(V& v) { v(fetch); }
};

struct Cookies {
  std::string text;
  template <typename V> void visit(V& v) { v(text); }
};

struct SocketOpened {
  SocketId socket = 0;
  std::string protocol;  // one of those that were asked for, or none
  template <typename V> void visit(V& v) { v(socket, protocol); }
};
// A piece of a message.
struct SocketData {
  SocketId socket = 0;
  bool isText = false, isLast = false;
  std::vector<uint8_t> bytes;  // at most 32 KiB
  template <typename V> void visit(V& v) { v(socket, isText, isLast, bytes); }
};
// So many bytes of messages are on their way.
struct SocketSent {
  SocketId socket = 0;
  uint64_t bytes = 0;
  template <typename V> void visit(V& v) { v(socket, bytes); }
};
struct SocketClosed {
  SocketId socket = 0;
  uint16_t code = 0;
  std::string reason;
  bool isClean = false;  // both sides wanted it
  std::string problem;   // for the console
  template <typename V> void visit(V& v) { v(socket, code, reason, isClean, problem); }
};

using NetworkToRenderer = std::variant<ResponseStart, ResponseData, ResponseEnd, Cookies, SocketOpened, SocketData, SocketSent, SocketClosed, FetchProgress,
                                       AnswerUsed>;

}  // namespace twb::ipc
