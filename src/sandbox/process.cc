#include "sandbox/process.h"

#include <fcntl.h>
#include <sched.h>
#include <signal.h>
#include <sys/epoll.h>
#include <sys/prctl.h>
#include <sys/resource.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <unistd.h>

#include <algorithm>
#include <cerrno>
#include <cstdlib>
#include <cstring>

#include "base/log.h"
#include "sandbox/view.h"

namespace twb::sandbox {
namespace {

// waitid() accepts this since Linux 5.4; older headers lack the name.
constexpr auto kPidfd = static_cast<idtype_t>(3);

// Runs in the child between clone and exec, where only async-signal-safe calls
// are allowed.
[[noreturn]] void execChild(const char* path, char* const* argv, char* const* envp, int channel,
                            const IdMaps* maps) {
  if (maps) {
    if (!mapIds(*maps)) ::_exit(125);
    keepCapabilities();  // until it enters its sandbox
  }
  ::prctl(PR_SET_PDEATHSIG, SIGKILL);
  ::prctl(PR_SET_NO_NEW_PRIVS, 1, 0, 0, 0);
  const rlimit none{0, 0};
  ::setrlimit(RLIMIT_CORE, &none);  // a core dump would hold page contents
  // A user may choose many files for a page. The usual limit is a low one for the sake of select().
  rlimit files{};
  if (::getrlimit(RLIMIT_NOFILE, &files) == 0 && files.rlim_cur < 4096) {
    files.rlim_cur = std::min<rlim_t>(4096, files.rlim_max);
    ::setrlimit(RLIMIT_NOFILE, &files);
  }

  sigset_t empty;
  ::sigemptyset(&empty);
  ::sigprocmask(SIG_SETMASK, &empty, nullptr);

  if (channel == kChannelFd) {
    ::fcntl(channel, F_SETFD, 0);
  } else if (::dup2(channel, kChannelFd) < 0) {
    ::_exit(126);
  }
  // Everything is close-on-exec already; this covers descriptors from libraries.
  ::syscall(SYS_close_range, kChannelFd + 1, ~0u, 0);
  ::execve(path, argv, envp);
  ::_exit(127);
}

std::vector<char*> pointers(std::vector<std::string>& strings) {
  std::vector<char*> out;
  for (std::string& s : strings) out.push_back(s.data());
  out.push_back(nullptr);
  return out;
}

}  // namespace

std::unique_ptr<Process> Process::launch(EventLoop& loop, const LaunchOptions& options,
                                         UniqueFd channel, ExitHandler onExit) {
  std::vector<std::string> args{options.path};
  args.insert(args.end(), options.args.begin(), options.args.end());
  std::vector<std::string> environment;
  for (const std::string& name : options.environment) {
    if (const char* value = std::getenv(name.c_str())) environment.push_back(name + "=" + value);
  }
  const auto argv = pointers(args);
  const auto envp = pointers(environment);

  const IdMaps maps;

  // The raw call, because clone() needs a stack and fork() takes no flags.
  const auto spawn = [&](unsigned long flags, int* pidfd) {
    const long pid =
        ::syscall(SYS_clone, flags | CLONE_PIDFD | SIGCHLD, nullptr, pidfd, nullptr, 0);
    if (pid == 0) execChild(options.path.c_str(), argv.data(), envp.data(), channel.get(),
                            flags ? &maps : nullptr);
    return static_cast<pid_t>(pid);
  };

  const bool isolate = options.isolate && options.strictness != Strictness::Off;
  const unsigned long namespaces = CLONE_NEWUSER | CLONE_NEWPID | CLONE_NEWUTS |
                                   (options.keepNetwork ? 0ul : CLONE_NEWNET) |
                                   (options.keepIpc ? 0ul : CLONE_NEWIPC);
  int pidfd = -1;
  pid_t pid = spawn(isolate ? namespaces : 0, &pidfd);
  if (pid < 0 && isolate) {
    const std::string reason = std::strerror(errno);
    if (options.strictness == Strictness::Full) {
      TWB_LOG(Error) << "cannot create namespaces for the sandbox: " << reason
                     << ". The system may restrict unprivileged user namespaces.";
      return nullptr;
    }
    TWB_LOG(Info) << "sandbox runs without namespaces: " << reason;
    pid = spawn(0, &pidfd);
  }
  if (pid < 0) {
    TWB_LOG(Error) << "cannot start " << options.path << ": " << std::strerror(errno);
    return nullptr;
  }
  return std::unique_ptr<Process>(new Process(loop, pid, UniqueFd(pidfd), std::move(onExit)));
}

Process::Process(EventLoop& loop, pid_t pid, UniqueFd pidfd, ExitHandler onExit)
    : loop_(loop), pid_(pid), pidfd_(std::move(pidfd)) {
  loop_.watch(pidfd_.get(), EPOLLIN, [this, onExit = std::move(onExit)](uint32_t) {
    siginfo_t info{};
    if (::waitid(kPidfd, static_cast<id_t>(pidfd_.get()), &info, WEXITED | WNOHANG) != 0 ||
        info.si_pid == 0) {
      return;
    }
    loop_.unwatch(pidfd_.get());
    pidfd_.reset();
    const auto handler = onExit;  // survives if the handler destroys us
    handler((info.si_code == CLD_EXITED ? "exit status " : "signal ") +
            std::to_string(info.si_status));
  });
}

void Process::letGo() {
  if (!pidfd_) return;
  loop_.unwatch(pidfd_.get());
  pidfd_.reset();
}

Process::~Process() {
  if (!pidfd_) return;
  loop_.unwatch(pidfd_.get());
  ::syscall(SYS_pidfd_send_signal, pidfd_.get(), SIGKILL, nullptr, 0);
  siginfo_t info{};
  while (::waitid(kPidfd, static_cast<id_t>(pidfd_.get()), &info, WEXITED) != 0 &&
         errno == EINTR) {
  }
}

}  // namespace twb::sandbox
