#include "network/download.h"

#include <cerrno>
#include <cstring>
#include <utility>

#include "storage/file.h"

namespace twb::network {
namespace {
constexpr std::chrono::milliseconds kProgressTime{200};
}

Download::Download(Session& session, std::unique_ptr<Loader> loader, UniqueFd file, Handler handler)
    : session_(session), loader_(std::move(loader)), file_(std::move(file)), handler_(std::move(handler)) {}

Download::~Download() { session_.loop.cancelTimer(timer_); }

void Download::start() { loader_->release(this); }

void Download::onBody(std::span<const uint8_t> data) {
  if (hasEnded_) return;
  if (!storage::writeAll(file_.get(), data)) {
    hasEnded_ = true;
    loader_->pause();
    const std::string why = errno == ENOSPC || errno == EDQUOT ? "the disk is full" : std::strerror(errno);
    // Not now, as a loader must not go while it hands over data.
    session_.loop.post([this, why, alive = std::weak_ptr<int>(alive_)] {
      if (!alive.expired()) end(why);
    });
    return;
  }
  received_ += data.size();
  if (timer_) return;
  timer_ = session_.loop.addTimer(kProgressTime, [this] {
    timer_ = 0;
    if (!hasEnded_) handler_.onProgress(received_);
  });
}

void Download::onEnd(const std::string& error, const std::string&) {
  if (!std::exchange(hasEnded_, true)) end(error);
}

void Download::end(const std::string& error) {
  const auto handler = handler_.onEnd;
  handler(received_, error);
}

}  // namespace twb::network
