#pragma once

#include <deque>
#include <functional>
#include <memory>
#include <optional>
#include <set>
#include <string_view>
#include <unordered_map>

#include "ipc/channel.h"
#include "ipc/network_messages.h"
#include "network/loader.h"

namespace twb::network {

// One renderer, which is not trusted.
class Client {
 public:
  // Called once when the renderer is gone or, if `misbehaved`, has to be. It may
  // destroy the client.
  using GoneHandler = std::function<void(bool misbehaved)>;

  // For what a frame was to show, but is to be saved. It waits for release().
  using DownloadHandler = std::function<void(std::unique_ptr<Loader> loader)>;

  // `page`, if any, is the address of a worker host: its document 0, with no policies. Of an opaque host, the
  // document is opaque too: its requests have origin null and no cookies of its own.
  Client(Session& session, UniqueFd channel, std::optional<url::Url> page, bool isOpaque, GoneHandler onGone,
         DownloadHandler onDownload);
  ~Client();
  Client(const Client&) = delete;
  Client& operator=(const Client&) = delete;

  bool hasPage() const { return !documents_.empty(); }
  // Takes over a navigation that has a response, as fetch 0.
  void deliver(std::unique_ptr<Loader> navigation);

 private:
  class Fetch;
  class Socket;

  void on(ipc::StartFetch m);
  void on(ipc::CancelFetch m);
  void on(ipc::DataUsed m);
  void on(ipc::GetCookies m);
  void on(ipc::SetCookie m);
  void on(ipc::AddPolicy m);
  void on(ipc::AddDocument m);
  void on(ipc::RemoveDocument m);
  void on(ipc::OpenSocket m);
  void on(ipc::SendToSocket m);
  void on(ipc::CloseSocket m);
  void on(ipc::SocketDataUsed m);
  void on(ipc::AnswerData m);
  void on(ipc::AnswerEnd m);

  // The page, or what is in a frame of it. All are of the same site.
  struct Document {
    url::Url url;
    ipc::DocumentId parent = 0;
    bool isOpaque = false;
    std::shared_ptr<const csp::Policies> policies = nullptr;  // null if there are none
  };
  Document* find(ipc::DocumentId id);
  // From a response. An opaque document may also come from its policy.
  static Document documentFrom(const url::Url& url, const std::vector<net::Header>& headers, ipc::DocumentId parent, bool isOpaque);
  // The document's URL as the renderer gives it, if it can be true.
  std::optional<url::Url> ownUrl(const std::string& url, ipc::DocumentId document);
  // Whether this can be the number of a new document.
  bool takeNumber(ipc::DocumentId id);
  void prepareFrame(const ipc::StartFetch& m, LoadRequest& request);
  void addAnswerPiece(AnswerFeed& feed, ipc::AnswerData m);

  void startWaiting();
  // Starts a fetch that may wait for a connection, unless it has an answer, which needs none.
  void startFetch(ipc::StartFetch m, std::optional<ipc::ServiceResponseHead> answer);
  void fetchEnded(ipc::FetchId id, const std::string& error, uint64_t forbiddenBy);
  void misbehave(std::string_view what);

  Session& session_;
  GoneHandler onGone_;
  const DownloadHandler onDownload_;
  std::unordered_map<ipc::DocumentId, Document> documents_;
  ipc::DocumentId lastDocument_ = 0;
  ipc::CacheMode cacheMode_ = ipc::CacheMode::Normal;  // for what belongs to the page
  // Fetches that are running or have data that was not acknowledged yet.
  std::unordered_map<ipc::FetchId, std::unique_ptr<Fetch>> fetches_;
  std::deque<ipc::StartFetch> waiting_;
  size_t running_ = 0;
  ipc::FetchId lastId_ = 0;
  // Bodies of answers whose page has become a download: the answers go on, as their fetch is gone.
  std::unordered_map<ipc::FetchId, std::shared_ptr<AnswerFeed>> handedOff_;
  // Numbers of documents below lastDocument_ that may still come, as a page holds back some requests.
  std::set<ipc::DocumentId> skippedDocuments_;
  // Acknowledgements are not sent once this client is gone.
  std::shared_ptr<int> alive_ = std::make_shared<int>(0);
  // Those that are there or have data that was not acknowledged yet.
  std::unordered_map<ipc::SocketId, std::unique_ptr<Socket>> sockets_;
  ipc::SocketId lastSocket_ = 0;
  ipc::Channel<ipc::RendererToNetwork, ipc::NetworkToRenderer> channel_;
};

}  // namespace twb::network
