#pragma once

#include <functional>
#include <memory>
#include <string>

#include "base/unique_fd.h"
#include "network/loader.h"

namespace twb::network {

// Writes the body of a response into a file that someone else has opened.
class Download final : public Loader::Delegate {
 public:
  struct Handler {
    std::function<void(uint64_t received)> onProgress;  // now and then
    // The last call, which may destroy the download. The error is empty if all went well.
    std::function<void(uint64_t received, const std::string& error)> onEnd;
  };
  // The loader has a response and waits for release().
  Download(Session& session, std::unique_ptr<Loader> loader, UniqueFd file, Handler handler);
  ~Download() override;
  void start();

 private:
  void onResponse(const Response&) override {}
  void onBody(std::span<const uint8_t> data) override;
  void onEnd(const std::string& error, const std::string& detail) override;
  void end(const std::string& error);

  Session& session_;
  std::unique_ptr<Loader> loader_;
  const UniqueFd file_;
  const Handler handler_;
  uint64_t received_ = 0;
  bool hasEnded_ = false;
  EventLoop::TimerId timer_ = 0;  // until the next word about the progress
  std::shared_ptr<int> alive_ = std::make_shared<int>(0);
};

}  // namespace twb::network
