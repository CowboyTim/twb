#include "ipc/channel.h"

#include <poll.h>
#include <sys/epoll.h>
#include <sys/socket.h>

#include <array>
#include <cerrno>
#include <cstring>

#include "base/log.h"

namespace twb::ipc {
namespace {
// A peer that stops reading must not make us use memory without limit.
constexpr size_t kMaxQueued = 4096;
constexpr int kReceiveBatch = 32;
constexpr std::chrono::seconds kMaxWait{10};
}  // namespace

std::pair<UniqueFd, UniqueFd> createSocketPair() {
  int fds[2];
  TWB_CHECK(::socketpair(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC | SOCK_NONBLOCK, 0, fds) == 0)
      << std::strerror(errno);
  return {UniqueFd(fds[0]), UniqueFd(fds[1])};
}

RawChannel::RawChannel(EventLoop& loop, UniqueFd socket, MessageHandler onMessage,
                       ClosedHandler onClosed)
    : loop_(loop),
      socket_(std::move(socket)),
      onMessage_(std::move(onMessage)),
      onClosed_(std::move(onClosed)) {
  updateWatch();
}

RawChannel::~RawChannel() { close(); }

void RawChannel::close() {
  if (!socket_) return;
  loop_.unwatch(socket_.get());
  socket_.reset();
  queue_.clear();
  postponed_.clear();
}

void RawChannel::fail(std::string_view reason) {
  if (!socket_) return;
  close();
  const auto handler = std::move(onClosed_);
  if (handler) handler(reason);
}

void RawChannel::updateWatch() {
  const uint32_t events = EPOLLIN | (queue_.empty() ? 0u : static_cast<uint32_t>(EPOLLOUT));
  loop_.watch(socket_.get(), events, [this](uint32_t ready) { onReady(ready); });
}

void RawChannel::send(std::vector<uint8_t> bytes, std::vector<UniqueFd> fds) {
  TWB_CHECK(bytes.size() <= kMaxMessageSize && fds.size() <= kMaxMessageFds) << bytes.size();
  if (!socket_) return;
  const bool wasEmpty = queue_.empty();
  queue_.push_back({std::move(bytes), std::move(fds)});
  if (!wasEmpty && queue_.size() <= kMaxQueued) return;
  if (queue_.size() <= kMaxQueued ? flush() : waitsWhenFull_ && makeRoom()) {
    if (!wasEmpty || !queue_.empty()) updateWatch();
    return;
  }
  // Report the failure later, so that callers need not expect it here.
  loop_.post([this, alive = std::weak_ptr<int>(alive_)] {
    if (!alive.expired()) fail("cannot send");
  });
}

// Waits until half of the queue is gone. Returns false if the peer does not read.
bool RawChannel::makeRoom() {
  const auto end = std::chrono::steady_clock::now() + kMaxWait;
  while (flush()) {
    if (queue_.size() <= kMaxQueued / 2) return true;
    const auto left = std::chrono::duration_cast<std::chrono::milliseconds>(end - std::chrono::steady_clock::now());
    if (left.count() <= 0) return false;
    pollfd p{socket_.get(), POLLOUT, 0};
    if (::poll(&p, 1, static_cast<int>(left.count()) + 1) < 0 && errno != EINTR) return false;
  }
  return false;
}

// Returns false on a broken connection.
bool RawChannel::flush() {
  while (!queue_.empty()) {
    Message& m = queue_.front();
    iovec iov{m.bytes.data(), m.bytes.size()};
    msghdr msg{};
    msg.msg_iov = &iov;
    msg.msg_iovlen = 1;
    alignas(cmsghdr) std::array<char, CMSG_SPACE(sizeof(int) * kMaxMessageFds)> control{};
    if (!m.fds.empty()) {
      msg.msg_control = control.data();
      msg.msg_controllen = CMSG_SPACE(sizeof(int) * m.fds.size());
      cmsghdr* c = CMSG_FIRSTHDR(&msg);
      c->cmsg_level = SOL_SOCKET;
      c->cmsg_type = SCM_RIGHTS;
      c->cmsg_len = CMSG_LEN(sizeof(int) * m.fds.size());
      for (size_t i = 0; i < m.fds.size(); ++i) {
        const int fd = m.fds[i].get();
        std::memcpy(CMSG_DATA(c) + i * sizeof(int), &fd, sizeof fd);
      }
    }
    const ssize_t n = ::sendmsg(socket_.get(), &msg, MSG_NOSIGNAL | MSG_DONTWAIT);
    if (n < 0) {
      if (errno == EINTR) continue;
      return errno == EAGAIN || errno == ENOBUFS;
    }
    queue_.pop_front();
  }
  return true;
}

void RawChannel::onReady(uint32_t events) {
  if ((events & EPOLLOUT) && !queue_.empty()) {
    if (!flush()) {
      // Messages the peer sent before it went away are still worth reading.
      queue_.clear();
    }
    if (queue_.empty()) updateWatch();
  }
  if (events & (EPOLLIN | EPOLLHUP | EPOLLERR)) receive();
}

// Reads one message, without waiting.
RawChannel::Status RawChannel::read(Message& out) {
  out.bytes.resize(kMaxMessageSize);
  out.fds.clear();
  iovec iov{out.bytes.data(), out.bytes.size()};
  msghdr msg{};
  msg.msg_iov = &iov;
  msg.msg_iovlen = 1;
  alignas(cmsghdr) std::array<char, CMSG_SPACE(sizeof(int) * kMaxMessageFds)> control{};
  msg.msg_control = control.data();
  msg.msg_controllen = control.size();
  ssize_t n;
  do {
    n = ::recvmsg(socket_.get(), &msg, MSG_CMSG_CLOEXEC | MSG_DONTWAIT);
  } while (n < 0 && errno == EINTR);
  if (n < 0) return errno == EAGAIN ? Status::Empty : Status::Lost;
  // Take ownership first, so that nothing leaks on the error paths.
  for (cmsghdr* c = CMSG_FIRSTHDR(&msg); c; c = CMSG_NXTHDR(&msg, c)) {
    if (c->cmsg_level != SOL_SOCKET || c->cmsg_type != SCM_RIGHTS) continue;
    const size_t count = (c->cmsg_len - CMSG_LEN(0)) / sizeof(int);
    for (size_t k = 0; k < count; ++k) {
      int fd;
      std::memcpy(&fd, CMSG_DATA(c) + k * sizeof(int), sizeof fd);
      out.fds.emplace_back(fd);
    }
  }
  // Every message has at least a type, so nothing at all means end of file.
  if (n == 0) return Status::Closed;
  if (msg.msg_flags & (MSG_TRUNC | MSG_CTRUNC)) return Status::Oversized;
  out.bytes.resize(static_cast<size_t>(n));
  return Status::Got;
}

std::string_view RawChannel::describe(Status s) {
  return s == Status::Closed ? "closed by peer" : s == Status::Oversized ? "oversized message" : "connection lost";
}

bool RawChannel::handle(Message m) {
  const std::weak_ptr<int> alive = alive_;
  const bool valid = onMessage_(m.bytes, m.fds);
  if (alive.expired() || !socket_) return false;
  if (!valid) fail("malformed message");
  return valid;
}

void RawChannel::receive() {
  Message m;
  for (int i = 0; i < kReceiveBatch; ++i) {
    if (!postponed_.empty()) {
      m = std::move(postponed_.front());
      postponed_.pop_front();
    } else if (const Status s = read(m); s == Status::Empty) {
      return;
    } else if (s != Status::Got) {
      return fail(describe(s));
    }
    if (!handle(std::move(m))) return;
  }
  if (!postponed_.empty()) handlePostponed();
}

std::optional<RawChannel::Message> RawChannel::waitFor(const std::function<bool(std::span<const uint8_t>)>& isWanted,
                                                       std::chrono::milliseconds limit) {
  const auto end = std::chrono::steady_clock::now() + limit;
  std::optional<Message> found;
  const bool hadPostponed = !postponed_.empty();
  while (socket_ && !found) {
    // The question may still be in the queue itself.
    if (!queue_.empty() && !flush()) queue_.clear();
    Message m;
    const Status s = read(m);
    if (s == Status::Got) {
      if (isWanted(m.bytes)) {
        found = std::move(m);
      } else {
        postponed_.push_back(std::move(m));
      }
      continue;
    }
    // The loop finds out about a closed socket by itself, after what came before.
    if (s == Status::Closed || s == Status::Lost) break;
    if (s == Status::Oversized) {
      // The caller expects no calls from here.
      loop_.post([this, s, alive = std::weak_ptr<int>(alive_)] {
        if (!alive.expired()) fail(describe(s));
      });
      break;
    }
    const auto left = std::chrono::duration_cast<std::chrono::milliseconds>(end - std::chrono::steady_clock::now());
    if (left.count() <= 0) break;
    pollfd p{socket_.get(), static_cast<short>(POLLIN | (queue_.empty() ? 0 : POLLOUT)), 0};
    if (::poll(&p, 1, static_cast<int>(left.count()) + 1) < 0 && errno != EINTR) break;
  }
  if (socket_) updateWatch();
  if (!hadPostponed && !postponed_.empty()) handlePostponed();
  return found;
}

// The socket does not wake the loop for these.
void RawChannel::handlePostponed() {
  loop_.post([this, alive = std::weak_ptr<int>(alive_)] {
    if (alive.expired() || !socket_ || postponed_.empty()) return;
    Message m = std::move(postponed_.front());
    postponed_.pop_front();
    if (handle(std::move(m)) && !postponed_.empty()) handlePostponed();
  });
}

}  // namespace twb::ipc
