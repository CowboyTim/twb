#pragma once

#include <sys/types.h>

#include <functional>
#include <memory>
#include <string>
#include <vector>

#include "base/event_loop.h"
#include "base/unique_fd.h"

namespace twb::sandbox {

enum class Strictness {
  Full,     // every layer must be available
  Partial,  // continue without namespaces if the system denies them
  Off,
};

// The channel to the launching process, in every child.
inline constexpr int kChannelFd = 3;

struct LaunchOptions {
  std::string path;
  std::vector<std::string> args;
  // New user, PID, network, IPC and UTS namespaces. Two of them can stay as they
  // are: the network, and shared memory, through which X11 gets images.
  bool isolate = false;
  bool keepNetwork = false, keepIpc = false;
  Strictness strictness = Strictness::Full;
  // Names of variables to pass on; the rest of the environment is withheld.
  std::vector<std::string> environment;
};

// A child process, killed when this object is destroyed or its parent dies.
class Process {
 public:
  // Called once when the child ends, with a description such as "signal 9".
  using ExitHandler = std::function<void(const std::string& how)>;

  // Returns null and logs the reason if the process cannot be started.
  static std::unique_ptr<Process> launch(EventLoop& loop, const LaunchOptions& options,
                                         UniqueFd channel, ExitHandler onExit);
  ~Process();
  Process(const Process&) = delete;
  Process& operator=(const Process&) = delete;

  pid_t pid() const { return pid_; }
  // It goes on without us, and nobody hears of its end.
  void letGo();

 private:
  Process(EventLoop& loop, pid_t pid, UniqueFd pidfd, ExitHandler onExit);

  EventLoop& loop_;
  pid_t pid_;
  UniqueFd pidfd_;
};

}  // namespace twb::sandbox
