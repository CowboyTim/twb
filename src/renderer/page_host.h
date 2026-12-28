#pragma once

#include <chrono>
#include <cstdint>
#include <functional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "bindings/context.h"
#include "ipc/messages.h"
#include "ipc/network_messages.h"
#include "renderer/cache_router.h"

namespace twb::renderer {

class RemotePorts;

// What a page needs from other processes. Results come back through the page's
// on...() methods, never from within these calls, unless they return something.
class PageHost {
 public:
  virtual ~PageHost() = default;

  // Returns the number that the response will carry; the one in the request does
  // not matter.
  virtual ipc::FetchId fetch(ipc::StartFetch request) = 0;
  virtual void cancelFetch(ipc::FetchId id) = 0;
  // The same as fetch(), but the service worker in charge of the document `client` is asked first, if there is one; or, if the
  // request is for a frame, the one that the address belongs to. See FetchRouter. `head` makes what the worker is told of the
  // request. It is called at once, within this call, and only if the request waits or is asked; the page may be gone after.
  virtual ipc::FetchId fetchFor(ipc::DocumentId /*client*/, std::function<ipc::ServiceFetchHead(const ipc::StartFetch&)> /*head*/,
                                ipc::StartFetch request) {
    return fetch(std::move(request));
  }
  // Until this is called for a document, its fetchFor() goes to the network. While it waits, they are kept.
  enum class Controlled : uint8_t { No, Waiting, Yes };
  virtual void setControlled(ipc::DocumentId /*client*/, Controlled /*how*/) {}
  // For WebSockets, all of the document that is named. The number is chosen here, too.
  virtual ipc::SocketId openSocket(ipc::OpenSocket /*request*/) { return 0; }
  virtual void sendToSocket(ipc::SocketId /*id*/, bool /*isText*/, std::string /*message*/) {}
  virtual void closeSocket(ipc::SocketId /*id*/, uint16_t /*code*/, const std::string& /*reason*/) {}
  // Holds for everything that this document fetches later; see ipc::AddPolicy.
  virtual void addPolicy(const std::string& text, ipc::DocumentId document) = 0;
  // Documents in frames. The page itself is always there.
  virtual void addDocument(const ipc::AddDocument& m) = 0;
  virtual void removeDocument(ipc::DocumentId document) = 0;
  virtual void decodeImage(uint32_t request, std::span<const uint8_t> file) = 0;
  // For animations: asks for the frame after the last one, or says that it is over.
  virtual void nextFrame(uint32_t request) = 0;
  virtual void closeImage(uint32_t request) = 0;
  virtual void requestFont(ipc::RequestFont request) = 0;
  // Blocks until the answer to one of these is in. Returns false if none comes.
  virtual bool waitForFont() = 0;

  virtual void followLink(ipc::FollowLink link) = 0;
  // Puts something that the page has made among the user's files. The name may be empty.
  virtual void saveBytes(const std::string& name, const std::string& type, std::string_view bytes) = 0;
  // Leads to Page::onFile() and onFilesGiven().
  virtual void askForFiles(ipc::AskForFiles m) = 0;
  // Shows the question and blocks until the answer comes. Without one, nothing is accepted.
  virtual ipc::UserAnswered askUser(ipc::AskUser m) = 0;
  // Leads to Page::onClipboardAnswer().
  virtual void askClipboard(ipc::AskClipboard m) = 0;
  // The document has another address now; see ipc::WentToPart.
  virtual void wentToPart(ipc::WentToPart m) = 0;
  virtual void goInHistory(int offset) = 0;  // 0: load again

  virtual void setTitle(const std::string& title) = 0;
  virtual void setCursor(ipc::Cursor cursor) = 0;
  // Where the user types, in device pixels.
  virtual void setTextInput(bool isOn, const gfx::Rect& field) = 0;
  virtual void setClipboard(const std::string& text) = 0;
  virtual void console(const std::string& level, const std::string& text) = 0;

  // Of the document, which has this URL.
  virtual std::string cookies(const std::string& url, ipc::DocumentId document) = 0;
  // To pages of the same origin in other tabs.
  virtual void broadcast(const std::string& name, const std::string& message) = 0;
  virtual void setCookie(const std::string& url, const std::string& cookie, ipc::DocumentId document) = 0;
  // Null if there is none.
  virtual bindings::StorageArea* storage(bool isSession) = 0;

  // Leads to one call of Page::paint() soon.
  virtual void scheduleFrame() = 0;
  virtual void runAfter(std::chrono::milliseconds delay, std::function<void()> task) = 0;
  // Whether this process has the browser side of service workers. Off until it is connected; a page does not wait for it then.
  virtual bool hasServiceWorkers() { return false; }
  // What other threads can call to run something on this one. Empty: there cannot be any.
  virtual bindings::Poster poster() { return {}; }
  // The ports to other processes, for the whole process: its numbers are its own.
  virtual RemotePorts& remotePorts() = 0;
  // The Cache API of the process, for whatever runs in it; see CacheRouter. Runs on the thread of the page.
  virtual CacheRouter& cacheRouter() = 0;
  // Sends what has no other way: ConnectWorker, SendToPort, ClosePort, WorkerGone.
  virtual void toBrowser(ipc::RendererToBrowser message) = 0;
};

}  // namespace twb::renderer
