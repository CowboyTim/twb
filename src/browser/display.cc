#include "browser/display.h"

#include <sys/socket.h>
#include <sys/time.h>
#include <sys/un.h>

#include <algorithm>
#include <cstdint>
#include <cstdlib>
#include <cstring>

#include "base/log.h"
#include "base/unique_fd.h"

namespace twb::browser {
namespace {

std::string variable(const char* name) {
  const char* value = std::getenv(name);
  return value ? value : "";
}

bool readAll(int fd, void* to, size_t size) {
  for (auto* p = static_cast<uint8_t*>(to); size > 0;) {
    const ssize_t n = ::recv(fd, p, size, 0);
    if (n <= 0) return false;
    p += n;
    size -= static_cast<size_t>(n);
  }
  return true;
}

}  // namespace

std::vector<std::string> waylandInterfaces(const std::string& socketPath) {
  sockaddr_un address{};
  address.sun_family = AF_UNIX;
  if (socketPath.empty() || socketPath.size() >= sizeof address.sun_path) return {};
  std::copy(socketPath.begin(), socketPath.end(), address.sun_path);
  const UniqueFd s(::socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0));
  if (!s) return {};
  const timeval limit{2, 0};
  ::setsockopt(s.get(), SOL_SOCKET, SO_RCVTIMEO, &limit, sizeof limit);
  ::setsockopt(s.get(), SOL_SOCKET, SO_SNDTIMEO, &limit, sizeof limit);
  if (::connect(s.get(), reinterpret_cast<const sockaddr*>(&address), sizeof address) != 0) return {};

  // Words of 32 bits: the object, then the size in bytes and the operation, then the
  // arguments. The display is object 1. This asks for its registry as object 2, and
  // to be told through object 3 when that has been sent.
  constexpr uint32_t kHeader = 8, kRegistry = 2, kDone = 3;
  const uint32_t request[] = {1, 12u << 16 | 1, kRegistry, 1, 12u << 16 | 0, kDone};
  if (::send(s.get(), request, sizeof request, MSG_NOSIGNAL) != sizeof request) return {};
  std::vector<std::string> out;
  for (int i = 0; i < 1000; ++i) {
    uint32_t header[2];
    if (!readAll(s.get(), header, sizeof header)) return {};
    const uint32_t size = header[1] >> 16, event = header[1] & 0xFFFF;
    if (size < kHeader || size % 4 != 0) return {};
    std::vector<uint8_t> body(size - kHeader);
    if (!readAll(s.get(), body.data(), body.size())) return {};
    if (header[0] == kDone) return out;
    // An interface: its number, and the length of its name with the 0 at the end.
    if (header[0] != kRegistry || event != 0 || body.size() < 8) continue;
    uint32_t length = 0;
    std::memcpy(&length, body.data() + 4, sizeof length);
    if (length == 0 || length > body.size() - 8) return {};
    out.emplace_back(reinterpret_cast<const char*>(body.data() + 8), length - 1);
  }
  return {};
}

Display chooseDisplay() {
  const std::string wanted = variable("SDL_VIDEO_DRIVER"), wayland = variable("WAYLAND_DISPLAY");
  if (wanted == "wayland") return Display::Wayland;
  if (wanted == "x11" || wayland.empty()) return Display::X11;
  const auto offers = waylandInterfaces(wayland[0] == '/' ? wayland : variable("XDG_RUNTIME_DIR") + "/" + wayland);
  if (offers.empty()) return Display::X11;
  const bool drawsTitleBars = std::ranges::find(offers, "zxdg_decoration_manager_v1") != offers.end();
  if (drawsTitleBars || variable("DISPLAY").empty()) return Display::Wayland;
  TWB_LOG(Info) << "using X11, as the Wayland server draws no title bars";
  return Display::X11;
}

void useDisplay(Display display) {
  if (display == Display::Wayland) {
    ::unsetenv("DISPLAY");
    ::unsetenv("XAUTHORITY");
  } else {
    ::unsetenv("WAYLAND_DISPLAY");
  }
  ::setenv("SDL_VIDEO_DRIVER", display == Display::Wayland ? "wayland" : "x11", 1);
}

void useNoDisplay() {
  for (const char* name : {"DISPLAY", "XAUTHORITY", "WAYLAND_DISPLAY"}) ::unsetenv(name);
}

}  // namespace twb::browser
