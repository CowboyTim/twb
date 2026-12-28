#pragma once

#include <cstddef>
#include <cstdint>
#include <string>
#include <type_traits>
#include <vector>

#include "base/unique_fd.h"
#include "ipc/bytes.h"

// Service workers, between the browser process and renderers. The browser holds all state: which registrations
// there are, the life cycle of their versions, and which version controls which document. Renderers mirror what
// they are told. A service worker runs in a worker host, as shared workers do.
//
// Addresses may be 16 KiB long, and a message only 64 KiB: whatever holds several goes as Bytes, with an encoded
// list in it (ipc::encode, ipc::decode).
namespace twb::ipc {

using ServiceWorkerId = uint32_t;  // of one version of a script; never used again in a session
using RegistrationId = uint32_t;

inline constexpr size_t kMaxServiceWorkerUrl = 16 * 1024;
inline constexpr size_t kMaxServiceWorkerScript = size_t{16} << 20;  // with all that it imports
inline constexpr size_t kMaxServiceWorkerImports = 200;
inline constexpr size_t kMaxServiceWorkerList = size_t{16} << 20;    // bytes of an encoded list
inline constexpr size_t kMaxServiceWorkerMessage = size_t{128} << 20;

enum class ServiceWorkerStage : uint8_t { Installing, Installed, Activating, Activated, kLast = Activated };
enum class ServiceWorkerCache : uint8_t { Imports, All, None, kLast = None };  // updateViaCache

struct ServiceWorkerInfo {
  ServiceWorkerId id = 0;
  RegistrationId registration = 0;
  ServiceWorkerStage stage = ServiceWorkerStage::Installing;
  std::string url;
  bool hasFetch = false;  // its script had a listener for `fetch` when it first ran; without one it is never asked
  template <typename V> void visit(V& v) { v(id, registration, stage, url, hasFetch); }
};
// A version that was in a registration and is no longer in it has become redundant.
struct RegistrationInfo {
  RegistrationId id = 0;
  std::string scope;
  ServiceWorkerCache updateViaCache = ServiceWorkerCache::Imports;
  std::vector<ServiceWorkerInfo> installing, waiting, active;  // at most one each
  template <typename V> void visit(V& v) { v(id, scope, updateViaCache, installing, waiting, active); }
};

enum class ClientKind : uint8_t { Window, SharedWorker, kLast = SharedWorker };
struct ClientInfo {
  std::string id;  // a random UUID, new for each document
  std::string url;
  ClientKind kind = ClientKind::Window;
  bool isNested = false;  // a frame
  bool isVisible = false, isFocused = false;
  template <typename V> void visit(V& v) { v(id, url, kind, isNested, isVisible, isFocused); }
};

// ---- Renderer to browser ----
//
// `document` is the ipc::DocumentId of a page or frame; 0 is the top page of a renderer process, a valid document.
// `request` is a number of the sender, which comes back in a ServiceWorkerAnswer. A service worker sends `document` 0
// for itself: the browser tells a worker from a page by the entry point, not by this number.

// A document that can have service workers is about to be filled: its address is known, and none of its scripts
// and other files have been asked for. Leads to a ClientAdded, for which the document waits.
struct AddServiceClient {
  uint32_t document = 0;
  std::string url;
  bool isNested = false;
  template <typename V> void visit(V& v) { v(document, url, isNested); }
};
struct RemoveServiceClient {
  uint32_t document = 0;
  template <typename V> void visit(V& v) { v(document); }
};
// The answer has the registration.
struct RegisterServiceWorker {
  uint32_t document = 0, request = 0;
  std::string url;                 // absolute
  std::vector<std::string> scope;  // absolute; at most one
  bool isModule = false;
  ServiceWorkerCache updateViaCache = ServiceWorkerCache::Imports;
  template <typename V> void visit(V& v) { v(document, request, url, scope, isModule, updateViaCache); }
};
// The answer has the registration.
struct UpdateRegistration {
  uint32_t document = 0, request = 0;
  RegistrationId registration = 0;
  template <typename V> void visit(V& v) { v(document, request, registration); }
};
// The answer has `value`: whether there was one.
struct Unregister {
  uint32_t document = 0, request = 0;
  RegistrationId registration = 0;
  template <typename V> void visit(V& v) { v(document, request, registration); }
};
// With an address: the one registration that matches it, if any. Without: all of the origin.
struct GetRegistrations {
  uint32_t document = 0, request = 0;
  std::vector<std::string> url;  // at most one
  template <typename V> void visit(V& v) { v(document, request, url); }
};
// For navigator.serviceWorker.ready: answered once a registration that matches the document has an active version.
struct WaitForReady {
  uint32_t document = 0, request = 0;
  template <typename V> void visit(V& v) { v(document, request); }
};
struct PostToServiceWorker {
  uint32_t document = 0;
  ServiceWorkerId worker = 0;
  Bytes message;
  std::vector<uint32_t> ports;  // as in SendToPort
  template <typename V> void visit(V& v) { v(document, worker, message, ports); }
};

// From the host of a service worker only.

// Its script has run to the end, and events may come. If it failed: WorkerGone.
struct ServiceWorkerReady {
  bool hasFetch = false;  // it has a listener for `fetch`
  template <typename V> void visit(V& v) { v(hasFetch); }
};
// The event, and all that it was told to wait for, is over. isOk: nothing of that was rejected.
struct ServiceWorkerEventDone {
  uint32_t event = 0;
  bool isOk = true;
  template <typename V> void visit(V& v) { v(event, isOk); }
};
// importScripts() has loaded this while the version installs. It is kept with the script.
struct KeepImport {
  std::string url;
  Bytes source;
  template <typename V> void visit(V& v) { v(url, source); }
};
struct SkipWaiting {
  uint32_t request = 0;
  template <typename V> void visit(V& v) { v(request); }
};
struct ClaimClients {
  uint32_t request = 0;
  template <typename V> void visit(V& v) { v(request); }
};
// Leads to a ClientsFound. With an id: that one, if it is there and of this origin.
struct FindClients {
  uint32_t request = 0;
  std::vector<std::string> id;  // at most one
  bool withUncontrolled = false;
  template <typename V> void visit(V& v) { v(request, id, withUncontrolled); }
};
struct PostToClient {
  std::string client;
  Bytes message;
  std::vector<uint32_t> ports;  // as in SendToPort
  template <typename V> void visit(V& v) { v(client, message, ports); }
};

// ---- Browser to renderer ----

struct ClientAdded {
  uint32_t document = 0;
  std::string id;
  std::vector<ServiceWorkerInfo> controller;  // at most one
  template <typename V> void visit(V& v) { v(document, id, controller); }
};
// The document has another controller, or none. Leads to a `controllerchange` event.
struct ControllerChanged {
  uint32_t document = 0;
  std::vector<ServiceWorkerInfo> controller;  // at most one
  template <typename V> void visit(V& v) { v(document, controller); }
};
enum class ServiceWorkerError : uint8_t { None, Type, Security, InvalidState, Abort, Quota, kLast = Quota };
struct ServiceWorkerAnswer {
  uint32_t document = 0;  // that asked: each counts its own requests. Unused for a service worker
  uint32_t request = 0;
  ServiceWorkerError error = ServiceWorkerError::None;
  std::string message;
  Bytes registrations;  // an encoded std::vector<RegistrationInfo>; empty for none
  bool value = false;
  template <typename V> void visit(V& v) { v(document, request, error, message, registrations, value); }
};
// To every process with a document or a worker of the origin, once each. Comes before an answer or an event that
// follows from the change, with one exception: the answer to register() or update() comes before the change that
// shows the new installing version, and has it already. The receiver ignores registrations that none of its
// scripts has.
struct RegistrationChanged {
  RegistrationId registration = 0;
  Bytes info;  // an encoded RegistrationInfo; empty once it is gone, which is after its last page if it is unregistered
  template <typename V> void visit(V& v) { v(registration, info); }
};
// For navigator.serviceWorker of the document.
struct MessageFromServiceWorker {
  uint32_t document = 0;
  std::vector<ServiceWorkerInfo> source;  // one
  Bytes message;
  std::vector<uint32_t> ports;
  template <typename V> void visit(V& v) { v(document, source, message, ports); }
};

// The first message to the host of a service worker, instead of Start. It fetches nothing to begin with: the
// script comes along, and what it imports follows in `importCount` messages StoredImport.
struct StartServiceWorker {
  UniqueFd network;
  UniqueFd decoder;
  std::string url;
  bool isModule = false;
  ServiceWorkerId worker = 0;
  Bytes registration;  // an encoded RegistrationInfo
  Bytes source;
  std::string mimeType;  // without parameters, at most 256 bytes
  Bytes policy;  // the Content-Security-Policy headers of the script, one per line
  Bytes referrerPolicy;
  uint32_t importCount = 0;
  template <typename V> void visit(V& v) {
    v(network, decoder, url, isModule, worker, registration, source, mimeType, policy, referrerPolicy, importCount);
  }
};
struct StoredImport {
  std::string url;
  Bytes source;
  template <typename V> void visit(V& v) { v(url, source); }
};
enum class ServiceWorkerEventKind : uint8_t { Install, Activate, Message, kLast = Message };
struct ServiceWorkerEvent {
  uint32_t event = 0;
  ServiceWorkerEventKind kind = ServiceWorkerEventKind::Install;
  // For Message:
  Bytes message;
  std::vector<uint32_t> ports;
  std::vector<ClientInfo> client;          // who sent it: one of these two
  std::vector<ServiceWorkerInfo> worker;
  template <typename V> void visit(V& v) { v(event, kind, message, ports, client, worker); }
};
struct ClientsFound {
  uint32_t request = 0;
  Bytes clients;  // an encoded std::vector<ClientInfo>; the last focused one first
  template <typename V> void visit(V& v) { v(request, clients); }
};

// For the catch-all handlers of processes that cannot be sent these, or do nothing with them.
template <typename T, typename... Any>
inline constexpr bool kIsOneOf = (std::is_same_v<T, Any> || ...);
template <typename T>
concept ServiceWorkerRequest = kIsOneOf<T, AddServiceClient, RemoveServiceClient, RegisterServiceWorker, UpdateRegistration, Unregister, GetRegistrations,
                                        WaitForReady, PostToServiceWorker, ServiceWorkerReady, ServiceWorkerEventDone, KeepImport, SkipWaiting,
                                        ClaimClients, FindClients, PostToClient>;
template <typename T>
concept ServiceWorkerNotice = kIsOneOf<T, ClientAdded, ControllerChanged, ServiceWorkerAnswer, RegistrationChanged, MessageFromServiceWorker,
                                       StartServiceWorker, StoredImport, ServiceWorkerEvent, ClientsFound>;

}  // namespace twb::ipc
