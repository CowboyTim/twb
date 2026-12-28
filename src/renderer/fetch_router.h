#pragma once

#include <cstdint>
#include <deque>
#include <functional>
#include <map>
#include <optional>
#include <string>
#include <vector>

#include "base/content.h"
#include "ipc/messages.h"
#include "ipc/service_fetch_messages.h"
#include "renderer/page_host.h"

namespace twb::renderer {

// The way of a fetch of a page process: straight to the network process, or first to the browser, which asks the service
// worker in charge. Numbers for the page (FetchId) are made here and never change; the network process gets its own, which
// rise in the order in which the requests are sent to it.
//
// Runs on the thread of the page only. Nothing is delivered from within a call of fetch(), fetchFor() or setControlled(),
// and the page may destroy itself or call any of these from within what is delivered.
class FetchRouter {
 public:
  using Controlled = PageHost::Controlled;

  struct Hooks {
    std::function<void(ipc::RendererToNetwork)> toNetwork;
    std::function<void(ipc::RendererToBrowser)> toBrowser;
    // The messages for a page fetch, with the page's number: ResponseStart, ResponseData, ResponseEnd or FetchProgress.
    std::function<void(ipc::NetworkToRenderer)> toPage;
    // Runs a task on this thread, after the current one.
    std::function<void(std::function<void()>)> post;
  };
  explicit FetchRouter(Hooks hooks);
  ~FetchRouter();
  FetchRouter(const FetchRouter&) = delete;
  FetchRouter& operator=(const FetchRouter&) = delete;

  // A request without a service worker in the way: it goes to the network process at once.
  ipc::FetchId fetch(ipc::StartFetch request);
  // The request of `client`, which is held until the browser has said whether it is controlled; see setControlled(). `head`
  // is called for it only if it waits or is asked. A frame (see ipc::StartFetch::frame) is asked at once, whatever `client` is.
  // A report is never asked: it goes to the network.
  using HeadOf = std::function<ipc::ServiceFetchHead(const ipc::StartFetch&)>;
  ipc::FetchId fetchFor(ipc::DocumentId client, HeadOf head, ipc::StartFetch request);
  // Ends the fetch: nothing more is delivered for it, and the browser and the network are told. Messages on their way are
  // ignored. Not for a fetch whose page has its response already, or whose document is gone: those run on.
  void cancel(ipc::FetchId id);
  // Yes: the requests that waited go to the browser; No: to the network. Waiting holds them.
  void setControlled(ipc::DocumentId client, Controlled how);

  // A document that the page has added or ends: the network process is told of it, and what it had asked for is ended.
  void addDocument(const ipc::AddDocument& m);
  void removeDocument(ipc::DocumentId document);

  // From the network process, for the page's fetches.
  void onNetwork(ipc::ResponseStart m);
  void onNetwork(ipc::FetchProgress m);
  void onNetwork(ipc::ResponseData m);
  void onNetwork(ipc::ResponseEnd m);
  void onNetwork(ipc::AnswerUsed m);
  // The network process has gone: every open fetch ends with an error.
  void networkGone();

  // From the browser, for the fetches that it asks for.
  void onBrowser(ipc::ServiceFetchAnswer m);
  void onBrowser(ipc::ServiceFetchData m);
  void onBrowser(ipc::ServiceFetchEnd m);

  // Open fetches, for tests.
  size_t openCount() const { return entries_.size(); }

 private:
  enum class Stage : uint8_t {
    Waiting,  // held for its client, until the client is controlled or not
    Queued,   // to be asked of the browser, when there is room for it
    Asked,    // the browser has it; it may still answer
    Sent,     // the network process has it, or it is to be loaded there
  };
  struct Entry {
    ipc::FetchId page = 0;
    ipc::FetchId network = 0;  // 0 until sent
    Stage stage = Stage::Sent;
    ipc::DocumentId client = 0;
    ipc::StartFetch request;       // without its body, which is in `body`
    std::optional<Content> body;   // taken from `request` once it may wait; each send makes a RequestBody of it
    std::optional<ipc::ServiceFetchHead> head;  // while it may be asked
    bool isBrowserOpen = false;    // the browser may still send for it, so it is told when it ends
    bool isAnswered = false;       // the browser's answer is a Response: its body goes to the network
    // The page has its response, which was empty, but the network still needs the pieces of the answer (a download): the
    // relay goes on until the browser ends it.
    bool isPageDone = false;
    // Its document is gone, and it is asked: the event runs on for a keep-alive request, but nothing reaches the page or the
    // network. Pieces are acknowledged to the browser.
    bool isOrphan = false;
  };

  // Calls of the page can end any fetch, and the page is called last in each: nothing is kept across such a call, and
  // entries are looked up again by number.
  // Sends the request to the network process, with `answer` if the browser has one. The body is made here.
  bool send(Entry& entry, std::optional<ipc::Bytes> answer = std::nullopt);
  // Moves the body of a request that may wait into `entry`, where it is kept as content.
  bool takeBody(Entry& entry);
  // Asks the browser, when it may; else the network loads it.
  void ask(Entry& entry);
  // Asks the browser for the queued requests, while there is room for them.
  void pump();
  // Ends the browser's part of a request, if it has one still open.
  void endBrowser(Entry& entry);
  // Removes the entry, and tells the browser if it is still asked. The network is not told; see cancel().
  std::optional<Entry> take(ipc::FetchId id);
  // Ends the request with an error for the page, now; and after the current task, which may not be inside a call of the page.
  void fail(ipc::FetchId id, std::string error);
  void failLater(ipc::FetchId id, std::string error);
  // The page gets the error after the current task, for a request that has been taken already.
  void notifyLater(ipc::FetchId id, std::string error);
  bool pageNumber(ipc::FetchId network, ipc::FetchId& page) const;
  static bool isTooLong(const ipc::StartFetch& request);
  static bool makesDocument(const ipc::StartFetch& request);
  static bool isFrame(const ipc::StartFetch& request);

  const Hooks hooks_;
  ipc::FetchId lastPage_ = 0;
  ipc::FetchId lastNetwork_ = 0;
  ipc::DocumentId sentDocument_ = 0;  // the highest number the network process has been told of
  std::map<ipc::FetchId, Entry> entries_;
  std::map<ipc::FetchId, ipc::FetchId> byNetwork_;
  std::map<ipc::DocumentId, Controlled> clients_;
  std::map<ipc::DocumentId, std::deque<ipc::FetchId>> held_;
  std::deque<ipc::FetchId> queue_;  // to be asked, in order; ids of entries that are gone are skipped
  uint32_t asked_ = 0;              // of the entries with the browser, open
  // The page's own response is number 0 in the network process, as it is here; it is not an entry.
  bool isPageLoading_ = true;
};

// What a service worker is told of a request; see ipc::ServiceFetchHead. The referrer is the one the request sends.
ipc::ServiceFetchHead serviceFetchHeadOf(const ipc::StartFetch& request, const std::string& referrer);

}  // namespace twb::renderer
