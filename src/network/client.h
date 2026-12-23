#pragma once

#include <deque>
#include <functional>
#include <memory>
#include <optional>
#include <string_view>
#include <unordered_map>

#include "base/event_loop.h"
#include "ipc/channel.h"
#include "ipc/network_messages.h"
#include "net/transport.h"
#include "network/loader.h"

namespace twb::network {

// One renderer, which is not trusted.
class Client {
 public:
  // Called once when the renderer is gone or, if `misbehaved`, has to be. It may
  // destroy the client.
  using GoneHandler = std::function<void(bool misbehaved)>;

  Client(EventLoop& loop, net::Transport& transport, UniqueFd channel, GoneHandler onGone);
  ~Client();
  Client(const Client&) = delete;
  Client& operator=(const Client&) = delete;

  bool hasPage() const { return page_.has_value(); }
  // Takes over a navigation that has a response, as fetch 0.
  void deliver(std::unique_ptr<Loader> navigation);

 private:
  class Fetch;

  void on(ipc::StartFetch m);
  void on(ipc::CancelFetch m);
  void on(ipc::DataUsed m);

  void startWaiting();
  void fetchEnded(ipc::FetchId id, const std::string& error);
  void misbehave(std::string_view what);

  EventLoop& loop_;
  net::Transport& transport_;
  GoneHandler onGone_;
  std::optional<url::Url> page_;
  // Fetches that are running or have data that was not acknowledged yet.
  std::unordered_map<ipc::FetchId, std::unique_ptr<Fetch>> fetches_;
  std::deque<ipc::StartFetch> waiting_;
  size_t running_ = 0;
  ipc::FetchId lastId_ = 0;
  ipc::Channel<ipc::RendererToNetwork, ipc::NetworkToRenderer> channel_;
};

}  // namespace twb::network
